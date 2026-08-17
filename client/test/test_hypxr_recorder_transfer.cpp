// Exercises the recorder transfer worker against a real directory: what it
// lists, what it refuses to open, and whether the bytes and the digest the host
// would reassemble match the file on disk.

#include "hypxr_recorder_transfer.h"
#include "hypxr_recording_name.h"
#include "hypxr_sha256.h"

#include <algorithm>
#include <cassert>
#include <condition_variable>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <random>
#include <ranges>
#include <string>
#include <unistd.h>
#include <vector>

using namespace wivrn;

namespace
{
const std::string recording = "hypxr-20260814-163301-123.mp4";
const std::string sidecar = "hypxr-20260814-163301-123.json";
const std::string in_progress = "hypxr-20260815-100000-000.mp4.partial";

// One device-side take: its camera videos live in the single "cameras"
// subdirectory, everything else beside the recordings.
const std::string take_camera = "cameras/hypxrtake-20260817-101112-004-camL.mp4";
const std::string take_camera_partial = "cameras/hypxrtake-20260817-101112-004-camR.mp4.partial";
const std::string take_record = "hypxrtake-20260817-101112-004-cameras.jsonl";
const std::string take_mic = "hypxrtake-20260817-101112-004-mic.wav";
const std::string take_mic_sidecar = "hypxrtake-20260817-101112-004-mic.json";

// Collects everything the worker sends and lets a test wait for the packet that
// ends a request.
class collector
{
	std::mutex mutex;
	std::condition_variable cv;
	std::vector<from_headset::packets> packets;

public:
	hypxr_recorder_transfer::send_fn sink()
	{
		return [this](from_headset::packets && packet) {
			{
				std::lock_guard lock(mutex);
				packets.push_back(std::move(packet));
			}
			cv.notify_all();
		};
	}

	template <typename T>
	T wait_for(uint64_t request_id)
	{
		std::unique_lock lock(mutex);
		std::optional<T> found;
		bool ok = cv.wait_for(lock, std::chrono::seconds(10), [&] {
			for (auto & packet: packets)
			{
				if (auto * value = std::get_if<T>(&packet); value and value->request_id == request_id)
				{
					found = *value;
					return true;
				}
			}
			return false;
		});
		assert(ok);
		return *found;
	}

	std::vector<from_headset::recorder_transfer_chunk> chunks(uint64_t request_id)
	{
		std::lock_guard lock(mutex);
		std::vector<from_headset::recorder_transfer_chunk> result;
		for (auto & packet: packets)
		{
			if (auto * chunk = std::get_if<from_headset::recorder_transfer_chunk>(&packet); chunk and chunk->request_id == request_id)
				result.push_back(*chunk);
		}
		return result;
	}

	bool has_begin(uint64_t request_id)
	{
		std::lock_guard lock(mutex);
		for (auto & packet: packets)
		{
			if (auto * begin = std::get_if<from_headset::recorder_transfer_begin>(&packet); begin and begin->request_id == request_id)
				return true;
		}
		return false;
	}
};

std::vector<uint8_t> make_content(size_t size, uint32_t seed)
{
	std::mt19937 generator(seed);
	std::vector<uint8_t> content(size);
	for (auto & byte: content)
		byte = uint8_t(generator());
	return content;
}

void write_file(const std::filesystem::path & path, const std::vector<uint8_t> & content)
{
	std::ofstream stream(path, std::ios::binary);
	stream.write(reinterpret_cast<const char *>(content.data()), std::streamsize(content.size()));
	assert(stream.good());
}

// Reassembles what the host would write, the same way the driver does: chunks
// must arrive in order and be contiguous from the requested offset.
std::vector<uint8_t> reassemble(const std::vector<from_headset::recorder_transfer_chunk> & chunks, uint64_t offset)
{
	std::vector<uint8_t> content;
	uint64_t position = offset;
	for (const auto & chunk: chunks)
	{
		assert(chunk.offset == position);
		content.insert(content.end(), chunk.data.begin(), chunk.data.end());
		position += chunk.data.size();
	}
	return content;
}
} // namespace

