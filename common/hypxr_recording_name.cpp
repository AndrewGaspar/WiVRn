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

// hypxr-YYYYMMDD-HHMMSS-mmm[-N], the stem produced by HypxrRecordingFiles
bool take_stem(std::string_view & name)
{
	if (not take_literal(name, "hypxr-"))
		return false;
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

	// Optional de-duplication suffix, bounded so a name can never grow without limit
	if (name.starts_with("-"))
	{
		name.remove_prefix(1);
		size_t digits = 0;
		while (digits < name.size() and name[digits] >= '0' and name[digits] <= '9')
			++digits;
		if (digits == 0 or digits > 4)
			return false;
		name.remove_prefix(digits);
	}

	return true;
}
} // namespace

bool wivrn::is_valid_recording_name(std::string_view name)
{
	if (not take_stem(name))
		return false;

	return name == ".mp4" or name == ".json";
}

std::string wivrn::recording_sidecar_name(std::string_view name)
{
	if (not is_valid_recording_name(name) or not name.ends_with(".mp4"))
		return {};

	name.remove_suffix(4);
	return std::string(name) + ".json";
}
