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

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>

namespace wivrn
{

// What a recorder transfer can be told to do: send chunk_size bytes, then wait
// chunk_interval_ms before the next chunk. A zero interval means back to back,
// which is only ever used when nothing is being streamed.
struct transfer_pace
{
	uint32_t chunk_size = 0;
	uint32_t chunk_interval_ms = 0;

	friend bool operator==(const transfer_pace &, const transfer_pace &) = default;

	// Bytes per second this pace asks for. The chunk itself also takes time on
	// the wire, so the rate that actually happens can only be lower. Zero for a
	// back-to-back pace, which has no rate.
	uint64_t rate_bytes_per_s() const;
};

namespace transfer_pacing
{
// The headset clamps chunk_size to this range before it reads anything
// (client/hypxr_recorder_transfer.cpp). A budget is only worth choosing if it
// can be expressed as a chunk inside it.
constexpr uint32_t min_chunk_size = 1u << 12;
constexpr uint32_t max_chunk_size = 1u << 20;

// Preferred gap between chunks: the interval the fixed trickle shipped with.
// Short enough that the transfer interleaves with a 72-90 Hz video stream
// rather than blocking it for a visible stretch, long enough that the wait is
// worth taking on the headset. The interval only moves off this value for
// budgets that cannot be expressed with it.
constexpr uint32_t nominal_chunk_interval_ms = 40;
constexpr uint32_t max_chunk_interval_ms = 250;

// Never sip slower than the fixed trickle that shipped before this controller:
// 16 KiB every 40 ms. That rate was measured against a real session, so it is
// the one rate we know does no harm, and the controller may not starve below it.
constexpr uint64_t floor_bytes_per_s = 400 * 1024;

// Never take more than this while video is going out, however quiet the link
// looks. A scavenger that ramps without a ceiling would eventually find the
// limit by causing the harm it exists to avoid.
constexpr uint64_t streaming_ceiling_bytes_per_s = 4 * 1024 * 1024;

// LEDBAT's TARGET: the standing queue the transfer is allowed to build. Wi-Fi
// with a video stream on it already runs a few tens of milliseconds deep, and a
// target far below that would pin the controller at the floor forever.
constexpr uint32_t target_queuing_delay_us = 40'000;

// A link whose round trip naturally swings by tens of milliseconds must not
// read its own jitter as congestion. Overshoot smaller than the kernel's own
// RTT variance estimate (capped, so a pathological rttvar cannot disable the
// controller) is not acted on.
constexpr uint32_t jitter_deadband_max_us = 20'000;

// Additive increase per control tick at zero queuing delay, scaled down as the
// queue approaches the target. About fourteen seconds from the floor to the
// ceiling on a quiet link.
constexpr uint64_t ramp_step_bytes_per_s = 256 * 1024;

// LEDBAT GAIN, applied multiplicatively: one tick at twice the target queuing
// delay costs half the budget, and that is also the most a single tick can cost.
constexpr double decrease_gain = 0.5;
constexpr double min_decrease_factor = 0.5;

// Base delay is the minimum round trip seen recently. Recently has to expire,
// or a route change that genuinely raises the floor would look like permanent
// congestion and pin the transfer at its own floor. Kept as per-slot minima so
// the whole window does not have to be stored.
constexpr auto base_delay_window = std::chrono::seconds(60);
constexpr size_t base_delay_slots = 6;

// The ramp only looks at the minimum of the last few samples, so the budget
// grows only when the link has been quiet for the whole filter. The backoff
// looks at the newest sample instead: yield fast, take back slowly.
constexpr size_t current_filter_samples = 4;
} // namespace transfer_pacing

// The pace that best expresses a byte budget, given what the headset will
// accept. Never returns a back-to-back pace: a budget is a limit, and a limit
// needs a gap to be enforced.
transfer_pace pace_for_budget(uint64_t budget_bytes_per_s);

// LEDBAT-style delay-based scavenger for the recorder transfer.
//
// The transfer shares one radio with pose, video and audio. It has no claim on
// that airtime, so it does not measure throughput and try to get its share: it
// measures how deep the queue in front of it has become and gets out of the way
// before anything else notices. Queuing delay is the smoothed round trip of the
// control connection minus the smallest round trip seen in the last minute.
//
// Pure: every input is an argument, so the whole policy can be exercised in a
// unit test without a socket, a headset or a clock.
class hypxr_transfer_pacer
{
public:
	struct sample
	{
		uint32_t srtt_us;   // TCP_INFO tcpi_rtt
		uint32_t rttvar_us; // TCP_INFO tcpi_rttvar
	};

	struct decision
	{
		uint64_t budget_bytes_per_s;
		uint32_t base_delay_us;
		uint32_t queuing_delay_us; // newest sample against the base
		transfer_pace pace;
	};

	// Drop to the floor, forget the recent round trips, and keep what has been
	// learned about the link's base delay. Called when a session starts in the
	// middle of a transfer: the safe rate is known, the right rate is not.
	void restart();

	// One control tick. Feeding it more often than the RTT is re-estimated only
	// makes the controller noisier, not faster.
	decision update(sample s, std::chrono::steady_clock::time_point now);

	uint64_t budget_bytes_per_s() const
	{
		return budget;
	}

	// Zero before the first sample
	uint32_t base_delay_us() const;

private:
	void observe_base(uint32_t srtt_us, std::chrono::steady_clock::time_point now);

	static constexpr uint32_t unset = UINT32_MAX;

	template <size_t N>
	static constexpr std::array<uint32_t, N> all_unset()
	{
		std::array<uint32_t, N> values{};
		values.fill(unset);
		return values;
	}

	uint64_t budget = transfer_pacing::floor_bytes_per_s;

	std::array<uint32_t, transfer_pacing::base_delay_slots> base_minima = all_unset<transfer_pacing::base_delay_slots>();
	size_t base_slot = 0;
	std::chrono::steady_clock::time_point slot_start{};
	bool base_started = false;

	std::array<uint32_t, transfer_pacing::current_filter_samples> recent = all_unset<transfer_pacing::current_filter_samples>();
	size_t recent_slot = 0;
};

} // namespace wivrn
