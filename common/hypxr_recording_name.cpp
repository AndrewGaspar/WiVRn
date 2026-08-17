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

#include "hypxr_recording_name.h"

#include <cstddef>

namespace
{
bool take_literal(std::string_view & name, std::string_view expected)
{
	if (not name.starts_with(expected))
		return false;
	name.remove_prefix(expected.size());
	return true;
}

bool take_digits(std::string_view & name, size_t count)
{
	if (name.size() < count)
		return false;
	for (size_t i = 0; i < count; ++i)
	{
		if (name[i] < '0' or name[i] > '9')
			return false;
	}
	name.remove_prefix(count);
	return true;
}

// YYYYMMDD-HHMMSS-mmm[-N], the stamp shared by every name below
bool take_stamp(std::string_view & name)
{
	if (not take_digits(name, 8))
		return false;
	if (not take_literal(name, "-"))
		return false;
	if (not take_digits(name, 6))
		return false;
	if (not take_literal(name, "-"))
		return false;
	if (not take_digits(name, 3))
		return false;

	// Optional de-duplication suffix, bounded so a name can never grow without
	// limit. It is consumed only when it really is one: a take's file names
	// follow the stamp with their own "-" separator, so a hyphen here is not
	// on its own evidence of a de-duplication counter. Anything left over is
	// still matched literally by the caller, which is what rejects a bare "-"
	// or an over-long counter.
	if (name.starts_with("-"))
	{
		size_t digits = 0;
		while (1 + digits < name.size() and name[1 + digits] >= '0' and name[1 + digits] <= '9')
			++digits;
		if (digits > 0 and digits <= 4)
			name.remove_prefix(1 + digits);
	}

	return true;
}

// hypxr-<stamp>, the stem produced by HypxrRecordingFiles
bool take_recording_stem(std::string_view & name)
{
	return take_literal(name, "hypxr-") and take_stamp(name);
}

// hypxrtake-<stamp>, the stem produced by HypxrTakeFiles. It cannot be confused
// with the recording stem above: that one requires a separator where this one
// has a letter.
bool take_take_stem(std::string_view & name)
{
	return take_literal(name, "hypxrtake-") and take_stamp(name);
}
} // namespace

bool wivrn::is_valid_recording_name(std::string_view name)
{
	// The only nesting there is. It is spelled as a fixed literal rather than
	// as "one path component", so no other subdirectory -- and no dot segment
	// dressed up as one -- can ever be reached through it.
	if (name.starts_with(camera_subdirectory))
	{
		std::string_view leaf = name.substr(camera_subdirectory.size());
		if (not take_take_stem(leaf))
			return false;
		return leaf == "-camL.mp4" or leaf == "-camR.mp4";
	}

	std::string_view rest = name;
	if (take_take_stem(rest))
		return rest == "-cameras.jsonl" or rest == "-mic.wav" or rest == "-mic.json";

	rest = name;
	if (not take_recording_stem(rest))
		return false;

	return rest == ".mp4" or rest == ".json";
}

bool wivrn::is_take_file_name(std::string_view name)
{
	if (not is_valid_recording_name(name))
		return false;

	if (name.starts_with(camera_subdirectory))
		name.remove_prefix(camera_subdirectory.size());

	return name.starts_with("hypxrtake-");
}

std::string wivrn::recording_sidecar_name(std::string_view name)
{
	if (not is_valid_recording_name(name) or is_take_file_name(name) or not name.ends_with(".mp4"))
		return {};

	name.remove_suffix(4);
	return std::string(name) + ".json";
}
