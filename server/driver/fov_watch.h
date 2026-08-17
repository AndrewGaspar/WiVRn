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

#include <cstdint>

namespace wivrn
{

// The four half-angles of a field of view, in radians, in the order they appear
// in both XrFovf and xrt_fov so either can be fed in field by field.
//
// Deliberately free of every openxr/monado header: the divergence policy below
// is pure arithmetic and is unit tested without a headset, a socket or vulkan.
struct fov4
{
	float left;
	float right;
	float up;
	float down;

	bool operator==(const fov4 &) const = default;
};

// Largest disagreement between two fields of view on any single half-angle,
// in degrees. This is the quantity the periphery clip is measured in: a stream
// stamped with a fov whose angle_right is 5 degrees short of the display's
// leaves 5 degrees of that eye's outward periphery uncovered.
float max_half_angle_delta_deg(const fov4 & a, const fov4 & b);

// Radians in, degrees out. Every fov that reaches a log line goes through this,
// because degrees are the unit the symptom is described and measured in.
fov4 to_degrees(const fov4 & radians);

// printf format and argument pack for a fov4 that is already in degrees, so
// every fov line in the server reads the same way.
#define WIVRN_FOV_FMT "L%+7.2f R%+7.2f U%+7.2f D%+7.2f"
#define WIVRN_FOV_ARGS(deg) (deg).left, (deg).right, (deg).up, (deg).down

// Keeps the widest field of view seen so far, half-angle by half-angle.
//
// The half-angles are signed outward from the view axis: left and down are
// negative, right and up positive, so "widest" is the minimum on one pair and
// the maximum on the other. Feeding a narrower fov through this never narrows
// the result -- that is the point. A fov that only ever grows cannot leave a
// wedge of the display uncovered, and the cost of one that is too wide is a
// slightly lower angular pixel density, nothing more, provided the frame is
// actually rendered at the widened value rather than merely stamped with it.
class fov_floor
{
public:
	// Returns the widened fov and records it. NaN half-angles are ignored
	// rather than allowed to poison the accumulated maximum.
	fov4 widen(const fov4 & seen);

	bool has_floor() const
	{
		return have_floor;
	}

	const fov4 & floor() const
	{
		return accumulated;
	}

private:
	fov4 accumulated{};
	bool have_floor = false;
};

// Watches a fov that is supposed to hold still and reports when it does not.
//
// The first fov observed becomes the reference, because the question the logs
// have to answer is whether the value in use drifted away from the one the
// headset announced, not what its absolute value is. Reports are rate limited
// so a fov that oscillates every frame costs one line per interval rather than
// one line per frame on the tracking or the frame thread.
class fov_divergence_watch
{
public:
	enum class report
	{
		// Nothing to say: either no reference yet was needed, the value
		// matches the reference, or a divergence was suppressed by the
		// rate limit.
		none,
		// First observation, now the reference. Worth one line so the
		// reference can be compared against the connect-time announcement.
		first,
		// Diverged from the reference by more than the threshold, and the
		// rate limit allowed a line.
		diverged,
	};

	fov_divergence_watch(float threshold_deg = 0.5f, int64_t min_interval_ns = 5'000'000'000) :
	        threshold_deg(threshold_deg), min_interval_ns(min_interval_ns) {}

	// Feeds one observation. out_delta_deg, when not null, receives the
	// divergence from the reference in degrees (0 for the first observation).
	report observe(const fov4 & seen, int64_t now_ns, float * out_delta_deg = nullptr);

	const fov4 & reference_fov() const
	{
		return reference;
	}

	bool has_reference() const
	{
		return have_reference;
	}

private:
	fov4 reference{};
	bool have_reference = false;
	int64_t last_report_ns = 0;
	float threshold_deg;
	int64_t min_interval_ns;
};

} // namespace wivrn
