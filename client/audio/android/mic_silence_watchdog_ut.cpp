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

// Compile-time tests for the microphone silence watchdog policy, in the style
// of wivrn_serialization_ut.cpp: everything is a static_assert, so simply
// compiling this file runs the tests. It has no Android or AAudio dependency:
//
//   c++ -std=c++20 -fsyntax-only client/audio/android/mic_silence_watchdog_ut.cpp

#include "mic_silence_watchdog.h"

using wivrn::android::mic_silence_watchdog;
using action = mic_silence_watchdog::action;

namespace
{

// Feeds `duration` ms of data callbacks, one poll per second, and returns the
// first action that is not `none` together with the time it happened.
struct outcome
{
	action act = action::none;
	mic_silence_watchdog::time_ms at = 0;
	int actions = 0;
	bool alternate = false;
};

constexpr outcome run(mic_silence_watchdog & w,
                      mic_silence_watchdog::time_ms from,
                      mic_silence_watchdog::time_ms duration,
                      bool has_signal,
                      std::uint64_t & callbacks,
                      bool data_flowing = true)
{
	for (auto t = from + 1000; t <= from + duration; t += 1000)
	{
		if (data_flowing)
			callbacks += 200; // ~200 callbacks/s at 48 kHz
		auto a = w.poll(t, callbacks, has_signal);
		if (a != action::none)
			return {a, t, w.action_count(), w.alternate_preset()};
	}
	return {action::none, from + duration, w.action_count(), w.alternate_preset()};
}

// The whole ladder, as it runs on a stream that never captures anything:
// 10 actions, 4s apart after the initial 5s detection.
struct rung
{
	action act;
	mic_silence_watchdog::time_ms at;
	int tier;
	bool alternate;
};

constexpr rung expected_ladder[] = {
        // tier 1: capture stream only. The second attempt is spent on the
        // other preset: inaudible, and it tells a wedged stream apart from a
        // healthy one whose noise gate is simply closed.
        {action::reopen_stream, 5'000, 1, false},
        {action::reopen_stream, 9'000, 1, true},
        // tier 2: capture + playback, configured preset both times, so that
        // the rung is a clean test of the scope alone
        {action::rebuild_pipeline, 13'000, 2, false},
        {action::rebuild_pipeline, 17'000, 2, false},
        // tier 3: capture + playback, preset alternating away from and back to
        // the configured one
        {action::flip_preset, 21'000, 3, true},
        {action::flip_preset, 25'000, 3, false},
        {action::flip_preset, 29'000, 3, true},
        {action::flip_preset, 33'000, 3, false},
        {action::flip_preset, 37'000, 3, true},
        {action::flip_preset, 41'000, 3, false},
};

constexpr int ladder_size = sizeof(expected_ladder) / sizeof(expected_ladder[0]);

// A stream that never captures anything gets the first (cheapest) action after
// the detection timeout.
constexpr bool test_dead_stream_is_reopened()
{
	std::uint64_t cb = 0;
	mic_silence_watchdog w;
	w.mic_started(0, cb);

	if (w.tier() != 1)
		return false;

	auto r = run(w, 0, 10'000, false, cb);
	return r.act == action::reopen_stream and r.at == 5'000 and r.actions == 1;
}

// A stream that captures audio is left alone, forever, even if the user then
// stops talking for minutes (the processed input preset emits exact zeros
// while gating silence).
constexpr bool test_live_stream_is_never_reopened()
{
	std::uint64_t cb = 0;
	mic_silence_watchdog w;
	w.mic_started(0, cb);

	// One second of real audio.
	auto r = run(w, 0, 1'000, true, cb);
	if (r.act != action::recovered)
		return false;
	if (not w.alive())
		return false;

	// Then five minutes of digital silence: nothing happens.
	auto r2 = run(w, 1'000, 300'000, false, cb);
	return r2.act == action::none and w.action_count() == 0;
}

// The escalation ladder: two capture-stream re-opens, two full pipeline
// rebuilds, then six rebuilds that alternate the input preset. The whole
// ladder is walked in 41s, and tier 2 and tier 3 are both reached inside 30s
// so that a wedge heals while the user is still talking.
constexpr bool test_escalation_ladder()
{
	std::uint64_t cb = 0;
	mic_silence_watchdog w;
	w.mic_started(0, cb);

	mic_silence_watchdog::time_ms t = 0;
	for (int i = 0; i < ladder_size; ++i)
	{
		// tier() names the rung the *next* action belongs to.
		if (w.tier() != expected_ladder[i].tier)
			return false;

		auto r = run(w, t, 120'000, false, cb);
		if (r.act != expected_ladder[i].act)
			return false;
		if (r.at != expected_ladder[i].at)
			return false;
		if (r.actions != i + 1)
			return false;
		if (r.alternate != expected_ladder[i].alternate)
			return false;

		t = r.at;
		w.action_completed(t, cb);
	}

	// Tier 2 within 15s, tier 3 within 25s of the microphone starting.
	return expected_ladder[2].at <= 15'000 and expected_ladder[4].at <= 25'000;
}

// Preset sequencing: tier 1 flips on its odd attempt, tier 2 never flips, and
// tier 3 alternates on every attempt.
constexpr bool test_preset_alternation_sequencing()
{
	std::uint64_t cb = 0;
	mic_silence_watchdog w;
	w.mic_started(0, cb);
	if (w.alternate_preset())
		return false;

	mic_silence_watchdog::time_ms t = 0;
	int tier3 = 0;
	int on_alternate = 0;
	for (int i = 0; i < ladder_size; ++i)
	{
		auto r = run(w, t, 120'000, false, cb);
		if (r.alternate != expected_ladder[i].alternate)
			return false;
		if (r.alternate)
			++on_alternate;

		if (r.act == action::flip_preset)
		{
			++tier3;
			// Tier 3 strictly alternates: odd attempts on the other preset.
			if (r.alternate != (tier3 % 2 == 1))
				return false;
		}
		if (r.act == action::rebuild_pipeline and r.alternate)
			return false; // tier 2 isolates the scope, never the preset

		t = r.at;
		w.action_completed(t, cb);
	}

	// Both presets get tried, and the very first one that is not the user's
	// configured preset happens on the inaudible tier 1 rung.
	return tier3 == 6 and on_alternate == 4 and expected_ladder[1].alternate and
	       expected_ladder[1].tier == 1;
}

// The ladder counts attempts per tier, for the state file.
constexpr bool test_tier_attempt_counters()
{
	std::uint64_t cb = 0;
	mic_silence_watchdog w;
	w.mic_started(0, cb);

	mic_silence_watchdog::time_ms t = 0;
	for (int i = 0; i < ladder_size; ++i)
	{
		auto r = run(w, t, 120'000, false, cb);
		t = r.at;
		w.action_completed(t, cb);

		int done1 = i + 1 < 2 ? i + 1 : 2;
		int done2 = i + 1 < 2 ? 0 : (i + 1 - 2 < 2 ? i + 1 - 2 : 2);
		int done3 = i + 1 < 4 ? 0 : i + 1 - 4;
		if (w.tier_attempts(1) != done1 or w.tier_attempts(2) != done2 or w.tier_attempts(3) != done3)
			return false;
	}
	return w.tier_attempts(1) == 2 and w.tier_attempts(2) == 2 and w.tier_attempts(3) == 6;
}

// Once the ladder is exhausted the watchdog does NOT disable itself: it waits
// out the slow retry interval and walks the whole ladder again, forever.
constexpr bool test_slow_retry_never_gives_up()
{
	std::uint64_t cb = 0;
	mic_silence_watchdog w;
	w.mic_started(0, cb);

	mic_silence_watchdog::time_ms t = 0;
	for (int i = 0; i < ladder_size; ++i)
	{
		auto r = run(w, t, 120'000, false, cb);
		if (r.act == action::none)
			return false;
		t = r.at;
		w.action_completed(t, cb);
	}
	if (w.slow_retry_count() != 0)
		return false;

	// The next timeout after the last rung drops into the slow retry rather
	// than issuing an 11th action, and the ladder restarts at tier 1 five
	// minutes later.
	auto r = run(w, t, 400'000, false, cb);
	if (r.act != action::reopen_stream)
		return false;
	// last action at 41s, ladder exhausted at 45s, slow retry expires at 345s.
	if (r.at != 345'000)
		return false;
	if (w.slow_retry_count() != 1)
		return false;
	if (w.tier() != 1 or w.tier_attempts(1) != 1)
		return false;

	// ... and the second walk is a full ladder again, ending in another slow
	// retry rather than in a permanent give-up.
	t = r.at;
	w.action_completed(t, cb);
	for (int i = 1; i < ladder_size; ++i)
	{
		auto r2 = run(w, t, 120'000, false, cb);
		if (r2.act != expected_ladder[i].act)
			return false;
		t = r2.at;
		w.action_completed(t, cb);
	}
	auto r3 = run(w, t, 400'000, false, cb);
	return r3.act == action::reopen_stream and w.slow_retry_count() == 2;
}

// A stream that starts working at any rung of the ladder ends the escalation
// on the spot, and is never touched again.
constexpr bool test_recovery_at_any_tier_stops_escalation()
{
	for (int stop_after = 1; stop_after <= ladder_size; ++stop_after)
	{
		std::uint64_t cb = 0;
		mic_silence_watchdog w;
		w.mic_started(0, cb);

		mic_silence_watchdog::time_ms t = 0;
		for (int i = 0; i < stop_after; ++i)
		{
			auto r = run(w, t, 120'000, false, cb);
			if (r.act == action::none)
				return false;
			t = r.at;
			w.action_completed(t, cb);
		}

		if (run(w, t, 2'000, true, cb).act != action::recovered)
			return false;
		if (not w.alive())
			return false;
		if (w.action_count() != stop_after)
			return false;
		// Ten more minutes of zeros: the alive latch holds.
		if (run(w, t + 2'000, 600'000, false, cb).act != action::none)
			return false;
		if (w.action_count() != stop_after)
			return false;
	}
	return true;
}

// Toggling the microphone off and on resets the ladder and the preset back to
// the user's configured one.
constexpr bool test_restart_resets_ladder()
{
	std::uint64_t cb = 0;
	mic_silence_watchdog w;
	w.mic_started(0, cb);

	// Escalate into tier 3 so that the preset is on the alternate one.
	mic_silence_watchdog::time_ms t = 0;
	for (int i = 0; i < 5; ++i)
	{
		auto r = run(w, t, 120'000, false, cb);
		t = r.at;
		w.action_completed(t, cb);
	}
	if (not w.alternate_preset() or w.tier() != 3)
		return false;

	w.mic_stopped();
	w.mic_started(100'000, cb);
	if (w.alternate_preset() or w.tier() != 1 or w.tier_attempts(3) != 0)
		return false;

	auto r = run(w, 100'000, 10'000, false, cb);
	return r.act == action::reopen_stream and r.at == 105'000;
}

// A stream that delivers no callback at all is not this bug: don't touch it,
// AAudio's error callback owns that case.
constexpr bool test_no_data_is_not_reopened()
{
	std::uint64_t cb = 0;
	mic_silence_watchdog w;
	w.mic_started(0, cb);

	auto r = run(w, 0, 120'000, false, cb, /* data_flowing = */ false);
	return r.act == action::none and w.action_count() == 0;
}

// Nothing happens while the microphone is stopped. An action that could not be
// carried out backs off to the slow cadence instead of disabling the watchdog
// the way v1 did.
constexpr bool test_inactive_states_and_failed_action()
{
	std::uint64_t cb = 0;
	mic_silence_watchdog w;
	if (run(w, 0, 120'000, false, cb).act != action::none)
		return false;

	w.mic_started(0, cb);
	w.mic_stopped();
	if (run(w, 0, 120'000, false, cb).act != action::none)
		return false;

	w.mic_started(200'000, cb);
	auto r = run(w, 200'000, 10'000, false, cb);
	if (r.act != action::reopen_stream)
		return false;

	w.action_failed(r.at);
	if (not w.slow_retrying())
		return false;
	// Not disabled: it comes back five minutes later.
	auto r2 = run(w, r.at, 400'000, false, cb);
	return r2.act == action::reopen_stream and r2.at == r.at + 300'000;
}

// A custom, shorter ladder still sequences correctly (the tiers are config).
constexpr bool test_configurable_ladder()
{
	std::uint64_t cb = 0;
	mic_silence_watchdog w{{.first_timeout = 2'000,
	                        .retry_timeout = 1'000,
	                        .slow_retry_interval = 10'000,
	                        .tier1_attempts = 1,
	                        .tier2_attempts = 1,
	                        .tier3_attempts = 2}};
	w.mic_started(0, cb);

	const action expected[] = {action::reopen_stream, action::rebuild_pipeline, action::flip_preset, action::flip_preset};
	mic_silence_watchdog::time_ms t = 0;
	for (int i = 0; i < 4; ++i)
	{
		auto r = run(w, t, 60'000, false, cb);
		if (r.act != expected[i])
			return false;
		t = r.at;
		w.action_completed(t, cb);
	}
	// 2s detection + 3 x 1s.
	if (t != 5'000)
		return false;

	auto r = run(w, t, 60'000, false, cb);
	return r.act == action::reopen_stream and w.slow_retry_count() == 1 and
	       r.at == 6'000 + 10'000;
}

static_assert(test_dead_stream_is_reopened());
static_assert(test_live_stream_is_never_reopened());
static_assert(test_escalation_ladder());
static_assert(test_preset_alternation_sequencing());
static_assert(test_tier_attempt_counters());
static_assert(test_slow_retry_never_gives_up());
static_assert(test_recovery_at_any_tier_stops_escalation());
static_assert(test_restart_resets_ladder());
static_assert(test_no_data_is_not_reopened());
static_assert(test_inactive_states_and_failed_action());
static_assert(test_configurable_ladder());

} // namespace
