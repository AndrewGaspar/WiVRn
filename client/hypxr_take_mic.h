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

#include <cstddef>
#include <cstdint>
#include <string>

// The device-side take's microphone track: the raw PCM the client already
// captures, written to disk unencoded and unmixed.
//
// It is a tee of the client's own microphone stream rather than a second
// capture. The client opens its AAudio input stream in EXCLUSIVE sharing mode
// whenever the server negotiates a microphone, and a second input stream in the
// same process is exactly the contention this tree already fights with a
// silence watchdog. Teeing costs one relaxed atomic load per audio callback and
// cannot fail in a way that touches the live stream.
//
// The stamps are the client's own XrTime -- the same clock every streamed
// packet carries -- so the microphone track needs no clock conversion at all,
// unlike the cameras.
//
// Everything here is safe to call from the AAudio callback: push() takes the
// queue lock with try_lock and drops the block rather than ever waiting, and
// the take's JSON says how many frames that cost.
class hypxr_take_mic
{
public:
	struct status
	{
		bool active = false;
		std::string detail;
		std::string path;
		uint64_t frames = 0;
		uint64_t frames_dropped = 0;
	};

	// One relaxed load. Called on the audio callback thread before anything
	// else, so a take that is not running costs the live stream nothing.
	static bool active();

	// The exact PCM the client is about to send, stamped with the same XrTime.
	// Interleaved 16-bit samples, as the client's AAudio stream is built.
	static void push(const void * pcm, size_t bytes, int sample_rate, int channels, int64_t xr_time_ns);

	// Starts writing <directory>/<take_id>-mic.wav.partial. Returns an empty
	// string on success, or why it could not start.
	static std::string start(const std::string & directory,
	                         const std::string & take_id,
	                         int64_t xr_time_ns,
	                         int64_t monotonic_ns,
	                         int64_t boottime_ns);

	// Finishes the WAV, writes <take_id>-mic.json beside it, and renames both
	// into place. Safe to call when no take is running.
	static status stop();

	static status current();
};
