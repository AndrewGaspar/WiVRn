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

#include "hypxr_take_mic.h"

#include "hypxr_take_wav.h"

#include <atomic>
#include <cerrno>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <fcntl.h>
#include <spdlog/spdlog.h>
#include <sys/stat.h>
#include <unistd.h>

namespace
{
// About four seconds of 48 kHz stereo. A writer thread that cannot keep up with
// a microphone is a broken device, not a backlog to grow without limit; past
// this the take drops blocks and counts them.
constexpr size_t maximum_queued_bytes = 1 << 22;

struct block
{
	std::vector<uint8_t> data;
	int64_t xr_time_ns = 0;
};

struct mic_state
{
	// Read on the audio callback thread before anything else
	std::atomic<bool> running{false};

	// Serialises start against stop. They are called from the network thread
	// and from the stream scene's destructor, which runs before that thread is
	// joined, so they really can overlap -- and a start that landed in the
	// middle of a stop would move-assign over a still-joinable std::thread,
	// which is std::terminate, not a bug report.
	std::mutex lifecycle;

	std::mutex mutex;
	std::condition_variable cv;
	std::thread worker;
	bool stopping = false;

	std::deque<block> queue;
	std::vector<block> spare;
	size_t queued_bytes = 0;

	// Written under the queue lock by the callback, read by stop()
	std::atomic<uint64_t> frames{0};
	std::atomic<uint64_t> frames_dropped{0};
	std::atomic<int> sample_rate{0};
	std::atomic<int> channels{0};
	std::atomic<int64_t> first_xr_time_ns{0};
	std::atomic<int64_t> last_xr_time_ns{0};

	// Owned by the worker
	int fd = -1;
	std::string partial;
	std::string completed;
	std::string sidecar;
	std::string take_id;
	uint64_t data_bytes = 0;
	std::string error;

	int64_t anchor_xr_ns = 0;
	int64_t anchor_monotonic_ns = 0;
	int64_t anchor_boottime_ns = 0;
};

mic_state & state()
{
	static mic_state instance;
	return instance;
}

int frame_bytes(int channels)
{
	return channels <= 0 ? 2 : channels * 2;
}

bool write_all(int fd, const void * data, size_t size, std::string & error)
{
	const uint8_t * bytes = static_cast<const uint8_t *>(data);
	while (size > 0)
	{
		ssize_t written = ::write(fd, bytes, size);
		if (written < 0)
		{
			if (errno == EINTR)
				continue;
			if (error.empty())
				error = std::string("cannot write the microphone track: ") + strerror(errno);
			return false;
		}
		bytes += written;
		size -= size_t(written);
	}
	return true;
}

std::string json_escape(const std::string & input)
{
	std::string out;
	out.reserve(input.size());
	for (char c: input)
	{
		switch (c)
		{
			case '\\': out += "\\\\"; break;
			case '"': out += "\\\""; break;
			case '\n': out += "\\n"; break;
			default: out += c;
		}
	}
	return out;
}
} // namespace

bool hypxr_take_mic::active()
{
	return state().running.load(std::memory_order_relaxed);
}

void hypxr_take_mic::push(const void * pcm, size_t bytes, int sample_rate, int channels, int64_t xr_time_ns)
{
	auto & self = state();
	if (not self.running.load(std::memory_order_acquire) or bytes == 0)
		return;

	// try_lock, never lock: this runs on the AAudio callback thread, and a take
	// is never allowed to be the reason a microphone stream misses its
	// deadline. A block lost to contention is counted, not waited for.
	std::unique_lock lock(self.mutex, std::try_to_lock);
	if (not lock.owns_lock())
	{
		self.frames_dropped.fetch_add(bytes / frame_bytes(channels), std::memory_order_relaxed);
		return;
	}

	if (self.queued_bytes + bytes > maximum_queued_bytes)
	{
		self.frames_dropped.fetch_add(bytes / frame_bytes(channels), std::memory_order_relaxed);
		return;
	}

	// Reuse a buffer the writer has finished with, so a warmed-up take does no
	// allocation on the audio thread at all.
	block next;
	if (not self.spare.empty())
	{
		next = std::move(self.spare.back());
		self.spare.pop_back();
	}
	next.data.assign(static_cast<const uint8_t *>(pcm), static_cast<const uint8_t *>(pcm) + bytes);
	next.xr_time_ns = xr_time_ns;

	self.queued_bytes += bytes;
	self.queue.push_back(std::move(next));

	if (self.sample_rate.load(std::memory_order_relaxed) == 0)
	{
		self.sample_rate.store(sample_rate, std::memory_order_relaxed);
		self.channels.store(channels, std::memory_order_relaxed);
		self.first_xr_time_ns.store(xr_time_ns, std::memory_order_relaxed);
	}
	self.last_xr_time_ns.store(xr_time_ns, std::memory_order_relaxed);
	self.frames.fetch_add(bytes / frame_bytes(channels), std::memory_order_relaxed);

	lock.unlock();
	self.cv.notify_one();
}

