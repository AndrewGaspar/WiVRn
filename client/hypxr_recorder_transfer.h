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

#include "wivrn_packets.h"

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

// Serves the headset's own recorder output directory to the host over the
// control connection.
//
// Everything that touches storage or blocks on socket back-pressure runs on a
// dedicated thread: the network thread also feeds the video decoders and must
// never wait for flash or for the radio. Requests are answered even when they
// fail, so the host never waits for a packet that will not come.
//
// The directory is the only thing that is ever opened. Requests name a bare
// recording, never a path, and the name has to satisfy the whitelist in
// common/hypxr_recording_name.h before anything is opened.
class hypxr_recorder_transfer
{
public:
	using send_fn = std::function<void(wivrn::from_headset::packets &&)>;

	// An empty directory answers every request with "unsupported"
	hypxr_recorder_transfer(std::string directory, send_fn send);
	~hypxr_recorder_transfer();

	hypxr_recorder_transfer(const hypxr_recorder_transfer &) = delete;
	hypxr_recorder_transfer & operator=(const hypxr_recorder_transfer &) = delete;

	// Called from the network thread
	void list(uint64_t request_id);
	void pull(const wivrn::to_headset::recorder_pull & request);
	void cancel(uint64_t request_id);

	// Stops a running transfer and joins the worker
	void shutdown();

private:
	struct pull_job
	{
		uint64_t request_id;
		std::string name;
		uint64_t offset;
	};

	void run();
	void serve_list(uint64_t request_id);
	void serve_pull(const pull_job & job);

	// Waits between chunks, and returns false if the transfer must stop
	bool pace(uint32_t interval_ms);
	void serve_pending_lists();

	void send_end(uint64_t request_id, wivrn::recorder_result result, std::string detail, uint64_t size = 0);

	// A transfer is over the moment its last packet leaves, not when the worker
	// gets back around to saying so. Does nothing for a request that is not the
	// running one.
	void mark_pull_finished(uint64_t request_id);

	// Only started when a request needs it
	void ensure_worker();

	const std::string directory;
	send_fn send;

	std::mutex mutex;
	std::condition_variable cv;
	std::thread worker;
	bool stopping = false;
	std::vector<uint64_t> list_requests;
	std::optional<pull_job> queued_pull;
	uint64_t active_pull = 0;
	// The last transfer that ran to an end packet. A re-pace can arrive after
	// the file has already been sent; without this it would look like a request
	// to send the tail a second time.
	uint64_t completed_pull = 0;
	bool cancel_active = false;

	// The host's airtime budget, updated in place when the streaming state
	// changes during a transfer
	std::atomic<uint32_t> chunk_size = 65536;
	std::atomic<uint32_t> chunk_interval_ms = 0;
};
