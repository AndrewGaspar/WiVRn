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

// The one subdirectory of the recorder output directory that may appear in a
// transferable name, including its trailing separator. A device-side take puts
// its per-camera videos there and nothing else is ever nested.
inline constexpr std::string_view camera_subdirectory = "cameras/";

// Names of finished HypXR recordings, as produced on the headset:
//
//   hypxr-YYYYMMDD-HHMMSS-mmm[-N].mp4         MediaProjection recording
//   hypxr-YYYYMMDD-HHMMSS-mmm[-N].json        its sidecar
//   hypxrtake-<stamp>-cameras.jsonl           device-side take, camera record
//   hypxrtake-<stamp>-mic.wav                 device-side take, raw microphone
//   hypxrtake-<stamp>-mic.json                its sidecar
//   cameras/hypxrtake-<stamp>-camL.mp4        device-side take, left camera
//   cameras/hypxrtake-<stamp>-camR.mp4        device-side take, right camera
//
// This is the only thing the host is ever allowed to ask the headset for. It is
// deliberately a whitelist: no dot segment, no absolute path, no in-progress
// ".partial" name and no separator other than the single fixed "cameras/"
// prefix on exactly the two camera videos can satisfy it, so a validated name
// can only ever resolve inside the recorder output directory.
bool is_valid_recording_name(std::string_view name);

// True when a valid name belongs to a device-side take rather than to a
// MediaProjection recording. Takes have no per-file ".json" sidecar of their
// own -- their metadata is the take's shared record -- so callers that pair a
// recording with its sidecar must not do so for these.
bool is_take_file_name(std::string_view name);

// Returns the ".json" sidecar name for a valid MediaProjection ".mp4" recording
// name, or an empty string if there is none.
std::string recording_sidecar_name(std::string_view name);

} // namespace wivrn
