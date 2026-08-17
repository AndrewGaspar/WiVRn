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

// A take: everything the host records at its own sources, written into one
// .hypxrtake bundle for an offline compositor to assemble later.
//
// Phase 1 of docs/openxr/research/27-full-fidelity-capture.md. Host only --
// nothing here crosses the wire, and the protocol hash is untouched by design.
//
// There is at most one take in the driver process at a time. It is reached
// through static functions rather than a session member because it deliberately
// outlives the session: a headset that disconnects mid-take must still leave a
// finished bundle behind, and the bundle is finished by this object, not by the
// compositor that fed it.
//
// The only thing a take costs a frame it is not recording is
// hypxr_take::active() -- one relaxed atomic load.

#include "hypxr_take_bundle.h"

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace to_monado
{
struct take_control;
}

namespace wivrn
{

class ffmpeg_pipe;

enum class take_command_kind : uint8_t
{
	start,
	stop,
	status,
};

enum class take_state : uint8_t
{
	idle,
	recording,
	stopping,
	failed,
};

struct take_start_request
{
	// Absolute; the main loop owns path policy and resolves it before the
	// driver ever sees it, exactly as it does for a recorder pull.
	std::string output_directory;
	uint32_t overlay_hz = 0;  // 0: the default
	std::string encoder;      // empty: the default
	std::string git_desc;     // provenance, resolved by the caller
	std::string tree_commit;
	std::string protocol_version_hex;
};

struct take_report
{
	take_state state = take_state::idle;
	std::string detail;
	std::string bundle_path;
	uint64_t frames = 0;
	uint64_t frames_dropped = 0;
};

class hypxr_take
{
public:
	// ------------------------------------------------------- control ----
	// All three run on the driver's network thread, out of the frame path.

	// Refuses if a take is already running, if ffmpeg is missing, or if the
	// bundle directory cannot be made. Never partially starts.
	static take_report start(const take_start_request &);
	// Asynchronous, like the recorder's: the encoders are still finishing
	// when this returns. Poll status until it leaves "stopping".
	static take_report stop();
	static take_report status();

	// The whole cost of a take on a frame that is not being recorded.
	static bool active()
	{
		return running.load(std::memory_order_relaxed);
	}

	// Takes a lock; called once when a capture attaches, never per frame.
	static std::shared_ptr<hypxr_take> current();

	// ------------------------------------------------- overlay source ----
	// Called by hypxr_take_capture, which owns the GPU ring and the two eye
	// encoders. The take only owns the bundle those files land in.

	const std::filesystem::path & bundle_dir() const
	{
		return dir;
	}
	uint32_t overlay_hz() const
	{
		return target_hz;
	}
	const std::string & overlay_encoder() const
	{
		return encoder_name;
	}

	// The overlay source is created once per take. A session that dies and
	// comes back does not reopen it: the files are already written and a
	// second pass would either truncate them or interleave two timelines.
	bool claim_overlay(uint32_t width, uint32_t height, take_alpha alpha);

	// The overlay's own thread closes its encoders when it sees this, which
	// is what lets a take stop even when the frame loop has stopped running.
	bool stop_requested() const
	{
		return stopping_flag.load(std::memory_order_acquire);
	}

	// The last thing the overlay source does. Until it is called the take
	// will not write a manifest, because the mkv files are not closed yet.
	void overlay_ended();
	void note(std::string);

	void push_telemetry(take_telemetry_record);

	// ------------------------------------------------------- audio tee ---
	// Called from the audio backend's realtime callback. Never blocks: a
	// contended tee drops the chunk and counts it.
	static void push_audio(const uint8_t * pcm,
	                       size_t bytes,
	                       uint32_t sample_rate_hz,
	                       uint32_t channels,
	                       int64_t t_host_ns);

	// ----------------------------------------------------- clock series ---
	// Called from the network thread on every loop; rate limited to ~1 Hz
	// inside. offset_ns is device_clock - host_clock.
	static void sample_clock(int64_t offset_ns, bool stable, std::optional<uint32_t> rtt_us);

	hypxr_take(const take_start_request &, std::filesystem::path dir, std::string take_id);
	~hypxr_take();

	hypxr_take(const hypxr_take &) = delete;
	hypxr_take & operator=(const hypxr_take &) = delete;

private:
	static std::atomic<bool> running;
	static std::mutex instance_mutex;
	static std::shared_ptr<hypxr_take> instance;

	const std::filesystem::path dir;
	const std::string take_id;
	const uint32_t target_hz;
	const std::string encoder_name;

	// Read by the overlay's own thread without the lock, so it can wind
	// itself down even while the take is busy elsewhere.
	std::atomic<bool> stopping_flag{false};

	mutable std::mutex mutex;
	std::condition_variable wake;
	take_state state = take_state::recording;
	std::string detail;
	bool overlay_claimed = false;
	bool overlay_open = false;
	take_manifest manifest;

	// telemetry.jsonl and clock.jsonl, drained by the sidecar thread. Deep
	// enough that a stalled disk costs a note rather than the pose track.
	drop_oldest_ring<take_telemetry_record> telemetry_queue;
	drop_oldest_ring<take_clock_record> clock_queue;
	uint64_t telemetry_written = 0;
	uint64_t telemetry_queue_lost = 0;
	uint64_t frames_seen = 0;
	uint64_t frames_without_video = 0;

	int64_t last_clock_sample_ns = 0;

	// The audio tee. Its ring is only ever touched under audio_mutex, which
	// the realtime producer only ever try_locks.
	std::mutex audio_mutex;
	std::optional<audio_drop_ring> audio_ring;
	uint32_t audio_rate = 0;
	uint32_t audio_channels = 0;
	int64_t audio_start_ns = 0;
	uint64_t audio_frames_written = 0;
	// Chunks the realtime producer could not even hand to the ring, counted
	// without a lock because it is counted from a realtime callback.
	std::atomic<uint64_t> audio_frames_missed{0};
	// The audio thread has closed app.flac and written app.json: the manifest
	// may not be written before this is true.
	std::atomic<bool> audio_done{false};

	std::jthread sidecar_thread;
	std::jthread audio_thread;

	void run_sidecar(std::stop_token);
	void run_audio(std::stop_token);
	void tee_audio(const uint8_t * pcm, size_t bytes, uint32_t rate, uint32_t channels, int64_t t_host_ns);
	void take_clock_sample(int64_t offset_ns, bool stable, std::optional<uint32_t> rtt_us);

	// Runs on the sidecar thread once the take is stopping and no source is
	// still feeding it. Flushes, closes, then writes the manifest -- last,
	// so its presence is what says the bundle is whole.
	void finalize();

	take_report report_locked() const;
};

// Runs one take command and answers the main loop. A free function because the
// driver reads from the main loop in three places -- during a session, while
// waiting to reconnect, and during the handshake -- and a take that survives a
// headset going away has to be controllable from all three.
void handle_take_control(const to_monado::take_control &);

} // namespace wivrn