namespace
{
void writer_main()
{
	auto & self = state();
	while (true)
	{
		std::vector<block> pending;
		{
			std::unique_lock lock(self.mutex);
			self.cv.wait(lock, [&] { return self.stopping or not self.queue.empty(); });
			while (not self.queue.empty())
			{
				pending.push_back(std::move(self.queue.front()));
				self.queue.pop_front();
			}
			self.queued_bytes = 0;
			if (pending.empty() and self.stopping)
				return;
		}

		for (auto & entry: pending)
		{
			if (self.fd >= 0 and write_all(self.fd, entry.data.data(), entry.data.size(), self.error))
				self.data_bytes += entry.data.size();
		}

		{
			std::lock_guard lock(self.mutex);
			for (auto & entry: pending)
			{
				entry.data.clear();
				if (self.spare.size() < 8)
					self.spare.push_back(std::move(entry));
			}
		}
	}
}
} // namespace

std::string hypxr_take_mic::start(const std::string & directory,
                                  const std::string & take_id,
                                  int64_t xr_time_ns,
                                  int64_t monotonic_ns,
                                  int64_t boottime_ns)
{
	auto & self = state();
	std::lock_guard lifecycle(self.lifecycle);
	std::lock_guard lock(self.mutex);
	if (self.running.load(std::memory_order_relaxed) or self.worker.joinable())
		return "a take microphone track is already running";
	if (directory.empty() or take_id.empty())
		return "the take has no output directory";

	self.take_id = take_id;
	self.partial = directory + "/" + take_id + "-mic.wav.partial";
	self.completed = directory + "/" + take_id + "-mic.wav";
	self.sidecar = directory + "/" + take_id + "-mic.json";
	self.data_bytes = 0;
	self.error.clear();
	self.frames.store(0, std::memory_order_relaxed);
	self.frames_dropped.store(0, std::memory_order_relaxed);
	self.sample_rate.store(0, std::memory_order_relaxed);
	self.channels.store(0, std::memory_order_relaxed);
	self.first_xr_time_ns.store(0, std::memory_order_relaxed);
	self.last_xr_time_ns.store(0, std::memory_order_relaxed);
	self.anchor_xr_ns = xr_time_ns;
	self.anchor_monotonic_ns = monotonic_ns;
	self.anchor_boottime_ns = boottime_ns;
	self.queue.clear();
	self.queued_bytes = 0;
	self.stopping = false;

	self.fd = ::open(self.partial.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
	if (self.fd < 0)
		return std::string("cannot open ") + self.partial + ": " + strerror(errno);

	// The header cannot be written yet: the sample rate and channel count are
	// whatever the server negotiated for this session, and the first block is
	// what tells us. Reserve its bytes and fill them in at the end.
	const auto placeholder = hypxr_take_wav::header(0, 0, 0);
	if (not write_all(self.fd, placeholder.data(), placeholder.size(), self.error))
	{
		::close(self.fd);
		self.fd = -1;
		return self.error;
	}

	self.running.store(true, std::memory_order_release);
	self.worker = std::thread(writer_main);
	return {};
}

hypxr_take_mic::status hypxr_take_mic::stop()
{
	auto & self = state();
	status result;

	// Held for the whole of the stop, so that a start cannot begin -- and
	// overwrite the fd, the paths and the worker handle -- between clearing
	// the flag and joining the thread.
	std::lock_guard lifecycle(self.lifecycle);

	if (not self.running.exchange(false, std::memory_order_acq_rel))
	{
		result.detail = "no take microphone track was running";
		return result;
	}

	{
		std::lock_guard lock(self.mutex);
		self.stopping = true;
	}
	self.cv.notify_all();
	if (self.worker.joinable())
		self.worker.join();

	const int rate = self.sample_rate.load(std::memory_order_relaxed);
	const int channels = self.channels.load(std::memory_order_relaxed);
	result.frames = self.frames.load(std::memory_order_relaxed);
	result.frames_dropped = self.frames_dropped.load(std::memory_order_relaxed);

	if (self.fd >= 0)
	{
		const auto header = hypxr_take_wav::header(self.data_bytes, rate > 0 ? rate : 48000, channels > 0 ? channels : 1);
		if (::lseek(self.fd, 0, SEEK_SET) != 0 or not write_all(self.fd, header.data(), header.size(), self.error))
		{
			if (self.error.empty())
				self.error = "cannot rewrite the WAV header";
		}
		::fsync(self.fd);
		::close(self.fd);
		self.fd = -1;
	}

	const bool wrote_audio = self.data_bytes > 0;
	if (wrote_audio and self.error.empty())
	{
		if (::rename(self.partial.c_str(), self.completed.c_str()) == 0)
			result.path = self.completed;
		else
		{
			self.error = std::string("cannot finalize ") + self.partial + ": " + strerror(errno);
			result.path = self.partial;
		}
	}
	else
		result.path = self.partial;

	// The sidecar is written whatever happened. A take whose microphone
	// captured nothing is a fact the offline compositor has to know, and an
	// absent file would look like a transfer that had not finished.
	std::string notes;
	if (not wrote_audio)
		notes = "\"no microphone PCM arrived: the WiVRn microphone is not streaming in this session\"";
	if (not self.error.empty())
		notes += (notes.empty() ? "" : ",") + std::string("\"") + json_escape(self.error) + "\"";

	std::string json;
	json += "{\n";
	json += "  \"record\": \"hypxrtake-mic\",\n";
	json += "  \"record_version\": 1,\n";
	json += "  \"take\": \"" + json_escape(self.take_id) + "\",\n";
	json += "  \"source\": \"wivrn-mic-tee\",\n";
	json += "  \"format\": \"pcm_s16le\",\n";
	json += "  \"container\": \"wav\",\n";
	json += "  \"start_t_device_ns\": " + std::to_string(self.first_xr_time_ns.load(std::memory_order_relaxed)) + ",\n";
	json += "  \"end_t_device_ns\": " + std::to_string(self.last_xr_time_ns.load(std::memory_order_relaxed)) + ",\n";
	json += "  \"t_device_ns_domain\": \"xr_time\",\n";
	json += "  \"sample_rate_hz\": " + std::to_string(rate) + ",\n";
	json += "  \"channels\": " + std::to_string(channels) + ",\n";
	json += "  \"frames\": " + std::to_string(result.frames) + ",\n";
	json += "  \"frames_dropped\": " + std::to_string(result.frames_dropped) + ",\n";
	json += "  \"bytes\": " + std::to_string(self.data_bytes) + ",\n";
	json += "  \"clock_anchor\": {\"xr_time_ns\": " + std::to_string(self.anchor_xr_ns) +
	        ", \"monotonic_ns\": " + std::to_string(self.anchor_monotonic_ns) +
	        ", \"boottime_ns\": " + std::to_string(self.anchor_boottime_ns) + "},\n";
	json += "  \"notes\": [" + notes + "]\n";
	json += "}\n";

	const std::string sidecar_temporary = self.sidecar + ".tmp";
	int sidecar_fd = ::open(sidecar_temporary.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
	if (sidecar_fd >= 0)
	{
		std::string ignored;
		write_all(sidecar_fd, json.data(), json.size(), ignored);
		::fsync(sidecar_fd);
		::close(sidecar_fd);
		if (::rename(sidecar_temporary.c_str(), self.sidecar.c_str()) != 0)
			spdlog::warn("cannot finalize {}", self.sidecar);
	}
	else
		spdlog::warn("cannot write {}", self.sidecar);

	result.active = false;
	result.detail = self.error.empty()
	                        ? (wrote_audio
	                                   ? std::to_string(result.frames) + " microphone frames" +
	                                             (result.frames_dropped ? ", " + std::to_string(result.frames_dropped) + " dropped" : "")
	                                   : "no microphone PCM arrived: the WiVRn microphone is not streaming in this session")
	                        : self.error;
	spdlog::info("take microphone track stopped: {}", result.detail);
	return result;
}

hypxr_take_mic::status hypxr_take_mic::current()
{
	auto & self = state();
	status result;
	result.active = self.running.load(std::memory_order_relaxed);
	result.frames = self.frames.load(std::memory_order_relaxed);
	result.frames_dropped = self.frames_dropped.load(std::memory_order_relaxed);
	if (not result.active)
	{
		result.detail = "microphone not being recorded";
		return result;
	}
	result.detail = std::to_string(result.frames) + " microphone frames";
	if (result.frames == 0)
		result.detail += " (no PCM yet: is the WiVRn microphone streaming?)";
	else if (result.frames_dropped)
		result.detail += ", " + std::to_string(result.frames_dropped) + " dropped";
	return result;
}
