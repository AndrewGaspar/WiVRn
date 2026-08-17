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

#include "view_list.h"
#include "os/os_time.h"
#include "util/u_debug.h"
#include "util/u_logging.h"
#include "xrt_cast.h"

// EXPERIMENTAL, off by default, pending a log that convicts.
//
// Never let the fov handed to the rest of the server be narrower, on any
// half-angle, than the widest this connection has seen. The whole chain --
// xrLocateViews, what the application renders, the squasher, the fov stamped on
// the stream -- reads from the value this file publishes, so flooring it here
// keeps all four consistent: the application renders at the widened fov, and
// the stream is stamped with the same one. Flooring the stamp alone would be
// wrong, since the client maps the image onto whatever fov it is told and the
// picture would come out squeezed.
//
// If the periphery clip turns out to be a headset that transiently reports a
// narrowed fov, this closes it and keeps it closed. If it turns out to be the
// stamped pose being rotated instead, this changes nothing, which is why it is
// off until the logs say which.
DEBUG_GET_ONCE_BOOL_OPTION(fov_floor, "WIVRN_FOV_FLOOR", false)

namespace wivrn
{

void view_list::update_tracking(const from_headset::tracking & tracking, const clock_offset & offset)
{
	if (not std::ranges::contains(tracking.device_poses, device_id::HEAD, &from_headset::tracking::pose::device))
		return;

	std::lock_guard lock(mutex);
	flags = tracking.view_flags;

	const int64_t now_ns = os_monotonic_get_ns();

	for (size_t eye = 0; eye < 2; ++eye)
	{
		poses[eye] = xrt_cast(tracking.views[eye].pose);
		fovs[eye] = xrt_cast(tracking.views[eye].fov);

		// This value is accepted verbatim, with no clamping and no sanity
		// bound, and it is what every later stage -- xrLocateViews, the
		// squasher, the fov stamped on the stream -- ends up using. Say so
		// when it moves, and rate limit it: this runs on the tracking thread
		// at the headset's tracking rate.
		const auto & f = tracking.views[eye].fov;
		const fov4 seen{f.angleLeft, f.angleRight, f.angleUp, f.angleDown};
		float delta_deg = 0;
		switch (fov_watches[eye].observe(seen, now_ns, &delta_deg))
		{
			case fov_divergence_watch::report::none:
				break;
			case fov_divergence_watch::report::first: {
				const auto deg = to_degrees(seen);
				U_LOG_W("[fov] tracking: first per-frame fov, eye %zu " WIVRN_FOV_FMT, eye, WIVRN_FOV_ARGS(deg));
				break;
			}
			case fov_divergence_watch::report::diverged: {
				const auto was = to_degrees(fov_watches[eye].reference_fov());
				const auto deg = to_degrees(seen);
				U_LOG_W("[fov] tracking: eye %zu drifted %.2f deg, first " WIVRN_FOV_FMT " -> now " WIVRN_FOV_FMT,
				        eye, delta_deg, WIVRN_FOV_ARGS(was), WIVRN_FOV_ARGS(deg));
				break;
			}
		}

		if (debug_get_bool_option_fov_floor())
		{
			const fov4 floored = fov_floors[eye].widen(seen);
			fovs[eye] = xrt_fov{floored.left, floored.right, floored.up, floored.down};

			const float widened_by = max_half_angle_delta_deg(seen, floored);
			if (widened_by > 0.01f and fov_floor_reports[eye].observe(floored, now_ns) != fov_divergence_watch::report::none)
				U_LOG_W("[fov] floor: eye %zu widened by %.2f deg, headset " WIVRN_FOV_FMT " -> used " WIVRN_FOV_FMT,
				        eye, widened_by, WIVRN_FOV_ARGS(to_degrees(seen)), WIVRN_FOV_ARGS(to_degrees(floored)));
		}
	}

	head_poses.update_tracking(tracking, offset);
}

std::pair<XrTime, tracked_views> view_list::get_at(XrTime at_timestamp_ns)
{
	std::lock_guard lock(mutex);
	auto [t, pose] = head_poses.get_at(at_timestamp_ns);
	return {
	        t,
	        tracked_views{
	                .flags = flags,
	                .relation = pose,
	                .poses = poses,
	                .fovs = fovs,
	        },

	};
}
} // namespace wivrn
