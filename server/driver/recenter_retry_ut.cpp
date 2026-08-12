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

// Compile-time tests for the one-shot recenter retry policy. This has no
// Monado or OpenXR dependency:
//
//   c++ -std=c++20 -fsyntax-only server/driver/recenter_retry_ut.cpp

#include "recenter_retry.h"

namespace
{

constexpr bool no_request_never_attempts()
{
	wivrn::recenter_retry retry;
	return not retry.is_pending() and not retry.ready(true, true) and not retry.failed();
}

constexpr bool invalid_tracking_stays_pending()
{
	wivrn::recenter_retry retry;
	return retry.request() and retry.is_pending() and
	       not retry.ready(false, true) and not retry.ready(true, false) and
	       retry.ready(true, true);
}

constexpr bool failure_retries_without_repeating_the_warning()
{
	wivrn::recenter_retry retry;
	retry.request();
	if (not retry.ready(true, true) or not retry.failed())
		return false;
	return retry.is_pending() and retry.ready(true, true) and not retry.failed();
}

constexpr bool success_clears_and_a_later_request_rearms()
{
	wivrn::recenter_retry retry;
	retry.request();
	retry.failed();
	retry.succeeded();
	if (retry.is_pending() or retry.ready(true, true))
		return false;
	return retry.request() and retry.ready(true, true) and retry.failed();
}

constexpr bool duplicate_requests_coalesce()
{
	wivrn::recenter_retry retry;
	return retry.request() and not retry.request() and retry.is_pending();
}

static_assert(no_request_never_attempts());
static_assert(invalid_tracking_stays_pending());
static_assert(failure_retries_without_repeating_the_warning());
static_assert(success_clears_and_a_later_request_rearms());
static_assert(duplicate_requests_coalesce());

} // namespace
