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

#include "hypxr_recorder_transfer.h"

#include "hypxr_recording_name.h"
#include "hypxr_sha256.h"
#include "utils/named_thread.h"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <spdlog/spdlog.h>
#include <sys/stat.h>
#include <unistd.h>

using namespace wivrn;

namespace
{
// A recorder directory holds one file per capture plus one sidecar; this is only
// a bound on how much a hostile or broken directory can make us serialize.
constexpr size_t max_listed_entries = 512;

// Never read more than this in one go, whatever the host asked for
constexpr uint32_t max_chunk_size = 1 << 20;
constexpr uint32_t min_chunk_size = 1 << 12;

// Bytes skipped for a resumed transfer are read at full speed: they are hashed,
// not sent, so they cost storage bandwidth and no airtime.
constexpr size_t skip_block_size = 1 << 20;

struct fd_holder
{
	int fd = -1;

	explicit fd_holder(int fd) :
	        fd(fd) {}
	fd_holder(const fd_holder &) = delete;
	fd_holder & operator=(const fd_holder &) = delete;
	fd_holder(fd_holder && other) noexcept :
	        fd(other.fd)
	{
		other.fd = -1;
	}
	fd_holder & operator=(fd_holder && other) noexcept
	{
		std::swap(fd, other.fd);
		return *this;
	}
	~fd_holder()
	{
		if (fd >= 0)
			::close(fd);
	}
};

// Appends every transferable file of one open directory to the listing, naming
// each one as the host must ask for it: bare in the recorder directory itself,
// and prefixed with "cameras/" one level down.
void list_directory(DIR * dir, std::string_view prefix, from_headset::recorder_listing & listing)
{
	const int dir_fd = ::dirfd(dir);
	while (dirent * entry = ::readdir(dir))
	{
		if (listing.entries.size() >= max_listed_entries)
			break;

		std::string name = std::string(prefix) + entry->d_name;
		// A MediaProjection recording is listed by its video alone -- its
		// sidecar is pulled with it, not chosen separately. Every file of a
		// device-side take is its own output and is listed on its own.
		const bool complete = is_valid_recording_name(name) and (name.ends_with(".mp4") or is_take_file_name(name));
		const bool in_progress = name.ends_with(".partial") and is_valid_recording_name(std::string_view(name).substr(0, name.size() - 8));
		if (not complete and not in_progress)
			continue;

		struct stat st;
		if (::fstatat(dir_fd, entry->d_name, &st, AT_SYMLINK_NOFOLLOW) != 0)
			continue;
		if (not S_ISREG(st.st_mode))
			continue;

		listing.entries.push_back(recorder_entry{
		        .name = std::move(name),
		        .size = uint64_t(st.st_size),
		        .modified_s = int64_t(st.st_mtime),
		        .complete = complete,
		});
	}
}

std::string errno_detail(const char * what, int error)
{
	return std::string(what) + ": " + strerror(error);
}
} // namespace

hypxr_recorder_transfer::hypxr_recorder_transfer(std::string directory, send_fn send) :
        directory(std::move(directory)), send(std::move(send))
{
}

hypxr_recorder_transfer::~hypxr_recorder_transfer()
{
	shutdown();
}

void hypxr_recorder_transfer::shutdown()
{
	{
		std::lock_guard lock(mutex);
		if (stopping)
			return;
		stopping = true;
		cancel_active = true;
	}
	cv.notify_all();

	if (worker.joinable())
		worker.join();
}

void hypxr_recorder_transfer::ensure_worker()
{
	if (not worker.joinable())
		worker = utils::named_thread("recorder_transfer", &hypxr_recorder_transfer::run, this);
}

void hypxr_recorder_transfer::list(uint64_t request_id)
{
	{
		std::unique_lock lock(mutex);
		if (stopping)
		{
			lock.unlock();
			send(from_headset::recorder_listing{
			        .request_id = request_id,
			        .result = recorder_result::internal_error,
			        .detail = "the headset is disconnecting",
			});
			return;
		}
		list_requests.push_back(request_id);
		ensure_worker();
	}
	cv.notify_all();
}

