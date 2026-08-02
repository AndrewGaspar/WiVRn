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

#include "mic_silence_watchdog.h"
#include "utils/ring_buffer.h"
#include "wivrn_packets.h"
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>

// Mitigation for a Meta Horizon OS bug where an AAudio input stream can come up
// permanently delivering digital zeros. Define to 0 to compile it out.
#ifndef WIVRN_MIC_SILENCE_WATCHDOG
#define WIVRN_MIC_SILENCE_WATCHDOG 1
#endif

struct AAudioStreamStruct;
struct AAudioStreamBuilderStruct;

class wivrn_session;

namespace xr
{
class instance;
}

namespace wivrn::android
{
class audio
{
	static int32_t speaker_data_cb(AAudioStreamStruct *, void *, void *, int32_t);
	static int32_t microphone_data_cb(AAudioStreamStruct *, void *, void *, int32_t);

	static void microphone_error_cb(AAudioStreamStruct *, void *, int32_t);
	static void speaker_error_cb(AAudioStreamStruct *, void *, int32_t);

	void recreate_stream(AAudioStreamStruct *);

	// must own the mutex to call the method
	void build_microphone(AAudioStreamBuilderStruct *, int32_t, int32_t);
	void build_speaker(AAudioStreamBuilderStruct *, int32_t, int32_t);

	utils::ring_buffer<wivrn::audio_data, 100> output_buffer;
	std::atomic<size_t> buffer_size_bytes;

	wivrn::audio_data speaker_tmp;
	AAudioStreamStruct * speaker = nullptr;
	std::atomic<bool> speaker_stop_ack = false;
	AAudioStreamStruct * microphone = nullptr;
	std::atomic<bool> microphone_stop_ack = false;
	std::atomic<bool> mic_running = false;

	wivrn_session & session;
	xr::instance & instance;

	std::mutex mutex;
	std::atomic<bool> exiting = false;
	std::thread recreate_thread;

	void exit();

#if WIVRN_MIC_SILENCE_WATCHDOG
	// Parameters the microphone stream was built with, to rebuild an identical
	// one.
	int32_t mic_sample_rate = 0;
	int32_t mic_num_channels = 0;
	// Same for the speaker, which the tier 2/3 recovery actions rebuild too.
	int32_t speaker_sample_rate = 0;
	int32_t speaker_num_channels = 0;

	// Input preset the next microphone stream must be built with, or -1 to use
	// the one the user configured ("Unprocessed Microphone Audio"). The tier 3
	// recovery action alternates it; a stream that captures audio clears it, so
	// that any later rebuild starts from the user's setting again.
	std::atomic<int32_t> mic_input_preset_override = -1;
	// Input preset the current microphone stream was actually built with.
	std::atomic<int32_t> mic_input_preset = -1;

	// Written by the microphone data callback, read by the watchdog thread.
	std::atomic<uint64_t> mic_data_callbacks = 0;
	std::atomic<bool> mic_has_signal = false;
	// Incremented every time a microphone stream is opened, so that the
	// watchdog also watches streams re-created by the AAudio error callback.
	std::atomic<uint64_t> mic_stream_generation = 0;

	std::thread mic_watchdog_thread;
	std::mutex mic_watchdog_mutex;
	std::condition_variable mic_watchdog_cv;
	bool mic_watchdog_stop = false;

	// Where the watchdog publishes its state, so that a wedge can be diagnosed
	// without catching the right moment in logcat. Empty if it could not be
	// resolved.
	std::string mic_state_file;

	void start_mic_watchdog();
	void stop_mic_watchdog();
	void mic_watchdog_main();
	// Tier 1: closes and re-opens the microphone stream, keeping the preset.
	// Must not be called from an AAudio callback. Returns false if the stream
	// could not be re-opened.
	bool reopen_microphone();
	// Tier 2/3: closes and rebuilds both the microphone and the speaker stream,
	// in the constructor's order. This is the scope the "Unprocessed Microphone
	// Audio" toggle really has, since applying it means leaving the stream
	// (which destroys this object) and reconnecting.
	bool rebuild_audio_pipeline();
	// Resolves mic_state_file once, into the app's external files directory.
	void init_mic_state_file();
	void write_mic_state_file(const mic_silence_watchdog & watchdog,
	                          int64_t now,
	                          int64_t last_transition,
	                          const char * last_transition_name);
#endif

public:
	audio(const audio &) = delete;
	audio & operator=(const audio &) = delete;
	audio(const wivrn::to_headset::audio_stream_description &, wivrn_session &, xr::instance &);
	~audio();

	void operator()(wivrn::audio_data &&);

	void set_mic_state(bool running);

	static void get_audio_description(wivrn::from_headset::headset_info_packet & info);
};
} // namespace wivrn::android