int main()
{
	const std::filesystem::path directory = std::filesystem::temp_directory_path() / ("hypxr-transfer-test-" + std::to_string(::getpid()));
	std::filesystem::create_directories(directory);

	const auto content = make_content(700 * 1024 + 17, 12345);
	write_file(directory / recording, content);
	write_file(directory / sidecar, make_content(512, 7));
	write_file(directory / in_progress, make_content(4096, 9));
	write_file(directory / "status.json", make_content(64, 11));

	std::filesystem::create_directories(directory / "cameras");
	const auto camera_content = make_content(200 * 1024 + 5, 4242);
	write_file(directory / take_camera, camera_content);
	write_file(directory / take_camera_partial, make_content(2048, 43));
	write_file(directory / take_record, make_content(1024, 44));
	write_file(directory / take_mic, make_content(3072, 45));
	write_file(directory / take_mic_sidecar, make_content(256, 46));
	// Nothing else in that directory is transferable, whatever it is named
	write_file(directory / "cameras" / "status.json", make_content(32, 47));
	write_file(directory / "cameras" / recording, make_content(32, 48));

	sha256 camera_hash;
	camera_hash.update(camera_content.data(), camera_content.size());
	const auto expected_camera_digest = camera_hash.final();

	sha256 whole;
	whole.update(content.data(), content.size());
	const auto expected_digest = whole.final();

	collector packets;
	hypxr_recorder_transfer transfer(directory.string(), packets.sink());

	// Listing: the captures and every file of a take, and nothing else. A
	// MediaProjection recording's sidecar travels with its recording and is not
	// listed on its own; a take's files are each their own output and are.
	transfer.list(1);
	auto listing = packets.wait_for<from_headset::recorder_listing>(1);
	assert(listing.result == recorder_result::ok);
	std::vector<std::string> listed;
	for (const auto & entry: listing.entries)
		listed.push_back(entry.name);
	auto listed_once = [&](const std::string & name) {
		return std::count(listed.begin(), listed.end(), name) == 1;
	};
	assert(listed_once(recording));
	assert(listed_once(in_progress));
	assert(listed_once(take_camera));
	assert(listed_once(take_camera_partial));
	assert(listed_once(take_record));
	assert(listed_once(take_mic));
	assert(listed_once(take_mic_sidecar));
	assert(std::ranges::none_of(listed, [](const std::string & name) { return name == "status.json"; }));
	assert(std::ranges::none_of(listed, [&](const std::string & name) { return name == sidecar; }));
	assert(std::ranges::none_of(listed, [&](const std::string & name) { return name == "cameras/" + recording; }));
	assert(std::ranges::none_of(listed, [](const std::string & name) { return name == "cameras/status.json"; }));
	assert(listing.entries.size() == 7);
	for (const auto & entry: listing.entries)
	{
		const bool partial = entry.name.ends_with(".partial");
		assert(entry.complete != partial);
		if (entry.name == recording)
			assert(entry.size == content.size());
		if (entry.name == take_camera)
			assert(entry.size == camera_content.size());
		assert(entry.modified_s > 0);
	}

	// A take's camera video pulls through the same machinery, under the one
	// name the whitelist allows a separator in
	transfer.pull({.request_id = 40, .name = take_camera, .offset = 0, .chunk_size = 64 * 1024, .chunk_interval_ms = 0});
	auto camera_end = packets.wait_for<from_headset::recorder_transfer_end>(40);
	assert(camera_end.result == recorder_result::ok);
	assert(camera_end.digest_valid);
	assert(camera_end.size == camera_content.size());
	assert(camera_end.sha256 == expected_camera_digest);
	assert(reassemble(packets.chunks(40), 0) == camera_content);

	// A whole file, in the chunks the server asked for
	transfer.pull({.request_id = 2, .name = recording, .offset = 0, .chunk_size = 64 * 1024, .chunk_interval_ms = 0});
	auto end = packets.wait_for<from_headset::recorder_transfer_end>(2);
	assert(end.result == recorder_result::ok);
	assert(end.digest_valid);
	assert(end.size == content.size());
	assert(end.sha256 == expected_digest);

	auto chunks = packets.chunks(2);
	assert(not chunks.empty());
	for (size_t i = 0; i + 1 < chunks.size(); ++i)
		assert(chunks[i].data.size() == 64 * 1024);
	assert(reassemble(chunks, 0) == content);

	// A resumed transfer sends only the tail, but still hashes the whole file
	const uint64_t offset = 300 * 1024;
	transfer.pull({.request_id = 3, .name = recording, .offset = offset, .chunk_size = 16 * 1024, .chunk_interval_ms = 0});
	auto resumed = packets.wait_for<from_headset::recorder_transfer_end>(3);
	assert(resumed.result == recorder_result::ok);
	assert(resumed.sha256 == expected_digest);

	auto tail = reassemble(packets.chunks(3), offset);
	assert(tail.size() == content.size() - offset);
	assert(std::equal(tail.begin(), tail.end(), content.begin() + offset));

	// Nothing outside the recorder directory, and nothing that is not a
	// finished recording, can be asked for
	for (const auto & name: {std::string(".."),
	                         std::string("status.json"),
	                         in_progress,
	                         std::string("../") + recording,
	                         std::string("/etc/passwd"),
	                         directory.string() + "/" + recording,
	                         // The camera subdirectory is a fixed literal, not
	                         // permission to name a path
	                         take_camera_partial,
	                         std::string("cameras/status.json"),
	                         std::string("cameras/") + recording,
	                         std::string("cameras/../") + recording,
	                         std::string("cameras/cameras/hypxrtake-20260817-101112-004-camL.mp4"),
	                         std::string("hypxrtake-20260817-101112-004-camL.mp4")})
	{
		static uint64_t request_id = 10;
		++request_id;
		transfer.pull({.request_id = request_id, .name = name, .offset = 0, .chunk_size = 4096, .chunk_interval_ms = 0});
		auto refused = packets.wait_for<from_headset::recorder_transfer_end>(request_id);
		assert(refused.result == recorder_result::rejected);
		assert(refused.detail == "not a recording name");
		assert(not packets.has_begin(request_id));
		assert(packets.chunks(request_id).empty());
	}

	// A symbolic link with a valid name is still refused
	const std::string linked = "hypxr-20260101-000000-000.mp4";
	std::filesystem::create_symlink("/etc/passwd", directory / linked);
	transfer.pull({.request_id = 30, .name = linked, .offset = 0, .chunk_size = 4096, .chunk_interval_ms = 0});
	auto symlinked = packets.wait_for<from_headset::recorder_transfer_end>(30);
	assert(symlinked.result == recorder_result::rejected);
	assert(symlinked.detail == "recording is a symbolic link");
	assert(packets.chunks(30).empty());

	// A name that is well formed but absent
	transfer.pull({.request_id = 31, .name = "hypxr-20200101-000000-000.mp4", .offset = 0, .chunk_size = 4096, .chunk_interval_ms = 0});
	auto missing = packets.wait_for<from_headset::recorder_transfer_end>(31);
	assert(missing.result == recorder_result::rejected);
	assert(missing.detail == "no such recording");

	// A resume offset the file cannot satisfy
	transfer.pull({.request_id = 32, .name = recording, .offset = content.size() + 1, .chunk_size = 4096, .chunk_interval_ms = 0});
	auto beyond = packets.wait_for<from_headset::recorder_transfer_end>(32);
	assert(beyond.result == recorder_result::rejected);
	assert(beyond.size == content.size());

	// A camera video that is a symbolic link is refused like any other, and so
	// is one reached through a "cameras" that is itself a link
	const std::string linked_camera = "cameras/hypxrtake-20260101-000000-000-camL.mp4";
	std::filesystem::create_symlink("/etc/passwd", directory / linked_camera);
	transfer.pull({.request_id = 33, .name = linked_camera, .offset = 0, .chunk_size = 4096, .chunk_interval_ms = 0});
	auto linked_camera_end = packets.wait_for<from_headset::recorder_transfer_end>(33);
	assert(linked_camera_end.result == recorder_result::rejected);
	assert(linked_camera_end.detail == "recording is a symbolic link");

	const std::filesystem::path elsewhere = directory.string() + "-elsewhere";
	std::filesystem::create_directories(elsewhere);
	write_file(elsewhere / "hypxrtake-20260102-000000-000-camL.mp4", make_content(64, 51));
	const std::filesystem::path linked_directory = directory.string() + "-linked";
	std::filesystem::create_directories(linked_directory);
	std::filesystem::create_directory_symlink(elsewhere, linked_directory / "cameras");
	{
		collector linked_packets;
		hypxr_recorder_transfer linked_transfer(linked_directory.string(), linked_packets.sink());
		linked_transfer.pull({.request_id = 34,
		                      .name = "cameras/hypxrtake-20260102-000000-000-camL.mp4",
		                      .offset = 0,
		                      .chunk_size = 4096,
		                      .chunk_interval_ms = 0});
		auto through_link = linked_packets.wait_for<from_headset::recorder_transfer_end>(34);
		assert(through_link.result == recorder_result::rejected);
		assert(through_link.detail == "the camera directory is not a directory");
		assert(linked_packets.chunks(34).empty());
		linked_transfer.shutdown();
	}
	std::filesystem::remove_all(linked_directory);
	std::filesystem::remove_all(elsewhere);

	// A take is five files, and a host pulls the next one the moment the
	// previous one's end packet arrives. Every one of them must be accepted:
	// being told "a recorder transfer is already in progress" by the only
	// transfer there was is the failure this exercises.
	uint64_t back_to_back = 50;
	for (const auto & name: {take_record, take_mic, take_mic_sidecar, take_camera, recording})
	{
		++back_to_back;
		transfer.pull({.request_id = back_to_back, .name = name, .offset = 0, .chunk_size = 64 * 1024, .chunk_interval_ms = 0});
		auto finished = packets.wait_for<from_headset::recorder_transfer_end>(back_to_back);
		assert(finished.result == recorder_result::ok);
		assert(finished.digest_valid);
	}

	// Cancelling a resumed transfer while it is still skipping to the offset.
	// That path answers from inside the loop that also checks the cancel flag,
	// and answering retires the transfer, which needs the same mutex the check
	// holds: getting that wrong is a self-deadlock in the worker, and a worker
	// that never returns hangs shutdown() and with it the whole disconnect.
	// Repeated because the interesting interleaving is a race, and a hang here
	// is the failure.
	for (int attempt = 0; attempt < 8; ++attempt)
	{
		const uint64_t request_id = 60 + uint64_t(attempt);
		transfer.pull({.request_id = request_id,
		               .name = recording,
		               .offset = content.size() - 1024,
		               .chunk_size = 4096,
		               .chunk_interval_ms = 0});
		transfer.cancel(request_id);
		auto cancelled = packets.wait_for<from_headset::recorder_transfer_end>(request_id);
		assert(cancelled.result == recorder_result::ok or cancelled.result == recorder_result::rejected);
	}

	transfer.shutdown();
	std::filesystem::remove_all(directory);
	std::printf("recorder transfer tests passed\n");
}
