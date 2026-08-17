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

// One ffmpeg child with a pipe on its stdin.
//
// A take needs three of these (two eyes and the app audio) and nothing else
// about encoding: ffmpeg owns the codecs, the container and the muxing, and the
// server owns only "here are the next bytes". The child's stderr goes to a log
// file inside the bundle, so a take that produced a short file says why without
// anyone having to reproduce it.

#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace wivrn
{

// Whether an ffmpeg that could run is on PATH. Checked at take start so a take
// refuses up front instead of producing a bundle with empty video in it.
bool ffmpeg_available();

class ffmpeg_pipe
{
	int stdin_fd = -1;
	int child_pid = -1;
	bool broken = false;
	uint64_t bytes_written_count = 0;
	std::string description;

public:
	// args are the ffmpeg arguments after argv[0]; the output path must
	// already be among them. log_path receives the child's stderr.
	ffmpeg_pipe(std::vector<std::string> args, const std::string & log_path, std::string description);
	~ffmpeg_pipe();

	ffmpeg_pipe(const ffmpeg_pipe &) = delete;
	ffmpeg_pipe & operator=(const ffmpeg_pipe &) = delete;

	// Blocks until ffmpeg has taken everything, which is the back pressure
	// that makes the writer thread -- never the compositor -- the one that
	// waits. Returns false once the child is gone; every later call is a
	// no-op, so a dead encoder degrades a take instead of ending it.
	bool write(std::span<const uint8_t> data);

	// Closes stdin and reaps the child, waiting up to timeout_ms for it to
	// finish muxing before it is killed. Returns the exit status, or -1.
	int finish(int timeout_ms = 15000);

	bool alive() const
	{
		return child_pid > 0 and not broken;
	}

	uint64_t bytes_written() const
	{
		return bytes_written_count;
	}
};

// Blocks SIGPIPE on the calling thread, so a write to a dead ffmpeg is an EPIPE
// return rather than a signal that kills the whole server. Called once by every
// thread that owns an ffmpeg_pipe.
void block_sigpipe_on_this_thread();

} // namespace wivrn