void hypxr_recorder_transfer::pull(const to_headset::recorder_pull & request)
{
	const uint32_t size = std::clamp(request.chunk_size, min_chunk_size, max_chunk_size);

	{
		std::unique_lock lock(mutex);
		if (stopping)
		{
			lock.unlock();
			send_end(request.request_id, recorder_result::internal_error, "the headset is disconnecting");
			return;
		}

		// A re-pace for a transfer that already ended: the file is on its way,
		// there is nothing left to pace and nothing to send again.
		if (request.request_id == completed_pull)
			return;

		// Same request id: the server is re-pacing a transfer that is already
		// running, not asking for a second copy of the file.
		if (request.request_id == active_pull or (queued_pull and queued_pull->request_id == request.request_id))
		{
			chunk_size = size;
			chunk_interval_ms = request.chunk_interval_ms;
			lock.unlock();
			cv.notify_all();
			spdlog::info("recorder transfer {} re-paced to {} bytes every {} ms", request.request_id, size, request.chunk_interval_ms);
			return;
		}

		if (active_pull or queued_pull)
		{
			lock.unlock();
			send_end(request.request_id, recorder_result::rejected, "a recorder transfer is already in progress");
			return;
		}

		chunk_size = size;
		chunk_interval_ms = request.chunk_interval_ms;
		queued_pull = pull_job{
		        .request_id = request.request_id,
		        .name = request.name,
		        .offset = request.offset,
		};
		ensure_worker();
	}
	cv.notify_all();
}

void hypxr_recorder_transfer::cancel(uint64_t request_id)
{
	{
		std::unique_lock lock(mutex);
		if (queued_pull and queued_pull->request_id == request_id)
		{
			queued_pull.reset();
			lock.unlock();
			send_end(request_id, recorder_result::rejected, "transfer cancelled before it started");
			return;
		}
		if (active_pull != request_id)
			return;
		cancel_active = true;
	}
	cv.notify_all();
}

// A transfer stops being the active one the instant its last packet is on the
// wire, not once the worker gets back around to its own bookkeeping. A host
// that pulls a device-side take pulls five files in a row, each one issued as
// soon as the previous one's end packet arrives, and without this it would
// occasionally be told a transfer was already in progress when the only one
// had just finished.
//
// Guarded on the id so that answering some other request -- a rejection, a
// cancelled queue entry -- can never retire a transfer that is still running.
void hypxr_recorder_transfer::retire_active(uint64_t request_id)
{
	std::lock_guard lock(mutex);
	if (active_pull != request_id)
		return;
	active_pull = 0;
	completed_pull = request_id;
}

void hypxr_recorder_transfer::send_end(uint64_t request_id, recorder_result result, std::string detail, uint64_t size)
{
	retire_active(request_id);
	send(from_headset::recorder_transfer_end{
	        .request_id = request_id,
	        .result = result,
	        .detail = std::move(detail),
	        .size = size,
	        .sha256 = {},
	        .digest_valid = false,
	});
}

void hypxr_recorder_transfer::run()
{
	while (true)
	{
		std::unique_lock lock(mutex);
		cv.wait(lock, [this] { return stopping or not list_requests.empty() or queued_pull.has_value(); });
		if (stopping)
			return;

		if (not list_requests.empty())
		{
			auto requests = std::move(list_requests);
			list_requests.clear();
			lock.unlock();
			for (uint64_t request_id: requests)
				serve_list(request_id);
			continue;
		}

		pull_job job = *queued_pull;
		queued_pull.reset();
		active_pull = job.request_id;
		cancel_active = false;
		lock.unlock();

		serve_pull(job);

		lock.lock();
		active_pull = 0;
		completed_pull = job.request_id;
		cancel_active = false;
	}
}

void hypxr_recorder_transfer::serve_pending_lists()
{
	std::vector<uint64_t> requests;
	{
		std::lock_guard lock(mutex);
		if (list_requests.empty())
			return;
		requests = std::move(list_requests);
		list_requests.clear();
	}
	for (uint64_t request_id: requests)
		serve_list(request_id);
}

bool hypxr_recorder_transfer::pace(uint32_t interval_ms)
{
	std::unique_lock lock(mutex);
	if (stopping or cancel_active)
		return false;
	if (interval_ms == 0)
		return true;

	cv.wait_for(lock, std::chrono::milliseconds(interval_ms), [this] { return stopping or cancel_active; });
	return not(stopping or cancel_active);
}

