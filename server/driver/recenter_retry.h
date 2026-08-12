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

namespace wivrn
{

// The headset sends recenter as an edge, but Monado can reject it while the
// current head relation is invalid. Keep the edge pending until a tracking
// packet has made a usable relation available and the recenter succeeds.
class recenter_retry
{
	bool pending = false;
	bool failure_reported = false;

public:
	// Returns true only for the first request in a pending generation.
	constexpr bool request()
	{
		const bool newly_pending = not pending;
		pending = true;
		return newly_pending;
	}

	constexpr bool ready(bool head_pose_valid, bool clock_offset_valid) const
	{
		return pending and head_pose_valid and clock_offset_valid;
	}

	constexpr void succeeded()
	{
		pending = false;
		failure_reported = false;
	}

	// Returns true only for the first failed attempt in a pending generation.
	constexpr bool failed()
	{
		if (not pending or failure_reported)
			return false;
		failure_reported = true;
		return true;
	}

	constexpr bool is_pending() const
	{
		return pending;
	}
};

} // namespace wivrn
