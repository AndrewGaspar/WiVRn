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

#include "hypxr_take.h"

#include "utils/hypxr_ffmpeg_pipe.h"
#include "wivrn_ipc.h"

#include "os/os_time.h"
#include "util/u_logging.h"

#include <chrono>
#include <fstream>
#include <pthread.h>
#include <system_error>
#include <utility>

namespace
{
constexpr uint32_t default_overlay_hz = 45;
constexpr const char * default_encoder = "ffv1";

// ~45 s of pose track at 90 Hz. Deep because losing telemetry loses the take's
// only irreplaceable record: pixels can be re-encoded, a pose that was never
// written down is gone.
constexpr size_t telemetry_queue_depth = 4096;
constexpr size_t clock_queue_depth = 4096;

// Two seconds of stereo 48 kHz. The audio path is realtime, so this is sized to
// survive a disk hiccup rather than a stall.
constexpr size_t audio_ring_frames = 96000;

constexpr auto clock_sample_interval_ns = 1'000'000'000;
} // namespace

namespace wivrn
{

std::atomic<bool> hypxr_take::running{false};
std::mutex hypxr_take::instance_mutex;
std::shared_ptr<hypxr_take> hypxr_take::instance;

hypxr_take::hypxr_take(const take_start_request & request, std::filesystem::path bundle, std::string id) :
        dir(std::move(bundle)),
        take_id(std::move(id)),
        target_hz(request.overlay_hz ? request.overlay_hz : default_overlay_hz),
        encoder_name(request.encoder.empty() ? default_encoder : request.encoder),
        telemetry_queue(telemetry_queue_depth),
        clock_queue(clock_queue_depth)
{
	manifest.take_id = take_id;
	manifest.git_desc = request.git_desc;
	manifest.tree_commit = request.tree_commit;
	manifest.protocol_version_hex = request.protocol_version_hex;
	manifest.overlay_target_hz = target_hz;
	manifest.overlay_encoder = encoder_name;

	sidecar_thread = std::jthread([this](std::stop_token tok) {
		pthread_setname_np(pthread_self(), "take-sidecar");
		run_sidecar(std::move(tok));
	});
	audio_thread = std::jthread([this](std::stop_token tok) {
		pthread_setname_np(pthread_self(), "take-audio");
		run_audio(std::move(tok));
	});
}

hypxr_take::~hypxr_take()
{
	stopping_flag.store(true, std::memory_order_release);
	{
		std::lock_guard lock(mutex);
		if (state == take_state::recording)
			state = take_state::stopping;
	}
	wake.notify_all();
	audio_thread = {};
	sidecar_thread = {};
}

std::shared_ptr<hypxr_take> hypxr_take::current()
{
	std::lock_guard lock(instance_mutex);
	return instance;
}

take_report hypxr_take::report_locked() const
{
	return take_report{
	        .state = state,
	        .detail = detail,
	        .bundle_path = dir.string(),
	        .frames = frames_seen,
	        .frames_dropped = frames_without_video,
	};
}

take_report hypxr_take::start(const take_start_request & request)
{
	std::shared_ptr<hypxr_take> previous;
	{
		std::lock_guard lock(instance_mutex);
		if (instance)
		{
			std::lock_guard take_lock(instance->mutex);
			if (instance->state != take_state::idle and instance->state != take_state::failed)
				return instance->report_locked();
		}
		previous = std::move(instance);
		instance.reset();
	}
	previous.reset();

	take_report refusal{.state = take_state::failed};

	if (not request.output_directory.empty() and request.output_directory.front() != '/')
	{
		refusal.detail = "output directory must be absolute";
		return refusal;
	}
	if (not request.encoder.empty() and not is_known_overlay_encoder(request.encoder))
	{
		refusal.detail = "unknown overlay encoder '" + request.encoder + "', expected ffv1, png or utvideo";
		return refusal;
	}
	if (request.overlay_hz > 240)
	{
		refusal.detail = "overlay rate is out of range";
		return refusal;
	}
	// Refuse up front rather than produce a bundle whose video files are all
	// zero bytes and only say so at the end.
	if (not ffmpeg_available())
	{
		refusal.detail = "ffmpeg is not on PATH; a take needs it to encode the overlay and the audio";
		return refusal;
	}

	const auto now = std::chrono::system_clock::now();
	const auto epoch = now.time_since_epoch();
	const std::time_t seconds = std::chrono::duration_cast<std::chrono::seconds>(epoch).count();
	const int ms = int(std::chrono::duration_cast<std::chrono::milliseconds>(epoch).count() % 1000);
	std::tm local{};
	localtime_r(&seconds, &local);

	const auto id = take_id_from(local, ms);
	const auto name = take_bundle_dirname(id);
	if (name.empty())
	{
		// Cannot happen with a clock that works, and the consequence if it
		// ever did -- writing overlay/ and audio/ straight into the
		// caller's output directory -- is bad enough to check for.
		refusal.detail = "could not name a bundle for " + id;
		return refusal;
	}
	const auto bundle = std::filesystem::path(request.output_directory) / name;

	std::error_code ec;
	std::filesystem::create_directories(bundle / "overlay", ec);
	if (ec)
	{
		refusal.detail = "cannot create " + bundle.string() + ": " + ec.message();
		return refusal;
	}
	std::filesystem::create_directories(bundle / "audio", ec);
	if (ec)
	{
		refusal.detail = "cannot create " + (bundle / "audio").string() + ": " + ec.message();
		return refusal;
	}

	auto take = std::make_shared<hypxr_take>(request, bundle, id);
	{
		std::lock_guard lock(instance_mutex);
		instance = take;
	}
	running.store(true, std::memory_order_release);

	U_LOG_W("[take] started %s in %s, overlay %u Hz, encoder %s",
	        id.c_str(),
	        bundle.c_str(),
	        take->target_hz,
	        take->encoder_name.c_str());

	std::lock_guard lock(take->mutex);
	return take->report_locked();
}

take_report hypxr_take::stop()
{
	auto take = current();
	if (not take)
		return take_report{.state = take_state::idle, .detail = "no take is running"};

	running.store(false, std::memory_order_release);
	take->stopping_flag.store(true, std::memory_order_release);
	{
		std::lock_guard lock(take->mutex);
		if (take->state == take_state::recording)
			take->state = take_state::stopping;
	}
	take->wake.notify_all();

	std::lock_guard lock(take->mutex);
	return take->report_locked();
}

take_report hypxr_take::status()
{
	auto take = current();
	if (not take)
		return take_report{.state = take_state::idle, .detail = "no take is running"};

	std::lock_guard lock(take->mutex);
	return take->report_locked();
}

bool hypxr_take::claim_overlay(uint32_t width, uint32_t height, take_alpha alpha)
{
	std::lock_guard lock(mutex);
	if (state != take_state::recording or overlay_claimed)
		return false;

	overlay_claimed = true;
	overlay_open = true;
	manifest.source_overlay = true;
	manifest.overlay_width = width;
	manifest.overlay_height = height;
	manifest.overlay_alpha = alpha;
	return true;
}

void hypxr_take::overlay_ended()
{
	{
		std::lock_guard lock(mutex);
		if (not overlay_open)
			return;
		overlay_open = false;

		// The overlay stopping on its own means the streaming session
		// went away. There is nothing left to record, so the take stops
		// itself rather than sit open producing an empty timeline.
		if (state == take_state::recording)
		{
			manifest.notes.push_back(
			        "overlay capture ended while the take was still running (the streaming "
			        "session went away); the take stopped itself");
			state = take_state::stopping;
			stopping_flag.store(true, std::memory_order_release);
			running.store(false, std::memory_order_release);
		}
	}
	wake.notify_all();
}

void hypxr_take::note(std::string text)
{
	std::lock_guard lock(mutex);
	manifest.notes.push_back(std::move(text));
}

void hypxr_take::push_telemetry(take_telemetry_record record)
{
	std::lock_guard lock(mutex);
	if (state != take_state::recording)
		return;
	++frames_seen;
	if (record.dropped)
		++frames_without_video;
	telemetry_queue.push(std::move(record));
}

void hypxr_take::sample_clock(int64_t offset_ns, bool stable, std::optional<uint32_t> rtt_us)
{
	if (not active())
		return;
	if (auto take = current())
		take->take_clock_sample(offset_ns, stable, rtt_us);
}

void hypxr_take::take_clock_sample(int64_t offset_ns, bool stable, std::optional<uint32_t> rtt_us)
{
	// An unstable estimate is not a measurement of anything; a gap in
	// clock.jsonl says "no answer here" more honestly than a wrong number.
	if (not stable)
		return;

	const int64_t now = os_monotonic_get_ns();
	std::lock_guard lock(mutex);
	if (state != take_state::recording)
		return;
	if (last_clock_sample_ns and now - last_clock_sample_ns < clock_sample_interval_ns)
		return;
	last_clock_sample_ns = now;
	clock_queue.push(take_clock_record{.t_host_ns = now, .offset_ns = offset_ns, .rtt_us = rtt_us});
}

void hypxr_take::push_audio(const uint8_t * pcm,
                            size_t bytes,
                            uint32_t sample_rate_hz,
                            uint32_t channels,
                            int64_t t_host_ns)
{
	if (not active())
		return;
	if (auto take = current())
		take->tee_audio(pcm, bytes, sample_rate_hz, channels, t_host_ns);
}

void hypxr_take::tee_audio(const uint8_t * pcm, size_t bytes, uint32_t rate, uint32_t channels, int64_t t_host_ns)
{
	if (not pcm or bytes == 0 or rate == 0 or channels == 0)
		return;

	// The producer is a realtime audio callback. It never waits: a tee it
	// cannot get into right now costs a counted hole, not a glitch in the
	// audio the wearer is actually hearing.
	std::unique_lock lock(audio_mutex, std::try_to_lock);
	if (not lock)
	{
		audio_frames_missed.fetch_add(1, std::memory_order_relaxed);
		return;
	}

	if (not audio_ring)
	{
		audio_rate = rate;
		audio_channels = channels;
		audio_start_ns = t_host_ns;
		audio_ring.emplace(audio_ring_frames, size_t(channels) * sizeof(int16_t));
	}
	else if (rate != audio_rate or channels != audio_channels)
	{
		// The format cannot change mid-stream: the flac header is
		// already written. Count the chunk out rather than corrupt it.
		audio_frames_missed.fetch_add(1, std::memory_order_relaxed);
		return;
	}

	audio_ring->push(pcm, bytes);
}

void hypxr_take::run_sidecar(std::stop_token tok)
{
	std::ofstream telemetry(dir / "telemetry.jsonl", std::ios::binary | std::ios::trunc);
	std::ofstream clock(dir / "clock.jsonl", std::ios::binary | std::ios::trunc);

	const auto drain = [&] {
		// The producer is the frame thread, so the lock is held for the
		// two swaps and nothing else: serializing telemetry and touching
		// the disk both happen with the queue already handed over.
		drop_oldest_ring<take_telemetry_record> t_batch(0);
		drop_oldest_ring<take_clock_record> c_batch(0);
		{
			std::lock_guard lock(mutex);
			t_batch = std::exchange(telemetry_queue, drop_oldest_ring<take_telemetry_record>(telemetry_queue_depth));
			c_batch = std::exchange(clock_queue, drop_oldest_ring<take_clock_record>(clock_queue_depth));
		}

		while (auto record = t_batch.pop())
		{
			telemetry << to_json(*record) << '\n';
			++telemetry_written;
		}
		while (auto record = c_batch.pop())
			clock << to_json(*record) << '\n';

		if (auto lost = t_batch.dropped())
		{
			std::lock_guard lock(mutex);
			telemetry_queue_lost += lost;
		}
		telemetry.flush();
		clock.flush();
	};

	while (not tok.stop_requested())
	{
		{
			std::unique_lock lock(mutex);
			wake.wait_for(lock, std::chrono::milliseconds(100));
			if (state == take_state::stopping and not overlay_open)
				break;
		}
		drain();
	}

	drain();
	telemetry.close();
	clock.close();
	finalize();
}

void hypxr_take::run_audio(std::stop_token tok)
{
	block_sigpipe_on_this_thread();

	std::unique_ptr<ffmpeg_pipe> flac;
	std::vector<uint8_t> scratch;

	const auto drain = [&] {
		size_t frame_bytes = 0;
		{
			std::lock_guard lock(audio_mutex);
			if (not audio_ring)
				return;
			frame_bytes = audio_ring->frame_size();
			if (scratch.size() < 65536)
				scratch.resize(65536);
		}

		if (not flac)
		{
			uint32_t rate, channels;
			{
				std::lock_guard lock(audio_mutex);
				rate = audio_rate;
				channels = audio_channels;
			}
			try
			{
				flac = std::make_unique<ffmpeg_pipe>(
				        take_audio_ffmpeg_args(rate, channels, (dir / "audio" / "app.flac").string()),
				        (dir / "audio" / "app.ffmpeg.log").string(),
				        "app audio");
			}
			catch (const std::exception & e)
			{
				note(std::string("could not start the audio encoder: ") + e.what());
				std::lock_guard lock(audio_mutex);
				audio_ring.reset();
				return;
			}
		}

		for (;;)
		{
			size_t bytes = 0;
			{
				std::lock_guard lock(audio_mutex);
				if (not audio_ring)
					return;
				bytes = audio_ring->pop(scratch.data(), scratch.size());
			}
			if (bytes == 0)
				return;
			if (not flac->write(std::span(scratch.data(), bytes)))
				return;
			audio_frames_written += bytes / std::max<size_t>(frame_bytes, 1);
		}
	};

	while (not tok.stop_requested() and not stop_requested())
	{
		{
			std::unique_lock lock(mutex);
			wake.wait_for(lock, std::chrono::milliseconds(20));
		}
		drain();
	}
	drain();

	if (flac)
	{
		const int status = flac->finish();
		if (status != 0)
			note("the audio encoder exited with status " + std::to_string(status) +
			     "; see audio/app.ffmpeg.log");
		flac.reset();

		take_audio_sidecar sidecar;
		{
			std::lock_guard lock(audio_mutex);
			sidecar.start_t_host_ns = audio_start_ns;
			sidecar.sample_rate_hz = audio_rate;
			sidecar.channels = audio_channels;
			sidecar.frames_written = audio_frames_written;
			sidecar.frames_dropped = audio_ring ? audio_ring->dropped_frames() : 0;
		}
		sidecar.frames_dropped += audio_frames_missed.load(std::memory_order_relaxed);

		std::ofstream out(dir / "audio" / "app.json", std::ios::binary | std::ios::trunc);
		out << to_json(sidecar) << '\n';

		std::lock_guard lock(mutex);
		manifest.source_app_audio = sidecar.frames_written > 0;
	}

	audio_done.store(true, std::memory_order_release);
	wake.notify_all();
}

void hypxr_take::finalize()
{
	// The audio thread owns audio/app.flac and audio/app.json; the manifest
	// may not claim the bundle is whole until it has closed them.
	for (int waited = 0; waited < 20000 and not audio_done.load(std::memory_order_acquire); waited += 20)
		std::this_thread::sleep_for(std::chrono::milliseconds(20));

	take_manifest snapshot;
	{
		std::lock_guard lock(mutex);
		snapshot = manifest;
		if (frames_without_video)
			snapshot.notes.push_back(
			        std::to_string(frames_without_video) + " of " + std::to_string(frames_seen) +
			        " composited frames have no pixels in the video: decimation to the " +
			        std::to_string(target_hz) + " Hz target plus readback drops");
		if (telemetry_queue_lost)
			snapshot.notes.push_back(
			        std::to_string(telemetry_queue_lost) +
			        " telemetry records were dropped before they could be written: the "
			        "sidecar queue overflowed, so telemetry.jsonl has gaps");
	}

	if (auto refusal = take_manifest_refusal(snapshot))
	{
		std::lock_guard lock(mutex);
		state = take_state::failed;
		detail = "no manifest written: " + *refusal;
		U_LOG_W("[take] %s left incomplete: %s", take_id.c_str(), detail.c_str());
		return;
	}

	// Last, and only now: a manifest in a .hypxrtake directory is the
	// bundle's own statement that nothing is still being written into it.
	std::ofstream out(dir / "manifest.json", std::ios::binary | std::ios::trunc);
	out << to_json(snapshot);
	out.flush();
	const bool ok = bool(out);
	out.close();

	std::lock_guard lock(mutex);
	if (not ok)
	{
		state = take_state::failed;
		detail = "could not write " + (dir / "manifest.json").string();
		U_LOG_W("[take] %s", detail.c_str());
		return;
	}
	state = take_state::idle;
	detail.clear();
	U_LOG_W("[take] %s finished: %llu frames, %llu without video, %llu telemetry records",
	        take_id.c_str(),
	        (unsigned long long)frames_seen,
	        (unsigned long long)frames_without_video,
	        (unsigned long long)telemetry_written);
}

void handle_take_control(const to_monado::take_control & request)
{
	take_report report;
	switch (request.command)
	{
		case take_command_kind::start:
			report = hypxr_take::start(take_start_request{
			        .output_directory = request.output_directory,
			        .overlay_hz = request.overlay_hz,
			        .encoder = request.encoder,
			        .git_desc = request.git_desc,
			        .tree_commit = request.tree_commit,
			        .protocol_version_hex = request.protocol_version_hex,
			});
			break;
		case take_command_kind::stop:
			report = hypxr_take::stop();
			break;
		case take_command_kind::status:
			report = hypxr_take::status();
			break;
	}

	try
	{
		send_to_main(from_monado::take_status{
		        .request_id = request.request_id,
		        .state = report.state,
		        .detail = std::move(report.detail),
		        .bundle_path = std::move(report.bundle_path),
		        .frames = report.frames,
		        .frames_dropped = report.frames_dropped,
		});
	}
	catch (const std::exception & e)
	{
		U_LOG_W("[take] cannot answer the main loop: %s", e.what());
	}
}

} // namespace wivrn
