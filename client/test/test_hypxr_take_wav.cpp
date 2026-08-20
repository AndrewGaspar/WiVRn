// The take's microphone container. A WAV header is forty-four bytes of
// little-endian arithmetic that no player will complain about until it is
// wrong, at which point a take that captured perfectly good audio is unusable,
// so every field is checked here rather than in a headset.

#include "hypxr_take_wav.h"

#include <cassert>
#include <cstdint>
#include <cstdio>
#include <string>

namespace
{
uint32_t read32(const std::array<uint8_t, hypxr_take_wav::header_size> & header, size_t offset)
{
	return uint32_t(header[offset]) |
	       (uint32_t(header[offset + 1]) << 8) |
	       (uint32_t(header[offset + 2]) << 16) |
	       (uint32_t(header[offset + 3]) << 24);
}

uint16_t read16(const std::array<uint8_t, hypxr_take_wav::header_size> & header, size_t offset)
{
	return uint16_t(uint16_t(header[offset]) | (uint16_t(header[offset + 1]) << 8));
}

std::string tag(const std::array<uint8_t, hypxr_take_wav::header_size> & header, size_t offset)
{
	return std::string(reinterpret_cast<const char *>(header.data()) + offset, 4);
}
} // namespace

int main()
{
	// One second of 48 kHz mono, which is what the client's microphone stream
	// is built as unless the server negotiates something else.
	const auto mono = hypxr_take_wav::header(48000 * 2, 48000, 1);
	assert(tag(mono, 0) == "RIFF");
	assert(tag(mono, 8) == "WAVE");
	assert(tag(mono, 12) == "fmt ");
	assert(tag(mono, 36) == "data");
	assert(read32(mono, 16) == 16);
	assert(read16(mono, 20) == 1);
	assert(read16(mono, 22) == 1);
	assert(read32(mono, 24) == 48000);
	assert(read32(mono, 28) == 48000 * 2);
	assert(read16(mono, 32) == 2);
	assert(read16(mono, 34) == 16);
	assert(read32(mono, 40) == 48000 * 2);
	assert(read32(mono, 4) == 36 + 48000 * 2);

	const auto stereo = hypxr_take_wav::header(96000 * 4, 48000, 2);
	assert(read16(stereo, 22) == 2);
	assert(read16(stereo, 32) == 4);
	assert(read32(stereo, 28) == 48000 * 4);
	assert(read32(stereo, 40) == 96000 * 4);

	// The placeholder a take writes before it knows the session's format: a
	// valid, empty file rather than a truncated one.
	const auto placeholder = hypxr_take_wav::header(0, 0, 0);
	assert(tag(placeholder, 0) == "RIFF");
	assert(read32(placeholder, 4) == 36);
	assert(read32(placeholder, 40) == 0);
	assert(read32(placeholder, 28) == 0);

	// A take longer than a 32-bit RIFF can describe is clamped, not wrapped: a
	// wrapped length makes a player believe a four-hour file is four seconds.
	const auto huge = hypxr_take_wav::header(uint64_t(1) << 40, 48000, 2);
	assert(read32(huge, 40) == 0xffffffffu - hypxr_take_wav::header_size);
	assert(read32(huge, 4) == 36 + (0xffffffffu - hypxr_take_wav::header_size));

	std::printf("take wav header tests passed\n");
}
