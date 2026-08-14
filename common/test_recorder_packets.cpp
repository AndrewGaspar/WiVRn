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
}
