/*
 * WiVRn VR streaming
 * Copyright (C) 2022  Guillaume Meunier <guillaume.meunier@centraliens.net>
 * Copyright (C) 2022  Patrick Nicolas <patricknicolas@laposte.net>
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

#include <algorithm>
#include <cstddef>
#include <cstdint>

namespace wivrn::android
{

/*
 * Policy for the microphone silence watchdog.
 *
 * On some devices (observed on Meta Horizon OS v207 / Quest 3) opening an
 * AAudio input stream is a lottery: the stream either captures normally, or it
 * comes up permanently delivering digital zeros, at a perfectly healthy
 * callback cadence, until it is closed and re-opened. Any action that forces a
 * re-open (toggling an audio setting, cycling the microphone) fixes it, which
 * is what this watchdog automates.
 *
 * The detector deliberately only acts on a stream that has *never* delivered a
 * non-zero sample since it was opened: that is exactly the observed failure
 * mode (dead from the very first packet), and it means a stream that has
 * proven itself is never re-opened just because the user stopped talking. This
 * matters because the VOICE_COMMUNICATION preset noise-gates silence down to
 * exact zeros, so "zeros" alone is not evidence of a broken stream.
 *
 * The class is pure policy: no clock, no threads, no AAudio. Time is passed in
 * as a monotonic millisecond count so that it can be unit tested (see
 * mic_silence_watchdog_ut.cpp), and every method is constexpr.
 */
class mic_silence_watchdog
{
public:
	using time_ms = std::int64_t;

	struct config
	{
		// Silence needed before the first re-open attempt.
		time_ms first_timeout = 5'000;
		// Each failed re-open doubles the timeout, up to this value.
		time_ms max_timeout = 60'000;
		// Stop trying after this many re-opens without ever capturing audio.
		// Protects against a microphone that is legitimately muted (OS-level
		// mute, revoked permission) from re-opening the stream forever.
		int max_reopen = 10;
	};

	enum class action
	{
		// Nothing to do.
		none,
		// The stream captured audio: it is healthy, watching stops.
		recovered,
		// The stream has been silent for too long: close and re-open it, then
		// call stream_reopened().
		reopen,
		// Too many failed re-opens, the watchdog disables itself until the
		// microphone is stopped and started again.
		give_up,
	};

	constexpr mic_silence_watchdog() = default;
	constexpr explicit mic_silence_watchdog(config c) :
	        cfg(c), timeout(c.first_timeout) {}

	// The microphone has been enabled: start watching from scratch.
	constexpr void mic_started(time_ms now, std::uint64_t data_callbacks)
	{
		state = state_t::watching;
		silence_since = now;
		callbacks = data_callbacks;
		timeout = cfg.first_timeout;
		reopens = 0;
	}

	// The microphone has been disabled.
	constexpr void mic_stopped()
	{
		state = state_t::stopped;
	}

	// The stream has been closed and re-opened following an action::reopen.
	constexpr void stream_reopened(time_ms now, std::uint64_t data_callbacks)
	{
		state = state_t::watching;
		silence_since = now;
		callbacks = data_callbacks;
	}

	// The stream could not be re-opened (typically: capture permission is
	// gone). Do not retry.
	constexpr void reopen_failed()
	{
		state = state_t::gave_up;
	}

	/*
	 * Sample the state of the capture stream.
	 *
	 * data_callbacks: monotonic count of data callbacks the stream has run,
	 *                 used to tell "delivering zeros" from "delivering
	 *                 nothing at all" (the latter is not this bug and is
	 *                 handled by AAudio's error callback).
	 * has_signal:     whether any non-zero sample was seen since the stream
	 *                 was opened.
	 */
	constexpr action poll(time_ms now, std::uint64_t data_callbacks, bool has_signal)
	{
		if (state != state_t::watching)
			return action::none;

		if (has_signal)
		{
			state = state_t::alive;
			return action::recovered;
		}

		// No data callback since the last poll: the stream is not delivering
		// anything, which is a different failure. Don't accumulate silence.
		if (data_callbacks == callbacks)
		{
			silence_since = now;
			return action::none;
		}
		callbacks = data_callbacks;

		if (now - silence_since < timeout)
			return action::none;

		if (reopens >= cfg.max_reopen)
		{
			state = state_t::gave_up;
			return action::give_up;
		}

		++reopens;
		// Back off for the next round; stream_reopened() restarts the clock.
		timeout = std::min(timeout * 2, cfg.max_timeout);
		state = state_t::reopening;
		return action::reopen;
	}

	constexpr int reopen_count() const
	{
		return reopens;
	}

	constexpr time_ms current_timeout() const
	{
		return timeout;
	}

	constexpr bool watching() const
	{
		return state == state_t::watching;
	}

	// True once the stream has proven that it captures audio.
	constexpr bool alive() const
	{
		return state == state_t::alive;
	}

	constexpr bool gave_up() const
	{
		return state == state_t::gave_up;
	}

private:
	enum class state_t
	{
		stopped,
		watching,
		reopening,
		alive,
		gave_up,
	};

	config cfg = {};
	state_t state = state_t::stopped;
	time_ms silence_since = 0;
	time_ms timeout = config{}.first_timeout;
	std::uint64_t callbacks = 0;
	int reopens = 0;
};

// Returns true if the buffer contains at least one non-zero byte, i.e. at
// least one non-zero PCM sample. Cheap enough to run on the audio callback
// thread: a branchless linear scan over a buffer (~1 kB per callback) that is
// memcpy'd anyway right after.
inline bool has_audio_signal(const std::uint8_t * data, std::size_t size)
{
	// Word-at-a-time to let the compiler vectorize; correctness only needs
	// "any byte non-zero", the sample layout is irrelevant.
	std::size_t i = 0;
	std::uint64_t acc = 0;
	for (; i + sizeof(std::uint64_t) <= size; i += sizeof(std::uint64_t))
	{
		std::uint64_t word;
		__builtin_memcpy(&word, data + i, sizeof(word));
		acc |= word;
	}
	for (; i < size; ++i)
		acc |= data[i];
	return acc != 0;
}

} // namespace wivrn::android
