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

#include "hypxr_transfer_pacer.h"

#include <algorithm>

namespace wivrn
{
using namespace transfer_pacing;

namespace
{
// Chunk sizes are nicer to read, and easier to recognise in a log next to the
// values the fixed trickle used, when they are whole KiB. Rounding down also
// keeps the derived pace at or under the budget it came from.
constexpr uint32_t chunk_granularity = 1024;

uint32_t interval_for(uint64_t budget_bytes_per_s, uint32_t chunk_size)
{
	// Round the interval up: a longer wait can only undershoot the budget.
	const uint64_t interval = (uint64_t(chunk_size) * 1000 + budget_bytes_per_s - 1) / budget_bytes_per_s;
	return uint32_t(std::clamp<uint64_t>(interval, 1, max_chunk_interval_ms));
}
} // namespace

uint64_t transfer_pace::rate_bytes_per_s() const
{
	if (chunk_interval_ms == 0)
		return 0;
	return uint64_t(chunk_size) * 1000 / chunk_interval_ms;
}

transfer_pace pace_for_budget(uint64_t budget_bytes_per_s)
{
	budget_bytes_per_s = std::max<uint64_t>(budget_bytes_per_s, 1);

	uint32_t interval = nominal_chunk_interval_ms;
	uint64_t chunk = budget_bytes_per_s * interval / 1000;

	// A budget the preferred interval cannot express moves the interval instead
	// of silently changing the rate: a big budget needs a shorter gap, a small
	// one a longer gap.
	if (chunk > max_chunk_size)
	{
		chunk = max_chunk_size;
		interval = interval_for(budget_bytes_per_s, max_chunk_size);
	}
	else if (chunk < min_chunk_size)
	{
		chunk = min_chunk_size;
		interval = interval_for(budget_bytes_per_s, min_chunk_size);
	}

	const uint64_t rounded = chunk - chunk % chunk_granularity;
	if (rounded >= min_chunk_size)
		chunk = rounded;

	return transfer_pace{
	        .chunk_size = uint32_t(std::clamp<uint64_t>(chunk, min_chunk_size, max_chunk_size)),
	        .chunk_interval_ms = interval,
	};
}

void hypxr_transfer_pacer::restart()
{
	budget = floor_bytes_per_s;
	// What the link looked like before the video started says nothing about
	// what it looks like now, so the ramp starts its filter over. The base
	// delay survives: the path is the same path.
	recent = all_unset<current_filter_samples>();
	recent_slot = 0;
}

uint32_t hypxr_transfer_pacer::base_delay_us() const
{
	uint32_t base = unset;
	for (uint32_t value: base_minima)
		base = std::min(base, value);
	return base == unset ? 0 : base;
}

void hypxr_transfer_pacer::observe_base(uint32_t srtt_us, std::chrono::steady_clock::time_point now)
{
	constexpr auto slot_duration = base_delay_window / base_delay_slots;

	if (not base_started)
	{
		base_started = true;
		slot_start = now;
	}

	if (now < slot_start)
	{
		// Time cannot go backwards on a steady clock, but a caller that reuses
		// a pacer for a new transfer can hand it an older "now" than the last
		// one. Start the window over rather than spin.
		base_minima = all_unset<base_delay_slots>();
		base_slot = 0;
		slot_start = now;
	}

	const auto elapsed = now - slot_start;
	if (elapsed >= slot_duration)
	{
		const auto slots_passed = elapsed / slot_duration;
		if (size_t(slots_passed) >= base_delay_slots)
		{
			// Nothing in the window is inside it any more
			base_minima = all_unset<base_delay_slots>();
			base_slot = 0;
			slot_start = now;
		}
		else
		{
			for (int64_t i = 0; i < int64_t(slots_passed); ++i)
			{
				base_slot = (base_slot + 1) % base_delay_slots;
				base_minima[base_slot] = unset;
			}
			slot_start += slots_passed * slot_duration;
		}
	}

	base_minima[base_slot] = std::min(base_minima[base_slot], srtt_us);
}

hypxr_transfer_pacer::decision hypxr_transfer_pacer::update(sample s, std::chrono::steady_clock::time_point now)
{
	observe_base(s.srtt_us, now);

	recent[recent_slot] = s.srtt_us;
	recent_slot = (recent_slot + 1) % current_filter_samples;

	uint32_t filtered = unset;
	for (uint32_t value: recent)
		filtered = std::min(filtered, value);

	const uint32_t base = base_delay_us();
	const uint32_t queuing = s.srtt_us > base ? s.srtt_us - base : 0;
	const uint32_t queuing_filtered = filtered > base ? filtered - base : 0;
	const uint32_t deadband = std::min(s.rttvar_us, jitter_deadband_max_us);

	if (queuing > target_queuing_delay_us + deadband)
	{
		// Multiplicative decrease, proportional to the overshoot: the deeper
		// the queue the harder the cut, bounded so one bad sample cannot empty
		// the budget on its own.
		const double overshoot = double(queuing - target_queuing_delay_us) / target_queuing_delay_us;
		const double factor = std::max(min_decrease_factor, 1.0 - decrease_gain * overshoot);
		budget = uint64_t(double(budget) * factor);
	}
	else if (queuing_filtered < target_queuing_delay_us)
	{
		// Additive increase, scaled by the headroom left: full step on an empty
		// queue, nothing at all at the target.
		const double headroom = double(target_queuing_delay_us - queuing_filtered) / target_queuing_delay_us;
		budget += uint64_t(double(ramp_step_bytes_per_s) * headroom);
	}
	// Otherwise: over the target but inside the link's own jitter. Hold.

	budget = std::clamp(budget, floor_bytes_per_s, streaming_ceiling_bytes_per_s);

	return decision{
	        .budget_bytes_per_s = budget,
	        .base_delay_us = base,
	        .queuing_delay_us = queuing,
	        .pace = pace_for_budget(budget),
	};
}

} // namespace wivrn
