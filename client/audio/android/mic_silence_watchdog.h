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
 * callback cadence, until something forces it to be rebuilt.
 *
 * A first version of this watchdog only closed and re-opened the capture
 * stream with an identical builder, and that was *not* enough: a live session
 * stayed wedged for an hour with the server seeing 100% digital zeros, having
 * burned all its re-open attempts in the first minutes. Meanwhile the remedy
 * that works every time is toggling the "Unprocessed Microphone Audio"
 * setting, which is a strictly bigger hammer than a re-open:
 *
 *   - the setting is only reachable from the lobby, so applying it means
 *     leaving the stream, which destroys the whole wivrn::android::audio
 *     object (capture *and* playback streams), and reconnecting, which builds
 *     a fresh one in the constructor's order (microphone first, then speaker);
 *   - build_microphone() reads the setting when it opens the stream, so the
 *     rebuilt stream comes up with the *other* AAudio input preset
 *     (UNPROCESSED <-> VOICE_COMMUNICATION). It cures the wedge in either
 *     direction, which points at the preset's processing chain (the
 *     VOICE_COMMUNICATION preset pulls in Meta's voice pre-processing, which
 *     references the output stream) rather than at the capture stream alone.
 *
 * So this watchdog escalates through the three scopes, cheapest first:
 *
 *   tier 1  reopen_stream     close and rebuild the capture stream only
 *                             (what v1 did, kept because it is inaudible),
 *                             spending its second attempt on the other preset
 *   tier 2  rebuild_pipeline  close and rebuild *both* the capture and the
 *                             playback stream, in the constructor's order:
 *                             the scope the settings toggle really has
 *   tier 3  flip_preset       tier 2, plus alternate the AAudio input preset
 *                             away from and back to the configured one: the
 *                             complete equivalent of the settings toggle
 *
 * Tier 1 flips the preset on its odd attempts even though tier 3 is the rung
 * that owns that axis, for a reason that has nothing to do with curing the
 * wedge and everything to do with not causing harm: a *healthy* stream on the
 * VOICE_COMMUNICATION preset also delivers exact zeros while its noise gate is
 * closed, so a user who simply has not spoken yet is, in-band, indistinguishable
 * from a wedged one. UNPROCESSED has no gate and always delivers a non-zero
 * noise floor, so one inaudible tier 1 re-open on that preset answers the
 * question before tier 2 starts tearing the playback stream down and glitching
 * the audio of a session that was never broken.
 *
 * and, once the ladder is exhausted, never gives up: it drops to a very slow
 * retry (5 min) and then walks the ladder again, forever. A microphone that is
 * legitimately muted at OS level therefore costs one rebuild burst every five
 * minutes rather than a permanently disabled watchdog.
 *
 * The detector deliberately only acts on a stream that has *never* delivered a
 * non-zero sample since it was opened: that is exactly the observed failure
 * mode (dead from the very first packet), and it means a stream that has
 * proven itself is never touched again, at any tier. This matters because the
 * VOICE_COMMUNICATION preset noise-gates silence down to exact zeros, so
 * "zeros" alone is not evidence of a broken stream.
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
		// Silence needed before the first recovery action.
		time_ms first_timeout = 5'000;
		// Silence allowed after a recovery action before escalating to the
		// next rung. Short on purpose: the whole ladder has to run while the
		// user is still trying to talk.
		time_ms retry_timeout = 4'000;
		// Once the ladder is exhausted, wait this long before walking it
		// again. Never disable.
		time_ms slow_retry_interval = 300'000;

		// Length of each rung of the ladder.
		int tier1_attempts = 2;
		int tier2_attempts = 2;
		int tier3_attempts = 6;
	};

	enum class action
	{
		// Nothing to do.
		none,
		// The stream captured audio: it is healthy, watching stops for good.
		recovered,
		// Tier 1: close and re-open the capture stream, same preset, then call
		// action_completed().
		reopen_stream,
		// Tier 2: close and rebuild both the capture and the playback stream,
		// then call action_completed().
		rebuild_pipeline,
		// Tier 3: same as rebuild_pipeline, but build the capture stream with
		// the preset selected by alternate_preset().
		flip_preset,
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
		attempts = 0;
		flips = 0;
		alternate = false;
	}

	// The microphone has been disabled.
	constexpr void mic_stopped()
	{
		state = state_t::stopped;
	}

	// The recovery action returned by poll() has been carried out.
	constexpr void action_completed(time_ms now, std::uint64_t data_callbacks)
	{
		state = state_t::watching;
		silence_since = now;
		callbacks = data_callbacks;
		timeout = cfg.retry_timeout;
	}

	// The recovery action could not be carried out (no stream builder, capture
	// permission gone, ...). Unlike v1 this never disables the watchdog, it
	// only backs off to the slow cadence.
	constexpr void action_failed(time_ms now)
	{
		enter_slow_retry(now);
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
		if (state != state_t::watching and state != state_t::slow_retry)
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

		// The slow retry expired: walk the ladder again from the cheapest rung.
		if (state == state_t::slow_retry)
			state = state_t::watching;

		if (attempts >= ladder_length())
		{
			enter_slow_retry(now);
			return action::none;
		}

		action a = action_for(attempts);

		// Which input preset the rebuilt capture stream must use.
		if (a == action::reopen_stream)
			// Tier 1 is inaudible, so it spends its second (and every other)
			// attempt on the preset the user did not configure. That is the
			// cheapest shot at the actual cure, and it is also what tells a
			// wedged stream apart from a merely quiet one: UNPROCESSED has no
			// noise gate, so a healthy microphone always delivers a non-zero
			// noise floor under it. Getting that answer before tier 2 starts
			// tearing the playback stream down keeps a silent-but-healthy
			// session from ever hearing a glitch.
			alternate = (attempts % 2 == 1);
		else if (a == action::rebuild_pipeline)
			// Tier 2 varies the scope only, so that it is a clean test of "the
			// settings toggle works because it rebuilds the whole object".
			alternate = false;
		else
		{
			// Tier 3 varies both, which is the complete equivalent of the
			// settings toggle, and keeps alternating across attempts.
			++flips;
			alternate = (flips % 2 == 1);
		}

		++attempts;
		++total_actions;

		timeout = cfg.retry_timeout;
		state = state_t::acting;
		return a;
	}

	// Which rung the *next* action belongs to, 1-based; 0 once the ladder is
	// exhausted. For logging and the state file.
	constexpr int tier() const
	{
		if (attempts >= ladder_length())
			return 0;
		if (attempts < cfg.tier1_attempts)
			return 1;
		if (attempts < cfg.tier1_attempts + cfg.tier2_attempts)
			return 2;
		return 3;
	}

	// Attempts already spent on rung `t` of the current ladder walk.
	constexpr int tier_attempts(int t) const
	{
		int t1 = std::min(attempts, cfg.tier1_attempts);
		int t2 = std::min(attempts - t1, cfg.tier2_attempts);
		int t3 = attempts - t1 - t2;
		if (t == 1)
			return t1;
		if (t == 2)
			return t2;
		return t3;
	}

	/*
	 * Whether the capture stream rebuilt by the action poll() just returned
	 * must use the preset the user did *not* configure.
	 *
	 * Tier 1 alternates on its odd attempts (cheap and inaudible), tier 2 never
	 * does (it isolates the scope), tier 3 alternates on every attempt.
	 * mic_started() resets it so that a later session starts from the user's
	 * setting again.
	 */
	constexpr bool alternate_preset() const
	{
		return alternate;
	}

	// Recovery actions issued since the microphone was started, all tiers.
	constexpr int action_count() const
	{
		return total_actions;
	}

	// How many times the whole ladder has been exhausted.
	constexpr int slow_retry_count() const
	{
		return cycles;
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

	// True while waiting out the slow retry interval between ladder walks.
	constexpr bool slow_retrying() const
	{
		return state == state_t::slow_retry;
	}

	// Short stable name of the current state, for the state file.
	constexpr const char * state_name() const
	{
		switch (state)
		{
			case state_t::stopped:
				return "stopped";
			case state_t::watching:
				return "watching";
			case state_t::acting:
				return "acting";
			case state_t::alive:
				return "alive";
			case state_t::slow_retry:
				return "slow_retry";
		}
		return "?";
	}

	static constexpr const char * action_name(action a)
	{
		switch (a)
		{
			case action::none:
				return "none";
			case action::recovered:
				return "recovered";
			case action::reopen_stream:
				return "tier1_reopen_stream";
			case action::rebuild_pipeline:
				return "tier2_rebuild_pipeline";
			case action::flip_preset:
				return "tier3_flip_preset";
		}
		return "?";
	}

private:
	enum class state_t
	{
		stopped,
		watching,
		acting,
		alive,
		slow_retry,
	};

	constexpr int ladder_length() const
	{
		return cfg.tier1_attempts + cfg.tier2_attempts + cfg.tier3_attempts;
	}

	constexpr action action_for(int attempt) const
	{
		if (attempt < cfg.tier1_attempts)
			return action::reopen_stream;
		if (attempt < cfg.tier1_attempts + cfg.tier2_attempts)
			return action::rebuild_pipeline;
		return action::flip_preset;
	}

	constexpr void enter_slow_retry(time_ms now)
	{
		++cycles;
		attempts = 0;
		state = state_t::slow_retry;
		timeout = cfg.slow_retry_interval;
		silence_since = now;
	}

	config cfg = {};
	state_t state = state_t::stopped;
	time_ms silence_since = 0;
	time_ms timeout = config{}.first_timeout;
	std::uint64_t callbacks = 0;
	// Attempts spent on the current ladder walk.
	int attempts = 0;
	// Tier 3 preset flips issued on the current ladder walk.
	int flips = 0;
	// Preset the action poll() last returned must be carried out with.
	bool alternate = false;
	// Actions issued since mic_started(), all tiers, all walks.
	int total_actions = 0;
	// Completed ladder walks.
	int cycles = 0;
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
