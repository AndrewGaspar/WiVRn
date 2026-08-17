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

#include "hypxr_ffmpeg_pipe.h"

#include "util/u_logging.h"

#include <cerrno>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <fcntl.h>
#include <string_view>
#include <sys/stat.h>
#include <system_error>
#include <sys/wait.h>
#include <unistd.h>

namespace
{
constexpr const char * ffmpeg_binary = "ffmpeg";

// A pipe big enough that a writer thread hands over a frame in a handful of
// syscalls instead of hundreds. Best effort: the kernel caps it at
// /proc/sys/fs/pipe-max-size for unprivileged processes.
constexpr int pipe_capacity = 1 << 20;

bool executable_at(const std::string & path)
{
	return access(path.c_str(), X_OK) == 0;
}

// Closes everything the child has no business inheriting. Async-signal-safe:
// this runs between fork() and execvp() in a process with many threads.
void close_inherited_fds()
{
	for (int fd = 3; fd < 1024; ++fd)
		close(fd);
}
} // namespace

namespace wivrn
{

bool ffmpeg_available()
{
	const char * path = std::getenv("PATH");
	if (not path)
		path = "/usr/bin:/bin";

	std::string_view rest(path);
	while (not rest.empty())
	{
		const auto sep = rest.find(':');
		auto dir = rest.substr(0, sep);
		rest = sep == std::string_view::npos ? std::string_view{} : rest.substr(sep + 1);
		if (dir.empty())
			dir = ".";
		if (executable_at(std::string(dir) + "/" + ffmpeg_binary))
			return true;
	}
	return false;
}

void block_sigpipe_on_this_thread()
{
	sigset_t set;
	sigemptyset(&set);
	sigaddset(&set, SIGPIPE);
	pthread_sigmask(SIG_BLOCK, &set, nullptr);
}

ffmpeg_pipe::ffmpeg_pipe(std::vector<std::string> args, const std::string & log_path, std::string description) :
        description(std::move(description))
{
	int fds[2];
	if (pipe(fds) != 0)
		throw std::system_error(errno, std::system_category(), "pipe");

	const int log_fd = open(log_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);

	std::vector<char *> argv;
	argv.reserve(args.size() + 2);
	argv.push_back(const_cast<char *>(ffmpeg_binary));
	for (auto & arg: args)
		argv.push_back(arg.data());
	argv.push_back(nullptr);

	const pid_t pid = fork();
	if (pid < 0)
	{
		const int err = errno;
		close(fds[0]);
		close(fds[1]);
		if (log_fd >= 0)
			close(log_fd);
		throw std::system_error(err, std::system_category(), "fork");
	}

	if (pid == 0)
	{
		// Child: only async-signal-safe calls from here to execvp.
		if (dup2(fds[0], STDIN_FILENO) < 0)
			_exit(127);
		const int null_fd = open("/dev/null", O_WRONLY);
		if (null_fd >= 0)
			dup2(null_fd, STDOUT_FILENO);
		if (log_fd >= 0)
			dup2(log_fd, STDERR_FILENO);
		close_inherited_fds();

		// Restore the default disposition of everything the server has
		// blocked or ignored: ffmpeg needs SIGPIPE and SIGINT to work.
		sigset_t empty;
		sigemptyset(&empty);
		sigprocmask(SIG_SETMASK, &empty, nullptr);
		signal(SIGPIPE, SIG_DFL);

		execvp(ffmpeg_binary, argv.data());
		_exit(127);
	}

	close(fds[0]);
	if (log_fd >= 0)
		close(log_fd);
	stdin_fd = fds[1];
	child_pid = pid;
	fcntl(stdin_fd, F_SETPIPE_SZ, pipe_capacity);
}

ffmpeg_pipe::~ffmpeg_pipe()
{
	finish();
}

bool ffmpeg_pipe::write(std::span<const uint8_t> data)
{
	if (stdin_fd < 0 or broken)
		return false;

	size_t offset = 0;
	while (offset < data.size())
	{
		const ssize_t n = ::write(stdin_fd, data.data() + offset, data.size() - offset);
		if (n > 0)
		{
			offset += size_t(n);
			continue;
		}
		if (n < 0 and errno == EINTR)
			continue;

		// SIGPIPE is blocked on this thread, so a dead child shows up
		// here as EPIPE. Drain the pending signal so it cannot be
		// delivered later, when it would be inexplicable.
		if (n < 0 and errno == EPIPE)
		{
			sigset_t set;
			sigemptyset(&set);
			sigaddset(&set, SIGPIPE);
			const timespec zero{};
			sigtimedwait(&set, nullptr, &zero);
		}
		U_LOG_W("[take] %s: ffmpeg stopped reading (%s), the rest of this stream is lost",
		        description.c_str(),
		        strerror(errno));
		broken = true;
		return false;
	}

	bytes_written_count += data.size();
	return true;
}

int ffmpeg_pipe::finish(int timeout_ms)
{
	if (stdin_fd >= 0)
	{
		close(stdin_fd);
		stdin_fd = -1;
	}
	if (child_pid <= 0)
		return -1;

	// End of input is how ffmpeg is told to finalize; give it time to write
	// the index and trailer before insisting.
	int status = 0;
	for (int waited = 0; waited < timeout_ms; waited += 20)
	{
		const pid_t done = waitpid(child_pid, &status, WNOHANG);
		if (done == child_pid)
		{
			child_pid = -1;
			return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
		}
		if (done < 0)
		{
			child_pid = -1;
			return -1;
		}
		const timespec sleep{.tv_sec = 0, .tv_nsec = 20'000'000};
		nanosleep(&sleep, nullptr);
	}

	U_LOG_W("[take] %s: ffmpeg did not finish in %d ms, killing it; the file may be truncated",
	        description.c_str(),
	        timeout_ms);
	kill(child_pid, SIGKILL);
	waitpid(child_pid, &status, 0);
	child_pid = -1;
	return -1;
}

} // namespace wivrn
