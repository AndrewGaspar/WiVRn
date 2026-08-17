// Exercises the recorder transfer scavenger: what it does to the budget under a
// quiet link, a congested one and a jittery one, when the base delay it learned
// stops being true, and which {chunk_size, chunk_interval_ms} pairs a budget
// turns into.
//
// The controller takes its clock as an argument, so every one of these runs in
// no time and without a socket.

#include "hypxr_transfer_pacer.h"

#include <cassert>
#include <cstdio>

using namespace wivrn;
using namespace wivrn::transfer_pacing;

namespace
{
using clock = std::chrono::steady_clock;

constexpr uint32_t ms = 1000; // microseconds per millisecond

// A pacer driven at the cadence the driver uses: one sample per second.
class driver
{
	hypxr_transfer_pacer pacer;
	clock::time_point now = clock::time_point{} + std::chrono::hours(1);

public:
	hypxr_transfer_pacer::decision tick(uint32_t srtt_us, uint32_t rttvar_us = 2 * ms)
	{
		auto result = pacer.update({.srtt_us = srtt_us, .rttvar_us = rttvar_us}, now);
		now += std::chrono::seconds(1);
		return result;
	}

	// Feeds the same sample n times and returns the last decision
	hypxr_transfer_pacer::decision hold(size_t n, uint32_t srtt_us, uint32_t rttvar_us = 2 * ms)
	{
		hypxr_transfer_pacer::decision result{};
		for (size_t i = 0; i < n; ++i)
			result = tick(srtt_us, rttvar_us);
		return result;
	}

	void restart()
	{
		pacer.restart();
	}

	uint64_t budget() const
	{
		return pacer.budget_bytes_per_s();
	}

