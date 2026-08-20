/*
 * WiVRn VR streaming
 * Copyright (C) 2026  Andrew Gaspar <andrew.gaspar@outlook.com>
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <https://www.gnu.org/licenses/>.
 */

#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>

// The 44-byte canonical RIFF/WAVE header for interleaved 16-bit PCM.
//
// WAV and not FLAC: the take's microphone track is meant to be the raw device
// PCM, and the headset has no FLAC encoder that can be reached from the client
// process without pulling in a codec library or bouncing the audio through
// MediaCodec in another process. WAV is lossless, has no dependency, and
// `ffmpeg -i take-mic.wav take-mic.flac` is a one-line post step on a host that
// is going to run an offline compositor over the take anyway. Choosing AAC in
// an .m4a instead would have made the "raw PCM" claim false.
//
// A take writes this twice: once with zeros, to reserve the bytes before the
// session's sample rate is known, and once at the end with the real sizes.
namespace hypxr_take_wav
{
constexpr size_t header_size = 44;

namespace details
{
inline void put32(std::array<uint8_t, header_size> & out, size_t offset, uint32_t value)
{
	out[offset + 0] = uint8_t(value & 0xff);
	out[offset + 1] = uint8_t((value >> 8) & 0xff);
	out[offset + 2] = uint8_t((value >> 16) & 0xff);
	out[offset + 3] = uint8_t((value >> 24) & 0xff);
}

inline void put16(std::array<uint8_t, header_size> & out, size_t offset, uint16_t value)
{
	out[offset + 0] = uint8_t(value & 0xff);
	out[offset + 1] = uint8_t((value >> 8) & 0xff);
}

inline void put_tag(std::array<uint8_t, header_size> & out, size_t offset, const char (&tag)[5])
{
	for (size_t i = 0; i < 4; ++i)
		out[offset + i] = uint8_t(tag[i]);
}
} // namespace details

inline std::array<uint8_t, header_size> header(uint64_t data_bytes, int sample_rate, int channels)
{
	// RIFF sizes are 32-bit. A take long enough to overflow one is four hours
	// of 48 kHz stereo; clamping keeps the file readable up to that point
	// instead of wrapping the length to something a player believes.
	constexpr uint64_t maximum = 0xffffffffull - header_size;
	const uint32_t data = uint32_t(std::min<uint64_t>(data_bytes, maximum));
	const uint16_t block_align = uint16_t(std::max(channels, 0) * 2);
	const uint32_t byte_rate = uint32_t(std::max(sample_rate, 0)) * block_align;

	std::array<uint8_t, header_size> out{};
	details::put_tag(out, 0, "RIFF");
	details::put32(out, 4, uint32_t(36 + data));
	details::put_tag(out, 8, "WAVE");
	details::put_tag(out, 12, "fmt ");
	details::put32(out, 16, 16);                              // PCM chunk size
	details::put16(out, 20, 1);                               // format: PCM
	details::put16(out, 22, uint16_t(std::max(channels, 0))); // channels
	details::put32(out, 24, uint32_t(std::max(sample_rate, 0)));
	details::put32(out, 28, byte_rate);
	details::put16(out, 32, block_align);
	details::put16(out, 34, 16); // bits per sample
	details::put_tag(out, 36, "data");
	details::put32(out, 40, data);
	return out;
}
} // namespace hypxr_take_wav
