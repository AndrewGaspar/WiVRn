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

#include <cmath>
#include <cstdio>
#include <numbers>

using namespace wivrn;

namespace
{

int failures = 0;

void check(bool cond, const char * what)
{
	if (not cond)
	{
		std::printf("FAIL: %s\n", what);
		++failures;
	}
}

constexpr float deg(float d)
{
	return d * std::numbers::pi_v<float> / 180.f;
}

// The fov the live Quest 3 announces, in the units the packets carry.
constexpr fov4 quest3_right_eye{deg(-40), deg(54), deg(44), deg(-55)};

constexpr int64_t sec = 1'000'000'000;

void test_delta_is_the_largest_single_half_angle()
{
	// Only angle_right moves, by 5 degrees: that is the whole answer, and it is
	// exactly the shape of the reported symptom, an outward angle falling short.
	fov4 clipped = quest3_right_eye;
	clipped.right = deg(49);

	const float d = max_half_angle_delta_deg(quest3_right_eye, clipped);
	check(std::abs(d - 5.f) < 0.01f, "a 5 degree outward clip reads as 5 degrees");

	// A fov compared against itself has no delta, whichever way round.
	check(max_half_angle_delta_deg(quest3_right_eye, quest3_right_eye) == 0.f, "identical fovs do not diverge");
	check(max_half_angle_delta_deg(clipped, quest3_right_eye) == d, "the delta is symmetric");

	// The largest disagreement wins even when a smaller one comes later in the
	// struct, so a clip is never masked by a wobble on another axis.
	fov4 mixed = quest3_right_eye;
	mixed.left -= deg(7);
	mixed.down += deg(1);
	check(std::abs(max_half_angle_delta_deg(quest3_right_eye, mixed) - 7.f) < 0.01f, "the largest half-angle delta wins");
}

void test_nan_always_trips()
{
	fov4 broken = quest3_right_eye;
	broken.right = std::nanf("");
	check(max_half_angle_delta_deg(quest3_right_eye, broken) > 1e9f, "a NaN half-angle always exceeds the threshold");
}

void test_first_observation_becomes_the_reference()
{
	fov_divergence_watch watch;
	check(not watch.has_reference(), "a fresh watch has no reference");

	float delta = -1;
	check(watch.observe(quest3_right_eye, 0, &delta) == fov_divergence_watch::report::first, "the first observation reports first");
	check(delta == 0.f, "the first observation has no delta");
	check(watch.has_reference(), "the first observation is kept as the reference");
	check(watch.reference_fov() == quest3_right_eye, "the reference is the first value seen");

	// A steady fov is silent no matter how many frames go by.
	for (int i = 1; i < 1000; ++i)
		check(watch.observe(quest3_right_eye, i * sec, &delta) == fov_divergence_watch::report::none, "a steady fov stays silent");
}

void test_small_moves_stay_under_the_threshold()
{
	fov_divergence_watch watch(0.5f, 5 * sec);
	watch.observe(quest3_right_eye, 0);

	fov4 jitter = quest3_right_eye;
	jitter.right += deg(0.4f);
	check(watch.observe(jitter, 100 * sec) == fov_divergence_watch::report::none, "a 0.4 degree wobble is below the threshold");

	jitter.right = quest3_right_eye.right + deg(0.6f);
	check(watch.observe(jitter, 200 * sec) == fov_divergence_watch::report::diverged, "a 0.6 degree move is above the threshold");
}

void test_divergence_is_rate_limited()
{
	fov_divergence_watch watch(0.5f, 5 * sec);
	watch.observe(quest3_right_eye, 0);

	fov4 clipped = quest3_right_eye;
	clipped.right = deg(49);

	// The first divergence is reported straight away only once the interval
	// since the reference has elapsed, and then at most once per interval.
	check(watch.observe(clipped, 1 * sec) == fov_divergence_watch::report::none, "a divergence inside the interval is suppressed");
	check(watch.observe(clipped, 6 * sec) == fov_divergence_watch::report::diverged, "a divergence past the interval is reported");
	check(watch.observe(clipped, 7 * sec) == fov_divergence_watch::report::none, "the next frame is suppressed");
	check(watch.observe(clipped, 10 * sec) == fov_divergence_watch::report::none, "still suppressed before the interval elapses");
	check(watch.observe(clipped, 12 * sec) == fov_divergence_watch::report::diverged, "reported again one interval later");

	// Coming back to the reference goes quiet without consuming the budget, so
	// the next real divergence is not delayed by the recovery.
	check(watch.observe(quest3_right_eye, 13 * sec) == fov_divergence_watch::report::none, "returning to the reference is silent");
	check(watch.observe(clipped, 18 * sec) == fov_divergence_watch::report::diverged, "a later divergence is still reported");
}

void test_the_reference_never_follows_the_drift()
{
	// The point of the watch is to keep saying "this is not what we started
	// with". If the reference tracked the last value, a slow drift would report
	// once and then fall silent, which is the failure mode being hunted.
	fov_divergence_watch watch(0.5f, 0);
	watch.observe(quest3_right_eye, 0);

	fov4 drifting = quest3_right_eye;
	for (int i = 1; i <= 5; ++i)
	{
		drifting.right = quest3_right_eye.right - deg(float(i));
		float delta = 0;
		check(watch.observe(drifting, i * sec, &delta) == fov_divergence_watch::report::diverged, "each step of the drift is reported");
		check(std::abs(delta - float(i)) < 0.01f, "the delta is measured against the first value, not the last");
	}
	check(watch.reference_fov() == quest3_right_eye, "the reference is untouched by the drift");
}

void test_the_floor_only_ever_widens()
{
	fov_floor floor;
	check(not floor.has_floor(), "a fresh floor has nothing to hold");

	// The first fov is taken as-is: with nothing to compare against there is
	// nothing to widen, and inventing a wider one would be a guess.
	check(floor.widen(quest3_right_eye) == quest3_right_eye, "the first fov passes through untouched");
	check(floor.has_floor(), "the first fov becomes the floor");

	// A narrower outward angle -- the reported symptom -- is refused.
	fov4 clipped = quest3_right_eye;
	clipped.right = deg(49);
	check(floor.widen(clipped) == quest3_right_eye, "a narrowed outward angle is refused");

	// So is a narrowing on the negative half-angles, where outward is toward
	// minus and a naive max would have kept the narrower value.
	fov4 narrowed_left = quest3_right_eye;
	narrowed_left.left = deg(-35);
	narrowed_left.down = deg(-50);
	check(floor.widen(narrowed_left) == quest3_right_eye, "narrowing toward zero on the negative angles is refused");

	// A genuinely wider fov is adopted, on each half-angle independently.
	fov4 wider = quest3_right_eye;
	wider.right = deg(56);
	wider.down = deg(-57);
	const fov4 result = floor.widen(wider);
	check(result.right == wider.right, "a wider outward angle is adopted");
	check(result.down == wider.down, "a wider downward angle is adopted");
	check(result.left == quest3_right_eye.left, "the untouched angles are left alone");
	check(result.up == quest3_right_eye.up, "the untouched angles are left alone");

	// And having adopted it, it does not give it back.
	check(floor.widen(quest3_right_eye) == result, "the floor does not give back what it adopted");
}

void test_the_floor_ignores_nan()
{
	fov_floor floor;
	floor.widen(quest3_right_eye);

	fov4 broken = quest3_right_eye;
	broken.right = std::nanf("");
	broken.left = std::nanf("");
	const fov4 result = floor.widen(broken);

	check(result == quest3_right_eye, "a NaN half-angle leaves the floor untouched");
	check(not std::isnan(result.right), "a NaN never becomes the floor");
}

} // namespace

int main()
{
	test_delta_is_the_largest_single_half_angle();
	test_nan_always_trips();
	test_first_observation_becomes_the_reference();
	test_small_moves_stay_under_the_threshold();
	test_divergence_is_rate_limited();
	test_the_reference_never_follows_the_drift();
	test_the_floor_only_ever_widens();
	test_the_floor_ignores_nan();

	if (failures)
	{
		std::printf("%d check(s) failed\n", failures);
		return 1;
	}
	std::printf("fov-watch: all checks passed\n");
	return 0;
}
