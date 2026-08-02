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
	int reopens = 0;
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
			return {a, t, w.reopen_count()};
	}
	return {action::none, from + duration, w.reopen_count()};
}

// A stream that never captures anything is re-opened after the first timeout.
constexpr bool test_dead_stream_is_reopened()
{
	std::uint64_t cb = 0;
	mic_silence_watchdog w;
	w.mic_started(0, cb);

	auto r = run(w, 0, 10'000, false, cb);
	return r.act == action::reopen and r.at == 5'000 and r.reopens == 1;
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
	return r2.act == action::none and w.reopen_count() == 0;
}

// Re-opens back off 5s, 10s, 20s, 40s, 60s, 60s... and stop after max_reopen.
constexpr bool test_backoff_and_give_up()
{
	std::uint64_t cb = 0;
	mic_silence_watchdog w{{.first_timeout = 5'000, .max_timeout = 60'000, .max_reopen = 4}};
	w.mic_started(0, cb);

	const mic_silence_watchdog::time_ms expected[] = {5'000, 10'000, 20'000, 40'000};
	mic_silence_watchdog::time_ms t = 0;
	for (int i = 0; i < 4; ++i)
	{
		auto r = run(w, t, 120'000, false, cb);
		if (r.act != action::reopen)
			return false;
		if (r.at - t != expected[i])
			return false;
		if (r.reopens != i + 1)
			return false;
		t = r.at;
		w.stream_reopened(t, cb);
	}

	// Fifth timeout: the watchdog gives up instead of re-opening again.
	auto r = run(w, t, 120'000, false, cb);
	return r.act == action::give_up and w.gave_up() and
	       run(w, r.at, 120'000, false, cb).act == action::none;
}

// A re-opened stream that works resets the backoff, so a later failure gets
// the full 5s/10s/... ladder again.
constexpr bool test_recovery_resets_after_restart()
{
	std::uint64_t cb = 0;
	mic_silence_watchdog w;
	w.mic_started(0, cb);

	auto r = run(w, 0, 10'000, false, cb);
	if (r.act != action::reopen)
		return false;
	w.stream_reopened(r.at, cb);
	if (run(w, r.at, 1'000, true, cb).act != action::recovered)
		return false;

	// Microphone toggled off and on: full reset.
	w.mic_stopped();
	w.mic_started(100'000, cb);
	auto r2 = run(w, 100'000, 10'000, false, cb);
	return r2.act == action::reopen and r2.at == 105'000 and r2.reopens == 1;
}

// A stream that delivers no callback at all is not this bug: don't re-open it,
// AAudio's error callback owns that case.
constexpr bool test_no_data_is_not_reopened()
{
	std::uint64_t cb = 0;
	mic_silence_watchdog w;
	w.mic_started(0, cb);

	auto r = run(w, 0, 120'000, false, cb, /* data_flowing = */ false);
	return r.act == action::none and w.reopen_count() == 0;
}

// Nothing happens while the microphone is stopped, or after a failed re-open
// (capture permission gone).
constexpr bool test_inactive_states()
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
	if (r.act != action::reopen)
		return false;
	w.reopen_failed();
	return run(w, r.at, 120'000, false, cb).act == action::none and w.gave_up();
}

static_assert(test_dead_stream_is_reopened());
static_assert(test_live_stream_is_never_reopened());
static_assert(test_backoff_and_give_up());
static_assert(test_recovery_resets_after_restart());
static_assert(test_no_data_is_not_reopened());
static_assert(test_inactive_states());

} // namespace
