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

#include <string>
#include <string_view>

namespace wivrn
{

// Names of finished HypXR recordings, as produced by HypxrRecordingFiles on the
// headset: hypxr-YYYYMMDD-HHMMSS-mmm[-N].mp4 and its .json sidecar.
//
// This is the only thing the host is ever allowed to ask the headset for. It is
// deliberately a whitelist: no directory separator, no dot segment, no absolute
// path and no in-progress ".partial" name can satisfy it, so a validated name
// can only ever resolve inside the recorder output directory.
bool is_valid_recording_name(std::string_view name);

// Returns the ".json" sidecar name for a valid ".mp4" recording name, or an
// empty string if there is none.
std::string recording_sidecar_name(std::string_view name);

} // namespace wivrn