	uint32_t base() const
	{
		return pacer.base_delay_us();
	}
};

void test_pace_derivation()
{
	// The floor is exactly the pace that shipped as the fixed trickle
	const auto floor_pace = pace_for_budget(floor_bytes_per_s);
	assert(floor_pace.chunk_size == 16 * 1024);
	assert(floor_pace.chunk_interval_ms == 40);
	assert(floor_pace.rate_bytes_per_s() == floor_bytes_per_s);

	// The ceiling is reachable without leaving the preferred interval
	const auto ceiling_pace = pace_for_budget(streaming_ceiling_bytes_per_s);
	assert(ceiling_pace.chunk_interval_ms == nominal_chunk_interval_ms);
	assert(ceiling_pace.chunk_size <= max_chunk_size);
	assert(ceiling_pace.rate_bytes_per_s() <= streaming_ceiling_bytes_per_s);
	assert(ceiling_pace.rate_bytes_per_s() > 3 * 1024 * 1024);

	// Everything the controller can ask for is expressible, and never asks for
	// more than the budget it came from
	for (uint64_t budget = floor_bytes_per_s; budget <= streaming_ceiling_bytes_per_s; budget += 4096)
	{
		const auto pace = pace_for_budget(budget);
		assert(pace.chunk_size >= min_chunk_size);
		assert(pace.chunk_size <= max_chunk_size);
		assert(pace.chunk_interval_ms >= 1);
		assert(pace.chunk_interval_ms <= max_chunk_interval_ms);
		assert(pace.rate_bytes_per_s() <= budget);
	}

	// A budget past the ceiling still lands inside what the headset accepts:
	// the chunk stops growing and the gap shrinks instead
	const auto huge = pace_for_budget(100ull * 1024 * 1024);
	assert(huge.chunk_size == max_chunk_size);
	assert(huge.chunk_interval_ms >= 1);
	assert(huge.rate_bytes_per_s() <= 100ull * 1024 * 1024);

	// Below the slowest expressible pace the derivation gives the slowest one
	// rather than a chunk the headset would clamp back up
	const auto tiny = pace_for_budget(1000);
	assert(tiny.chunk_size == min_chunk_size);
	assert(tiny.chunk_interval_ms == max_chunk_interval_ms);

	// A pace is a function of the budget alone
	assert(pace_for_budget(floor_bytes_per_s) == floor_pace);
}

void test_ramp_under_flat_rtt()
{
	driver d;

	auto first = d.tick(20 * ms);
	assert(first.base_delay_us == 20 * ms);
	assert(first.queuing_delay_us == 0);
	assert(first.budget_bytes_per_s == floor_bytes_per_s + ramp_step_bytes_per_s);

	uint64_t previous = first.budget_bytes_per_s;
	for (int i = 0; i < 13; ++i)
	{
		auto next = d.tick(20 * ms);
		assert(next.base_delay_us == 20 * ms);
		assert(next.budget_bytes_per_s > previous);
		assert(next.budget_bytes_per_s <= streaming_ceiling_bytes_per_s);
		previous = next.budget_bytes_per_s;
	}

	// Fifteen seconds of a quiet link is enough to reach the ceiling, and no
	// amount of quiet takes it past
	auto settled = d.hold(20, 20 * ms);
	assert(settled.budget_bytes_per_s == streaming_ceiling_bytes_per_s);
	assert(settled.pace.rate_bytes_per_s() <= streaming_ceiling_bytes_per_s);
}

void test_multiplicative_backoff()
{
	driver d;
	d.hold(30, 20 * ms);
	assert(d.budget() == streaming_ceiling_bytes_per_s);

	// Queuing delay at three times the target: the cut is capped at half the
	// budget per tick, so it takes a few ticks to reach the floor rather than
	// one
	uint64_t previous = d.budget();
	int ticks = 0;
	while (d.budget() > floor_bytes_per_s)
	{
		auto next = d.tick(140 * ms);
		assert(next.queuing_delay_us == 120 * ms);
		assert(next.budget_bytes_per_s < previous);
		assert(next.budget_bytes_per_s >= previous / 2);
		previous = next.budget_bytes_per_s;
		++ticks;
		assert(ticks < 20);
	}
	assert(ticks >= 3);
	assert(d.budget() == floor_bytes_per_s);

	// However bad it gets, the transfer keeps the sip that is known to be safe
	auto starved = d.hold(5, 500 * ms);
	assert(starved.budget_bytes_per_s == floor_bytes_per_s);
	assert(starved.pace.chunk_size == 16 * 1024);
	assert(starved.pace.chunk_interval_ms == 40);

	// A shallow overshoot costs proportionally less than a deep one
	driver shallow;
	shallow.hold(30, 20 * ms);
	const uint64_t before = shallow.budget();
	auto gentle = shallow.tick(70 * ms); // 30 ms over the target
	assert(gentle.budget_bytes_per_s > before / 2);
	assert(gentle.budget_bytes_per_s < before);
}

void test_backoff_beats_the_ramp_filter()
{
	// The ramp waits for a quiet filter, the backoff acts on the newest sample:
	// one spike costs budget even though the last four seconds were quiet.
	driver d;
	d.hold(10, 20 * ms);
	const uint64_t before = d.budget();
	auto spike = d.tick(200 * ms, 5 * ms);
	assert(spike.budget_bytes_per_s == before / 2);
}

void test_jitter_deadband()
{
	// 55 ms of queuing on a link whose own variance is 20 ms is not evidence of
	// anything. Once the filter agrees the link is no longer quiet, the budget
	// holds: no cut, no ramp.
	driver noisy;
	noisy.hold(4, 20 * ms);
	noisy.hold(current_filter_samples, 75 * ms, 20 * ms);
	const uint64_t held = noisy.budget();
	auto same = noisy.hold(3, 75 * ms, 20 * ms);
	assert(same.budget_bytes_per_s == held);

	// The same queuing on a link that is not jittery is congestion
	driver steady;
	steady.hold(4, 20 * ms);
	const uint64_t before = steady.budget();
	auto cut = steady.tick(75 * ms, 1 * ms);
	assert(cut.budget_bytes_per_s < before);
}

void test_base_window_expiry()
{
	driver d;
	d.hold(4, 20 * ms);
	assert(d.base() == 20 * ms);

	// The path changes and the round trip is now 100 ms everywhere. Measured
	// against the old base that reads as 80 ms of queuing, and the transfer
	// drops to the floor.
	auto congested = d.hold(10, 100 * ms);
	assert(congested.base_delay_us == 20 * ms);
	assert(congested.budget_bytes_per_s == floor_bytes_per_s);

	// The old minimum has to expire, or the transfer would sit at the floor for
	// the rest of the session on a link that is not congested at all.
	d.hold(60, 100 * ms);
	assert(d.base() == 100 * ms);
	auto recovered = d.hold(4, 100 * ms);
	assert(recovered.base_delay_us == 100 * ms);
	assert(recovered.queuing_delay_us == 0);
	assert(recovered.budget_bytes_per_s > floor_bytes_per_s);
}

void test_restart()
{
	driver d;
	d.hold(10, 20 * ms);
	assert(d.budget() > floor_bytes_per_s);

	// A session that starts mid-transfer drops the budget to the floor
	d.restart();
	assert(d.budget() == floor_bytes_per_s);

	// and the quiet samples from before it started do not let the ramp start
	// again on a link that is no longer quiet
	auto after = d.tick(75 * ms, 20 * ms);
	assert(after.budget_bytes_per_s == floor_bytes_per_s);

	// What was learned about the path itself survives
	assert(d.base() == 20 * ms);
}
} // namespace

int main()
{
	test_pace_derivation();
	test_ramp_under_flat_rtt();
	test_multiplicative_backoff();
	test_backoff_beats_the_ramp_filter();
	test_jitter_deadband();
	test_base_window_expiry();
	test_restart();

	std::printf("transfer pacer tests passed\n");
}