void hypxr_recorder_transfer::serve_list(uint64_t request_id)
{
	from_headset::recorder_listing listing{
	        .request_id = request_id,
	        .result = recorder_result::ok,
	        .detail = "",
	};

	if (directory.empty())
	{
		listing.result = recorder_result::unsupported;
		listing.detail = "recorder support is disabled in this build";
		send(std::move(listing));
		return;
	}

	DIR * dir = ::opendir(directory.c_str());
	if (not dir)
	{
		// An empty listing rather than an error: the directory only exists once
		// something has been recorded.
		if (errno == ENOENT)
		{
			listing.detail = "no recordings";
			send(std::move(listing));
			return;
		}
		listing.result = recorder_result::internal_error;
		listing.detail = errno_detail("cannot read the recorder directory", errno);
		send(std::move(listing));
		return;
	}

	list_directory(dir, "", listing);

	// A device-side take writes its per-camera videos one level down. That is
	// the only nesting there is, and it is entered by its literal name so no
	// other directory can be enumerated through this path.
	//
	// Opened relative to the directory already held, with O_NOFOLLOW, so a
	// symbolic link planted where "cameras" should be cannot get even its names
	// and sizes enumerated -- the same rule the pull path applies to the file.
	if (listing.entries.size() < max_listed_entries)
	{
		const int camera_fd = ::openat(::dirfd(dir),
		                               std::string(camera_subdirectory.substr(0, camera_subdirectory.size() - 1)).c_str(),
		                               O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
		if (camera_fd >= 0)
		{
			if (DIR * cameras = ::fdopendir(camera_fd))
			{
				list_directory(cameras, camera_subdirectory, listing);
				::closedir(cameras);
			}
			else
				::close(camera_fd);
		}
	}
	::closedir(dir);

	std::ranges::sort(listing.entries, [](const recorder_entry & a, const recorder_entry & b) {
		if (a.modified_s != b.modified_s)
			return a.modified_s < b.modified_s;
		return a.name < b.name;
	});

	listing.detail = std::to_string(listing.entries.size()) + " recordings";
	send(std::move(listing));
}

void hypxr_recorder_transfer::serve_pull(const pull_job & job)
{
	if (directory.empty())
	{
		send_end(job.request_id, recorder_result::unsupported, "recorder support is disabled in this build");
		return;
	}

	// The host names a recording, never a path: anything that is not a finished
	// recording produced by this application is refused before it is opened.
	if (not is_valid_recording_name(job.name))
	{
		send_end(job.request_id, recorder_result::rejected, "not a recording name");
		return;
	}

	fd_holder dir(::open(directory.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC));
	if (dir.fd < 0)
	{
		send_end(job.request_id, recorder_result::internal_error, errno_detail("cannot open the recorder directory", errno));
		return;
	}

	// A take's camera video is one level down. Walk into that directory
	// explicitly, with the same O_NOFOLLOW the file itself gets, so a symbolic
	// link planted where "cameras" should be cannot redirect the read either.
	std::string leaf = job.name;
	if (leaf.starts_with(camera_subdirectory))
	{
		leaf = leaf.substr(camera_subdirectory.size());
		fd_holder subdirectory(::openat(dir.fd,
		                                std::string(camera_subdirectory.substr(0, camera_subdirectory.size() - 1)).c_str(),
		                                O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
		if (subdirectory.fd < 0)
		{
			const int error = errno;
			if (error == ENOENT)
				send_end(job.request_id, recorder_result::rejected, "no such recording");
			else if (error == ELOOP or error == ENOTDIR)
				send_end(job.request_id, recorder_result::rejected, "the camera directory is not a directory");
			else
				send_end(job.request_id, recorder_result::internal_error, errno_detail("cannot open the camera directory", error));
			return;
		}
		dir = std::move(subdirectory);
	}

	// O_NOFOLLOW so a symbolic link planted in the recorder directory cannot
	// make us read anything outside it.
	fd_holder file(::openat(dir.fd, leaf.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC));
	if (file.fd < 0)
	{
		const int error = errno;
		if (error == ENOENT)
			send_end(job.request_id, recorder_result::rejected, "no such recording");
		else if (error == ELOOP)
			send_end(job.request_id, recorder_result::rejected, "recording is a symbolic link");
		else
			send_end(job.request_id, recorder_result::internal_error, errno_detail("cannot open the recording", error));
		return;
	}

	struct stat st;
	if (::fstat(file.fd, &st) != 0)
	{
		send_end(job.request_id, recorder_result::internal_error, errno_detail("cannot stat the recording", errno));
		return;
	}
	if (not S_ISREG(st.st_mode))
	{
		send_end(job.request_id, recorder_result::rejected, "recording is not a regular file");
		return;
	}

	const uint64_t size = uint64_t(st.st_size);
	if (job.offset > size)
	{
		send_end(job.request_id, recorder_result::rejected, "resume offset is past the end of the recording", size);
		return;
	}

	send(from_headset::recorder_transfer_begin{
	        .request_id = job.request_id,
	        .result = recorder_result::ok,
	        .detail = "sending " + job.name,
	        .size = size,
	        .offset = job.offset,
	        .modified_s = int64_t(st.st_mtime),
	});

	spdlog::info("recorder transfer {} started: {} ({} bytes from {})", job.request_id, job.name, size, job.offset);

	try
	{
		// The digest always covers the whole file, even when only the tail is
		// sent, so a resumed transfer proves the host reassembled exactly the
		// file the headset holds.
		sha256 digest;
		uint64_t position = 0;

		while (position < job.offset)
		{
			std::vector<uint8_t> buffer(std::min<uint64_t>(skip_block_size, job.offset - position));
			ssize_t got = ::read(file.fd, buffer.data(), buffer.size());
			if (got < 0)
			{
				send_end(job.request_id, recorder_result::internal_error, errno_detail("cannot read the recording", errno), size);
				return;
			}
			if (got == 0)
			{
				send_end(job.request_id, recorder_result::internal_error, "the recording shrank while it was being read", size);
				return;
			}
			digest.update(buffer.data(), size_t(got));
			position += uint64_t(got);

			serve_pending_lists();
			bool cancelled = false;
			{
				std::lock_guard lock(mutex);
				cancelled = stopping or cancel_active;
			}
			// Answered outside the lock: send_end retires the transfer, which
			// needs the same mutex, and this is a plain std::mutex.
			if (cancelled)
			{
				send_end(job.request_id, recorder_result::rejected, "transfer cancelled", size);
				return;
			}
		}

		while (position < size)
		{
			const uint32_t wanted = chunk_size.load();
			std::vector<uint8_t> buffer(std::min<uint64_t>(wanted, size - position));
			ssize_t got = ::read(file.fd, buffer.data(), buffer.size());
			if (got < 0)
			{
				send_end(job.request_id, recorder_result::internal_error, errno_detail("cannot read the recording", errno), size);
				return;
			}
			if (got == 0)
			{
				send_end(job.request_id, recorder_result::internal_error, "the recording shrank while it was being read", size);
				return;
			}

			buffer.resize(size_t(got));
			digest.update(buffer.data(), buffer.size());

			send(from_headset::recorder_transfer_chunk{
			        .request_id = job.request_id,
			        .offset = position,
			        .data = std::move(buffer),
			});
			position += uint64_t(got);

			serve_pending_lists();
			if (not pace(chunk_interval_ms.load()))
			{
				send_end(job.request_id, recorder_result::rejected, "transfer cancelled", size);
				return;
			}
		}

		retire_active(job.request_id);
		send(from_headset::recorder_transfer_end{
		        .request_id = job.request_id,
		        .result = recorder_result::ok,
		        .detail = "sent " + job.name,
		        .size = size,
		        .sha256 = digest.final(),
		        .digest_valid = true,
		});
		spdlog::info("recorder transfer {} complete: {} bytes", job.request_id, size);
	}
	catch (const std::exception & e)
	{
		// A send that throws means the connection is gone; answering is
		// pointless but harmless, and the server fails the request on
		// disconnect anyway.
		spdlog::warn("recorder transfer {} failed: {}", job.request_id, e.what());
		try
		{
			send_end(job.request_id, recorder_result::internal_error, e.what(), size);
		}
		catch (...)
		{
		}
	}
}
