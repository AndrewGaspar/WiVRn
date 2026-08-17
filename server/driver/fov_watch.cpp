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

#include "fov_watch.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <numbers>

namespace wivrn
{

static constexpr float rad_to_deg = 180.f / std::numbers::pi_v<float>;

float max_half_angle_delta_deg(const fov4 & a, const fov4 & b)
{
	const float diffs[] = {
	        std::abs(a.left - b.left),
	        std::abs(a.right - b.right),
	        std::abs(a.up - b.up),
	        std::abs(a.down - b.down),
	};

	float worst = 0;
	for (float d: diffs)
	{
		// A NaN half-angle is itself a fault worth a line. std::max would hide
		// it, since every comparison against NaN is false, so catch it here and
		// map it to something that always trips the threshold.
		if (std::isnan(d))
			return std::numeric_limits<float>::infinity();
		worst = std::max(worst, d);
	}
	return worst * rad_to_deg;
}

fov4 to_degrees(const fov4 & radians)
{
	return {
	        radians.left * rad_to_deg,
	        radians.right * rad_to_deg,
	        radians.up * rad_to_deg,
	        radians.down * rad_to_deg,
	};
}

fov4 fov_floor::widen(const fov4 & seen)
{
	// A NaN half-angle would win every comparison it takes part in under the
	// wrong operator and lose every one under the right one; either way it has
	// no business becoming the floor. Keep what we had for that half-angle.
	const auto outward_min = [](float have, float candidate) {
		return std::isnan(candidate) ? have : std::min(have, candidate);
	};
	const auto outward_max = [](float have, float candidate) {
		return std::isnan(candidate) ? have : std::max(have, candidate);
	};

	if (not have_floor)
	{
		accumulated = seen;
		have_floor = true;
		return accumulated;
	}

	accumulated = {
	        .left = outward_min(accumulated.left, seen.left),
	        .right = outward_max(accumulated.right, seen.right),
	        .up = outward_max(accumulated.up, seen.up),
	        .down = outward_min(accumulated.down, seen.down),
	};
	return accumulated;
}

fov_divergence_watch::report fov_divergence_watch::observe(const fov4 & seen, int64_t now_ns, float * out_delta_deg)
{
	if (not have_reference)
	{
		reference = seen;
		have_reference = true;
		last_report_ns = now_ns;
		if (out_delta_deg)
			*out_delta_deg = 0;
		return report::first;
	}

	const float delta = max_half_angle_delta_deg(reference, seen);
	if (out_delta_deg)
		*out_delta_deg = delta;

	if (delta <= threshold_deg)
		return report::none;

	if (now_ns - last_report_ns < min_interval_ns)
		return report::none;

	last_report_ns = now_ns;
	return report::diverged;
}

} // namespace wivrn
