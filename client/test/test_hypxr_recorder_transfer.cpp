// Exercises the recorder transfer worker against a real directory: what it
// lists, what it refuses to open, and whether the bytes and the digest the host
// would reassemble match the file on disk.

#include "hypxr_recorder_transfer.h"
#include "hypxr_recording_name.h"
#include "hypxr_sha256.h"

#include <cassert>
#include <condition_variable>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <random>
#include <unistd.h>
#include <vector>

using namespace wivrn;

namespace
{
const std::string recording = "hypxr-20260814-163301-123.mp4";
const std::string sidecar = "hypxr-20260814-163301-123.json";
const std::string in_progress = "hypxr-20260815-100000-000.mp4.partial";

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

	sha256 whole;
	whole.update(content.data(), content.size());
	const auto expected_digest = whole.final();

	collector packets;
	hypxr_recorder_transfer transfer(directory.string(), packets.sink());

	// Listing: the captures, and nothing else. Sidecars travel with their
	// recording and are not listed on their own.
	transfer.list(1);
	auto listing = packets.wait_for<from_headset::recorder_listing>(1);
	assert(listing.result == recorder_result::ok);
	assert(listing.entries.size() == 2);
	size_t complete = 0;
	for (const auto & entry: listing.entries)
	{
		assert(entry.name != "status.json");
		assert(entry.name != sidecar);
		if (entry.complete)
		{
			++complete;
			assert(entry.name == recording);
			assert(entry.size == content.size());
			assert(entry.modified_s > 0);
		}
		else
			assert(entry.name == in_progress);
	}
	assert(complete == 1);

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
	                         directory.string() + "/" + recording})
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

	transfer.shutdown();
	std::filesystem::remove_all(directory);
	std::printf("recorder transfer tests passed\n");
}
