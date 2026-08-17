#include "wivrn_packets.h"
#include "wivrn_serialization.h"

#include <algorithm>
#include <cassert>
#include <memory>
#include <numeric>
#include <span>
#include <variant>

using namespace wivrn;

template <typename T>
static T round_trip(const T & input)
{
	serialization_packet serialized;
	serialized.serialize(input);

	auto & spans = static_cast<std::vector<std::span<uint8_t>> &>(serialized);
	const auto size = std::accumulate(spans.begin(), spans.end(), size_t{0}, [](size_t total, auto span) { return total + span.size(); });
	auto bytes = std::make_shared_for_overwrite<uint8_t[]>(size);
	auto output = bytes.get();
	for (auto span: spans)
		output = std::copy(span.begin(), span.end(), output);

	deserialization_packet deserialized(bytes, {bytes.get(), size});
	auto result = deserialized.deserialize<T>();
	assert(deserialized.empty());
	return result;
}

int main()
{
	to_headset::packets request = to_headset::recorder_control{
	        .request_id = 0xfedcba9876543210,
	        .command = recorder_command_kind::status,
	};
	auto request_result = std::get<to_headset::recorder_control>(round_trip(request));
	assert(request_result.request_id == 0xfedcba9876543210);
	assert(request_result.command == recorder_command_kind::status);
	// A command that carries no capture request must arrive as all-zero, which
	// is what tells the headset to use its build-time defaults.
	assert(request_result.capture.max_width_px == 0);
	assert(request_result.capture.fps == 0);
	assert(request_result.capture.bitrate_bps == 0);

	to_headset::packets tuned_request = to_headset::recorder_control{
	        .request_id = 1234,
	        .command = recorder_command_kind::start,
	        .capture = {
	                .max_width_px = 3840,
	                .fps = 60,
	                .bitrate_bps = 24'000'000,
	        },
	};
	auto tuned_result = std::get<to_headset::recorder_control>(round_trip(tuned_request));
	assert(tuned_result.request_id == 1234);
	assert(tuned_result.command == recorder_command_kind::start);
	assert(tuned_result.capture.max_width_px == 3840);
	assert(tuned_result.capture.fps == 60);
	assert(tuned_result.capture.bitrate_bps == 24'000'000);

	// Values a host has no business asking for still survive the wire intact:
	// the clamp belongs to the headset, and a silent truncation here would hide
	// what was actually requested from the recording's sidecar.
	to_headset::packets absurd_request = to_headset::recorder_control{
	        .request_id = 1235,
	        .command = recorder_command_kind::start,
	        .capture = {
	                .max_width_px = 0xffffffff,
	                .fps = 240,
	                .bitrate_bps = 0xffffffff,
	        },
	};
	auto absurd_result = std::get<to_headset::recorder_control>(round_trip(absurd_request));
	assert(absurd_result.capture.max_width_px == 0xffffffff);
	assert(absurd_result.capture.fps == 240);
	assert(absurd_result.capture.bitrate_bps == 0xffffffff);

	// A device-side take rides the same control packet. Its settings must not
	// leak into a plain recording's start, and a plain start's must not leak
	// into a take: both sub-structures travel, and both arrive as the sender
	// left them.
	assert(tuned_result.take.cameras == false);
	assert(tuned_result.take.mic == false);
	assert(tuned_result.take.camera_width_px == 0);
	assert(tuned_result.take.xr_time_ns == 0);

	to_headset::packets take_request = to_headset::recorder_control{
	        .request_id = 4242,
	        .command = recorder_command_kind::take_start,
	        .take = {
	                .cameras = true,
	                .mic = true,
	                .camera_width_px = 1280,
	                .camera_height_px = 960,
	                .xr_time_ns = 1'234'567'890'123,
	                .monotonic_ns = 1'234'567'890'000,
	                .boottime_ns = 9'876'543'210'000,
	        },
	};
	auto take_result = std::get<to_headset::recorder_control>(round_trip(take_request));
	assert(take_result.request_id == 4242);
	assert(take_result.command == recorder_command_kind::take_start);
	assert(take_result.take.cameras);
	assert(take_result.take.mic);
	assert(take_result.take.camera_width_px == 1280);
	assert(take_result.take.camera_height_px == 960);
	// The clock anchor is the whole reason an offline composite is geometry
	// rather than guesswork; a truncated or reordered one would be silently
	// wrong rather than loudly broken.
	assert(take_result.take.xr_time_ns == 1'234'567'890'123);
	assert(take_result.take.monotonic_ns == 1'234'567'890'000);
	assert(take_result.take.boottime_ns == 9'876'543'210'000);
	assert(take_result.capture.max_width_px == 0);

	to_headset::packets take_stop = to_headset::recorder_control{
	        .request_id = 4243,
	        .command = recorder_command_kind::take_stop,
	};
	auto take_stop_result = std::get<to_headset::recorder_control>(round_trip(take_stop));
	assert(take_stop_result.command == recorder_command_kind::take_stop);
	assert(not take_stop_result.take.cameras);
	assert(not take_stop_result.take.mic);

	// The take verbs are appended, so every command the deployed pair already
	// speaks keeps the value it had.
	static_assert(int(recorder_command_kind::start) == 0);
	static_assert(int(recorder_command_kind::stop) == 1);
	static_assert(int(recorder_command_kind::status) == 2);
	static_assert(int(recorder_command_kind::take_start) == 3);
	static_assert(int(recorder_command_kind::take_stop) == 4);
	static_assert(int(recorder_command_kind::take_status) == 5);

	from_headset::packets response = from_headset::recorder_status{
	        .request_id = 42,
	        .result = recorder_result::ok,
	        .state = recorder_state::recording,
	        .detail = "capturing",
	        .output = "/sdcard/capture.mp4",
	};
	auto response_result = std::get<from_headset::recorder_status>(round_trip(response));
	assert(response_result.request_id == 42);
	assert(response_result.result == recorder_result::ok);
	assert(response_result.state == recorder_state::recording);
	assert(response_result.detail == "capturing");
	assert(response_result.output == "/sdcard/capture.mp4");

	from_headset::headset_info_packet info{};
	info.recorder_control = true;
	assert(round_trip(info).recorder_control);

	to_headset::packets list_request = to_headset::recorder_list{.request_id = 7};
	assert(std::get<to_headset::recorder_list>(round_trip(list_request)).request_id == 7);

	to_headset::packets pull_request = to_headset::recorder_pull{
	        .request_id = 8,
	        .name = "hypxr-20260814-163301-123.mp4",
	        .offset = 4096,
	        .chunk_size = 16384,
	        .chunk_interval_ms = 40,
	};
	auto pull_result = std::get<to_headset::recorder_pull>(round_trip(pull_request));
	assert(pull_result.request_id == 8);
	assert(pull_result.name == "hypxr-20260814-163301-123.mp4");
	assert(pull_result.offset == 4096);
	assert(pull_result.chunk_size == 16384);
	assert(pull_result.chunk_interval_ms == 40);

	to_headset::packets cancel_request = to_headset::recorder_pull_cancel{.request_id = 9};
	assert(std::get<to_headset::recorder_pull_cancel>(round_trip(cancel_request)).request_id == 9);

	from_headset::packets listing = from_headset::recorder_listing{
	        .request_id = 10,
	        .result = recorder_result::ok,
	        .detail = "2 recordings",
	        .entries = {
	                {.name = "hypxr-20260814-163301-123.mp4", .size = 1234, .modified_s = 1786000000, .complete = true},
	                {.name = "hypxr-20260815-100000-000.mp4.partial", .size = 42, .modified_s = 1786000100, .complete = false},
	        },
	};
	auto listing_result = std::get<from_headset::recorder_listing>(round_trip(listing));
	assert(listing_result.request_id == 10);
	assert(listing_result.entries.size() == 2);
	assert(listing_result.entries[0].name == "hypxr-20260814-163301-123.mp4");
	assert(listing_result.entries[0].size == 1234);
	assert(listing_result.entries[0].modified_s == 1786000000);
	assert(listing_result.entries[0].complete);
	assert(not listing_result.entries[1].complete);

	from_headset::packets begin = from_headset::recorder_transfer_begin{
	        .request_id = 11,
	        .result = recorder_result::ok,
	        .detail = "sending",
	        .size = 1 << 20,
	        .offset = 1 << 10,
	        .modified_s = 1786000000,
	};
	auto begin_result = std::get<from_headset::recorder_transfer_begin>(round_trip(begin));
	assert(begin_result.size == 1 << 20);
	assert(begin_result.offset == 1 << 10);

	from_headset::packets chunk = from_headset::recorder_transfer_chunk{
	        .request_id = 12,
	        .offset = 64,
	        .data = {1, 2, 3, 4, 5},
	};
	auto chunk_result = std::get<from_headset::recorder_transfer_chunk>(round_trip(chunk));
	assert(chunk_result.offset == 64);
	assert((chunk_result.data == std::vector<uint8_t>{1, 2, 3, 4, 5}));

	recorder_digest digest{};
	digest[0] = 0xab;
	digest[31] = 0xcd;
	from_headset::packets end = from_headset::recorder_transfer_end{
	        .request_id = 13,
	        .result = recorder_result::ok,
	        .detail = "complete",
	        .size = 1 << 20,
	        .sha256 = digest,
	        .digest_valid = true,
	};
	auto end_result = std::get<from_headset::recorder_transfer_end>(round_trip(end));
	assert(end_result.size == 1 << 20);
	assert(end_result.sha256 == digest);
	assert(end_result.digest_valid);
}
