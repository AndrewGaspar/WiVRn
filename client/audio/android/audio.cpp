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

#include "audio.h"

#include "application.h"
#include "hypxr_take_mic.h"
#include "utils/named_thread.h"
#include "wivrn_client.h"
#include "xr/instance.h"

#include "spdlog/spdlog.h"
#include <aaudio/AAudio.h>
#include <chrono>

#if WIVRN_MIC_SILENCE_WATCHDOG
#include <filesystem>
#include <fstream>
#include <string>

namespace
{
// How often the watchdog thread samples the state of the capture stream.
const auto mic_watchdog_poll_interval = std::chrono::milliseconds(1000);

// Name of the state file dropped in the app's external files directory, so
// that a wedge can be diagnosed with a plain
//   adb shell cat /sdcard/Android/data/org.meumeu.wivrn.local/files/mic_watchdog_state.txt
// instead of having to catch the right moment in logcat.
constexpr const char * mic_state_file_name = "mic_watchdog_state.txt";

const char * input_preset_name(int32_t preset)
{
	switch (preset)
	{
		case AAUDIO_INPUT_PRESET_UNPROCESSED:
			return "unprocessed";
		case AAUDIO_INPUT_PRESET_VOICE_COMMUNICATION:
			return "voice_communication";
		case -1:
			return "none";
		default:
			return "other";
	}
}
} // namespace
#endif

void wivrn::android::audio::exit()
{
	exiting = true;
	if (speaker)
	{
		speaker_stop_ack.wait(false);
		AAudioStream_requestStop(speaker);
	}
	if (microphone and mic_running)
	{
		microphone_stop_ack.wait(false);
		AAudioStream_requestStop(microphone);
	}
}

int32_t wivrn::android::audio::speaker_data_cb(AAudioStream * stream, void * userdata, void * audio_data_v, int32_t num_frames)
{
	auto self = (wivrn::android::audio *)userdata;
	uint8_t * audio_data = (uint8_t *)audio_data_v;

	if (self->exiting)
	{
		self->speaker_stop_ack = true;
		self->speaker_stop_ack.notify_all();
		return AAUDIO_CALLBACK_RESULT_STOP;
	}

	size_t frame_size = AAudioStream_getChannelCount(stream) * sizeof(uint16_t);

	while (num_frames != 0)
	{
		// remaining bytes in existing buffer
		ptrdiff_t tmp_remain = self->speaker_tmp.payload.size_bytes();
		// limit to requested frames
		tmp_remain = std::min<ptrdiff_t>(tmp_remain, num_frames * frame_size);
		if (tmp_remain)
		{
			memcpy(audio_data, self->speaker_tmp.payload.data(), tmp_remain);
			self->speaker_tmp.payload = self->speaker_tmp.payload.subspan(tmp_remain);
			audio_data += tmp_remain;
			num_frames -= tmp_remain / frame_size;
			self->buffer_size_bytes.fetch_sub(tmp_remain);
		}
		else
		{
			if (auto tmp = self->output_buffer.read())
			{
				self->speaker_tmp = std::move(*tmp);
			}
			else
			{
				// Buffer underrun: add 5ms buffer
				size_t target_buffer_size = frame_size * AAudioStream_getSampleRate(stream) * 0.005;
#if __cpp_lib_shared_ptr_arrays >= 201707L
				self->speaker_tmp.data.c = std::make_shared<uint8_t[]>(target_buffer_size, 0);
#else
				self->speaker_tmp.data.c.reset(new uint8_t[target_buffer_size]());
#endif
				self->speaker_tmp.payload = std::span(self->speaker_tmp.data.c.get(), target_buffer_size);
				self->buffer_size_bytes += target_buffer_size;
				spdlog::debug("Audio sync: underrun, add {} bytes buffer",
				              target_buffer_size);
			}
		}
	}

	// If we have more than 50ms of buffered data, discard some data
	if (self->buffer_size_bytes > frame_size * AAudioStream_getSampleRate(stream) * 0.05)
	{
		// discard excess data until we only have 30ms left
		size_t target_buffer_size = frame_size * AAudioStream_getSampleRate(stream) * 0.03;
		while (self->buffer_size_bytes > target_buffer_size and self->output_buffer.size() > 1)
		{
			auto tmp = self->output_buffer.read();
			if (not tmp)
				break;
			auto prev = self->buffer_size_bytes.fetch_sub(tmp->payload.size_bytes());
			spdlog::info("Audio sync: discard {} bytes (buffer {} target {})",
			             tmp->payload.size_bytes(),
			             prev,
			             target_buffer_size);
		}
	}

	return AAUDIO_CALLBACK_RESULT_CONTINUE;
}

int32_t wivrn::android::audio::microphone_data_cb(AAudioStream * stream, void * userdata, void * audio_data_v, int32_t num_frames)
{
	auto self = (wivrn::android::audio *)userdata;
	uint8_t * audio_data = (uint8_t *)audio_data_v;

	if (self->exiting)
	{
		self->microphone_stop_ack = true;
		self->microphone_stop_ack.notify_all();
		self->mic_running = false;
		return AAUDIO_CALLBACK_RESULT_STOP;
	}

	size_t frame_size = AAudioStream_getChannelCount(stream) * sizeof(uint16_t);

	// Copy data because we encrypt in-place, we don't want to write on the input data
	thread_local std::vector<uint8_t> data_copy;
	data_copy.assign(audio_data, audio_data + frame_size * num_frames);

#if WIVRN_MIC_SILENCE_WATCHDOG
	// Feed the silence watchdog. Must be done before send_control, which
	// encrypts the buffer in place.
	self->mic_data_callbacks.fetch_add(1, std::memory_order_relaxed);
	if (not self->mic_has_signal.load(std::memory_order_relaxed) and
	    has_audio_signal(data_copy.data(), data_copy.size()))
		self->mic_has_signal.store(true, std::memory_order_relaxed);
#endif

	const XrTime timestamp = self->instance.now();

	// The device-side take's microphone track, when one is running. It is a tee
	// and not a second capture: this is the only place the raw PCM and the
	// XrTime that stamps it exist together, and the call is a relaxed atomic
	// load when no take is recording. It must happen before send_control, which
	// encrypts the buffer in place.
	if (hypxr_take_mic::active())
		hypxr_take_mic::push(data_copy.data(),
		                     data_copy.size(),
		                     AAudioStream_getSampleRate(stream),
		                     AAudioStream_getChannelCount(stream),
		                     int64_t(timestamp));

	try
	{
		self->session.send_control(wivrn::audio_data{
		        .timestamp = timestamp,
		        .payload = std::span(data_copy),
		});
	}
	catch (...)
	{
		self->microphone_stop_ack = true;
		self->microphone_stop_ack.notify_all();
		self->mic_running = false;
		return AAUDIO_CALLBACK_RESULT_STOP;
	}

	return AAUDIO_CALLBACK_RESULT_CONTINUE;
}

void wivrn::android::audio::build_microphone(AAudioStreamBuilder * builder, int32_t sample_rate, int32_t num_channels)
{
#if WIVRN_MIC_SILENCE_WATCHDOG
	mic_sample_rate = sample_rate;
	mic_num_channels = num_channels;
	// The new stream has not captured anything yet.
	mic_has_signal = false;
	mic_stream_generation.fetch_add(1);
#endif

	AAudioStreamBuilder_setDirection(builder, AAUDIO_DIRECTION_INPUT);
	AAudioStreamBuilder_setSampleRate(builder, sample_rate);
	AAudioStreamBuilder_setChannelCount(builder, num_channels);
	AAudioStreamBuilder_setPerformanceMode(builder, AAUDIO_PERFORMANCE_MODE_LOW_LATENCY);
	AAudioStreamBuilder_setSharingMode(builder, AAUDIO_SHARING_MODE_EXCLUSIVE);
	AAudioStreamBuilder_setFormat(builder, AAUDIO_FORMAT_PCM_I16);

	int32_t configured_preset = application::get_config().mic_unprocessed_audio
	                                    ? AAUDIO_INPUT_PRESET_UNPROCESSED
	                                    : AAUDIO_INPUT_PRESET_VOICE_COMMUNICATION;
#if WIVRN_MIC_SILENCE_WATCHDOG
	// The tier 3 recovery action builds the stream with the preset the user did
	// not configure: that is the remaining delta of the settings toggle which
	// cures the wedge every time.
	int32_t preset = mic_input_preset_override.load(std::memory_order_relaxed);
	if (preset < 0)
		preset = configured_preset;
	mic_input_preset.store(preset, std::memory_order_relaxed);
#else
	const int32_t preset = configured_preset;
#endif
	AAudioStreamBuilder_setInputPreset(builder, (aaudio_input_preset_t)preset);

	AAudioStreamBuilder_setDataCallback(builder, &microphone_data_cb, this);
	AAudioStreamBuilder_setErrorCallback(builder, &microphone_error_cb, this);

	// AAudio only writes the out parameter on success: clear it first so that a
	// failed open leaves a null pointer rather than the previous, closed stream.
	microphone = nullptr;
	aaudio_result_t result = AAudioStreamBuilder_openStream(builder, &microphone);
	if (result != AAUDIO_OK)
	{
		microphone = nullptr;
		spdlog::error("Cannot create input stream: {}", AAudio_convertResultToText(result));
	}
	mic_running = false;
	// Microphone is started manually by a tracking_control packet
}

void wivrn::android::audio::build_speaker(AAudioStreamBuilder * builder, int32_t sample_rate, int32_t num_channels)
{
	AAudioStreamBuilder_setDirection(builder, AAUDIO_DIRECTION_OUTPUT);
	AAudioStreamBuilder_setSampleRate(builder, sample_rate);
	AAudioStreamBuilder_setChannelCount(builder, num_channels);
	AAudioStreamBuilder_setPerformanceMode(builder, AAUDIO_PERFORMANCE_MODE_LOW_LATENCY);
	AAudioStreamBuilder_setSharingMode(builder, AAUDIO_SHARING_MODE_EXCLUSIVE);
	AAudioStreamBuilder_setFormat(builder, AAUDIO_FORMAT_PCM_I16);

	AAudioStreamBuilder_setDataCallback(builder, &speaker_data_cb, this);
	AAudioStreamBuilder_setErrorCallback(builder, &speaker_error_cb, this);

	// AAudio only writes the out parameter on success. Clear it first and bail
	// out on failure: the old code called AAudioStream_requestStart() on the
	// unmodified pointer, then closed it without clearing it, which left a
	// dangling `speaker` behind. Harmless when this only ran once at startup,
	// not when a recovery action rebuilds the stream.
	speaker = nullptr;
	aaudio_result_t result = AAudioStreamBuilder_openStream(builder, &speaker);
	if (result != AAUDIO_OK or not speaker)
	{
		speaker = nullptr;
		spdlog::error("Cannot create output stream: {}", AAudio_convertResultToText(result));
		return;
	}

#if WIVRN_MIC_SILENCE_WATCHDOG
	speaker_sample_rate = sample_rate;
	speaker_num_channels = num_channels;
#endif

	result = AAudioStream_requestStart(speaker);
	if (result == AAUDIO_OK)
		spdlog::info("Speaker stream started");
	else
	{
		AAudioStream_close(speaker);
		speaker = nullptr;
		spdlog::warn("Speaker stream failed to start: {}", AAudio_convertResultToText(result));
	}
}

void wivrn::android::audio::recreate_stream(AAudioStreamStruct * stream)
{
	if (exiting)
		return;
	std::unique_lock lock(mutex);

	if (recreate_thread.joinable())
	{
		assert(recreate_thread.get_id() != std::this_thread::get_id());
		recreate_thread.join();
	}

	recreate_thread = utils::named_thread("recreate_audio", [=, this]() {
		std::unique_lock lock(mutex);
		size_t num_channels = AAudioStream_getChannelCount(stream);
		size_t sample_rate = AAudioStream_getSampleRate(stream);

		AAudioStream_requestStop(stream);
		AAudioStream_close(stream);

		AAudioStreamBuilder * builder;
		aaudio_result_t result = AAudio_createStreamBuilder(&builder);
		if (result != AAUDIO_OK)
			spdlog::error("Cannot create stream builder: {}", AAudio_convertResultToText(result));

		if (stream == speaker)
			build_speaker(builder, sample_rate, num_channels);
		else if (stream == microphone)
			build_microphone(builder, sample_rate, num_channels);
		else
			spdlog::error("Stream to recreate is neither speaker, not microphone!");

		AAudioStreamBuilder_delete(builder);
	});
}

#if WIVRN_MIC_SILENCE_WATCHDOG
bool wivrn::android::audio::reopen_microphone()
{
	std::unique_lock lock(mutex);

	if (exiting)
		return false;

	AAudioStream * stream = microphone;
	if (not stream)
		return false;

	bool was_running = mic_running;

	// Publish the closed state first: set_mic_state() checks it without the
	// mutex.
	microphone = nullptr;
	AAudioStream_requestStop(stream);
	AAudioStream_close(stream);

	AAudioStreamBuilder * builder;
	aaudio_result_t result = AAudio_createStreamBuilder(&builder);
	if (result != AAUDIO_OK)
	{
		spdlog::error("Cannot create stream builder: {}", AAudio_convertResultToText(result));
		return false;
	}

	// Same builder path as the initial open: identical format, preset and
	// sharing mode.
	build_microphone(builder, mic_sample_rate, mic_num_channels);
	AAudioStreamBuilder_delete(builder);

	if (not microphone)
		return false;

	// build_microphone() leaves mic_running false, so this really does start
	// the new stream.
	if (was_running)
		set_mic_state(true);

	return true;
}

bool wivrn::android::audio::rebuild_audio_pipeline()
{
	std::unique_lock lock(mutex);

	if (exiting)
		return false;

	// Deliberately not conditioned on `microphone` being open: this also runs
	// as the last-resort rescue for a previous action that failed to re-open
	// it at all. All it needs is the stream parameters, which build_microphone()
	// and build_speaker() recorded.
	if (mic_sample_rate <= 0 or mic_num_channels <= 0)
		return false;

	const bool was_running = mic_running;
	const bool rebuild_speaker = speaker_sample_rate > 0 and speaker_num_channels > 0;

	// Tear down the whole pipeline, capture *and* playback. This is the scope
	// the "Unprocessed Microphone Audio" toggle really has: the setting only
	// exists in the lobby, so applying it means leaving the stream, which
	// destroys this object and both its AAudio streams, and reconnecting. It
	// matters because the VOICE_COMMUNICATION input preset pulls in the
	// platform's voice pre-processing, which references the output stream, so
	// re-opening the capture stream alone leaves half of that chain in place.
	//
	// Publish the closed state first: set_mic_state() checks it without the
	// mutex.
	if (AAudioStream * stream = microphone)
	{
		microphone = nullptr;
		AAudioStream_requestStop(stream);
		AAudioStream_close(stream);
	}
	if (AAudioStream * stream = speaker)
	{
		speaker = nullptr;
		AAudioStream_requestStop(stream);
		AAudioStream_close(stream);
	}

	AAudioStreamBuilder * builder;
	aaudio_result_t result = AAudio_createStreamBuilder(&builder);
	if (result != AAUDIO_OK)
	{
		spdlog::error("Cannot create stream builder: {}", AAudio_convertResultToText(result));
		return false;
	}

	// Same order as the constructor: microphone first, then speaker.
	build_microphone(builder, mic_sample_rate, mic_num_channels);
	if (rebuild_speaker)
		build_speaker(builder, speaker_sample_rate, speaker_num_channels);

	AAudioStreamBuilder_delete(builder);

	if (not microphone)
		return false;

	if (was_running)
		set_mic_state(true);

	return true;
}

void wivrn::android::audio::init_mic_state_file()
{
	std::string dir;

	if (android_app * app = application::native_app(); app and app->activity)
	{
		// getExternalFilesDir(null): readable over adb without run-as, which
		// the release APK does not allow.
		if (const char * ext = app->activity->externalDataPath; ext and *ext)
			dir = ext;
		else if (const char * internal = app->activity->internalDataPath; internal and *internal)
		{
			// Derive it from /data/user/0/<package>/files, the package name is
			// not known to native code otherwise (the release build appends an
			// applicationIdSuffix).
			std::string path = internal;
			size_t end = path.rfind("/files");
			if (end == std::string::npos)
				end = path.size();
			size_t start = (end > 0) ? path.rfind('/', end - 1) : std::string::npos;
			if (start != std::string::npos and start + 1 < end)
				dir = "/sdcard/Android/data/" + path.substr(start + 1, end - start - 1) + "/files";
		}
	}

	if (dir.empty())
		dir = application::get_config_path().native();

	if (dir.empty())
		return;

	std::error_code ec;
	std::filesystem::create_directories(dir, ec);

	mic_state_file = dir + "/" + mic_state_file_name;
	spdlog::info("Microphone watchdog state file: {}", mic_state_file);
}

void wivrn::android::audio::write_mic_state_file(const mic_silence_watchdog & watchdog,
                                                 int64_t now,
                                                 int64_t last_transition,
                                                 const char * last_transition_name)
{
	if (mic_state_file.empty())
		return;

	bool stream_open;
	{
		std::unique_lock lock(mutex);
		stream_open = microphone != nullptr;
	}

	// Write and rename, so that a reader never sees a half-written file.
	const std::string tmp = mic_state_file + ".tmp";
	{
		std::ofstream f(tmp, std::ios::trunc);
		if (not f)
			return;

		f << "# WiVRn microphone silence watchdog\n";
		f << "state=" << watchdog.state_name() << "\n";
		f << "last_transition=" << last_transition_name << "\n";
		f << "last_transition_ms=" << last_transition << "\n";
		f << "uptime_ms=" << now << "\n";
		f << "next_tier=" << watchdog.tier() << "\n";
		f << "tier1_attempts=" << watchdog.tier_attempts(1) << "\n";
		f << "tier2_attempts=" << watchdog.tier_attempts(2) << "\n";
		f << "tier3_attempts=" << watchdog.tier_attempts(3) << "\n";
		f << "total_actions=" << watchdog.action_count() << "\n";
		f << "slow_retry_cycles=" << watchdog.slow_retry_count() << "\n";
		f << "input_preset=" << input_preset_name(mic_input_preset.load(std::memory_order_relaxed)) << "\n";
		f << "preset_is_alternate=" << (watchdog.alternate_preset() ? 1 : 0) << "\n";
		f << "mic_running=" << (mic_running.load() ? 1 : 0) << "\n";
		f << "stream_open=" << (stream_open ? 1 : 0) << "\n";
		f << "has_signal=" << (mic_has_signal.load() ? 1 : 0) << "\n";
		f << "data_callbacks=" << mic_data_callbacks.load() << "\n";
		f << "stream_generation=" << mic_stream_generation.load() << "\n";
	}

	std::error_code ec;
	std::filesystem::rename(tmp, mic_state_file, ec);
	if (ec)
		std::filesystem::remove(tmp, ec);
}

void wivrn::android::audio::mic_watchdog_main()
{
	const auto epoch = std::chrono::steady_clock::now();
	auto now_ms = [&]() {
		return (mic_silence_watchdog::time_ms)std::chrono::duration_cast<std::chrono::milliseconds>(
		               std::chrono::steady_clock::now() - epoch)
		        .count();
	};

	init_mic_state_file();

	const mic_silence_watchdog::config cfg;
	mic_silence_watchdog watchdog{cfg};
	bool was_running = false;
	uint64_t generation = mic_stream_generation;
	int64_t last_transition = 0;
	int64_t last_rescue = 0;

	auto publish = [&](const char * transition) {
		last_transition = now_ms();
		write_mic_state_file(watchdog, last_transition, last_transition, transition);
	};

	// The input preset the user asked for, and the one the ladder alternates to.
	auto configured_preset_value = []() {
		return application::get_config().mic_unprocessed_audio
		               ? (int32_t)AAUDIO_INPUT_PRESET_UNPROCESSED
		               : (int32_t)AAUDIO_INPUT_PRESET_VOICE_COMMUNICATION;
	};
	auto alternate_preset_value = [&]() {
		return configured_preset_value() == AAUDIO_INPUT_PRESET_UNPROCESSED
		               ? (int32_t)AAUDIO_INPUT_PRESET_VOICE_COMMUNICATION
		               : (int32_t)AAUDIO_INPUT_PRESET_UNPROCESSED;
	};

	publish("watchdog_started");

	while (true)
	{
		{
			std::unique_lock lock(mic_watchdog_mutex);
			mic_watchdog_cv.wait_for(lock, mic_watchdog_poll_interval, [&]() { return mic_watchdog_stop; });
			if (mic_watchdog_stop)
				return;
		}

		if (exiting)
			return;

		// A stream was opened behind our back (AAudio error callback): watch it
		// from scratch, it is a new draw in the same lottery. Our own recovery
		// actions bump the generation too, and resynchronise it themselves so
		// that they do not reset the ladder they are in the middle of climbing.
		if (uint64_t gen = mic_stream_generation; gen != generation)
		{
			generation = gen;
			was_running = mic_running;
			if (was_running)
				watchdog.mic_started(now_ms(), mic_data_callbacks);
			else
				watchdog.mic_stopped();
			publish("stream_recreated");
		}

		// The microphone is started and stopped by the server, watch it only
		// while it is supposed to be capturing.
		bool running = mic_running;
		if (running != was_running)
		{
			was_running = running;
			if (running)
			{
				// A new session starts from the user's configured preset.
				mic_input_preset_override.store(-1, std::memory_order_relaxed);
				watchdog.mic_started(now_ms(), mic_data_callbacks);
				publish("mic_started");
			}
			else
			{
				watchdog.mic_stopped();
				publish("mic_stopped");
			}
		}
		if (not running)
			continue;

		// A previous recovery action left us with no capture stream at all
		// (capture permission revoked, or the platform refusing to open one).
		// The data callback count is frozen, so the detector below can never
		// fire: retry the rebuild on the slow cadence rather than staying dead
		// for the rest of the session.
		bool stream_open;
		{
			std::unique_lock lock(mutex);
			stream_open = microphone != nullptr;
		}
		if (not stream_open)
		{
			if (now_ms() - last_rescue >= cfg.slow_retry_interval)
			{
				last_rescue = now_ms();
				spdlog::warn("Microphone: no capture stream, rebuilding the audio pipeline");
				mic_input_preset_override.store(-1, std::memory_order_relaxed);
				if (rebuild_audio_pipeline())
					watchdog.action_completed(now_ms(), mic_data_callbacks);
				was_running = mic_running;
				generation = mic_stream_generation;
				publish("rescue_rebuild");
			}
			continue;
		}

		const auto silence = watchdog.current_timeout();
		const int tier = watchdog.tier();
		const int cycles_before = watchdog.slow_retry_count();
		const auto act = watchdog.poll(now_ms(), mic_data_callbacks, mic_has_signal);

		switch (act)
		{
			case mic_silence_watchdog::action::none:
				// The ladder just ran out: back off, but never disable.
				if (watchdog.slow_retry_count() != cycles_before)
				{
					spdlog::error("Microphone: still capturing digital silence after {} recovery actions, "
					              "retrying every {}s (microphone muted, or capture permission revoked?)",
					              watchdog.action_count(),
					              cfg.slow_retry_interval / 1000);
					publish("slow_retry");
				}
				break;

			case mic_silence_watchdog::action::recovered:
				if (watchdog.action_count() > 0)
					spdlog::info("Microphone: capture recovered after {} recovery action(s), input preset {}",
					             watchdog.action_count(),
					             input_preset_name(mic_input_preset.load(std::memory_order_relaxed)));
				// The live stream keeps whatever preset made it work, but any
				// later rebuild starts from the user's setting again.
				mic_input_preset_override.store(-1, std::memory_order_relaxed);
				publish("recovered");
				break;

			case mic_silence_watchdog::action::reopen_stream:
			case mic_silence_watchdog::action::rebuild_pipeline:
			case mic_silence_watchdog::action::flip_preset:
			{
				const char * name = mic_silence_watchdog::action_name(act);

				// The policy owns which preset each rung uses: tier 1 spends
				// its odd attempts on the other preset, tier 2 stays on the
				// configured one, tier 3 alternates every attempt. -1 means
				// "whatever the user configured".
				const int32_t preset = watchdog.alternate_preset() ? alternate_preset_value()
				                                                   : configured_preset_value();
				mic_input_preset_override.store(watchdog.alternate_preset() ? preset : -1,
				                                std::memory_order_relaxed);

				spdlog::warn("Microphone: captured only digital silence for {}ms, running {} "
				             "(action {}, tier {} attempt {}, preset {})",
				             silence,
				             name,
				             watchdog.action_count(),
				             tier,
				             watchdog.tier_attempts(tier),
				             input_preset_name(preset));

				const bool ok = (act == mic_silence_watchdog::action::reopen_stream)
				                        ? reopen_microphone()
				                        : rebuild_audio_pipeline();

				if (ok)
				{
					watchdog.action_completed(now_ms(), mic_data_callbacks);
					publish(name);
				}
				else
				{
					spdlog::error("Microphone: {} failed, retrying in {}s",
					              name,
					              cfg.slow_retry_interval / 1000);
					watchdog.action_failed(now_ms());
					last_rescue = now_ms();
					publish("action_failed");
				}

				// build_microphone() bumped the generation and reset
				// mic_running: resynchronise both, or the next iteration would
				// mistake our own rebuild for an AAudio error-callback recreate
				// and restart the ladder from tier 1.
				was_running = mic_running;
				generation = mic_stream_generation;
				break;
			}
		}
	}
}

void wivrn::android::audio::start_mic_watchdog()
{
	mic_watchdog_thread = utils::named_thread("mic_watchdog", [this]() { mic_watchdog_main(); });
}

void wivrn::android::audio::stop_mic_watchdog()
{
	if (not mic_watchdog_thread.joinable())
		return;

	{
		std::unique_lock lock(mic_watchdog_mutex);
		mic_watchdog_stop = true;
	}
	mic_watchdog_cv.notify_all();
	mic_watchdog_thread.join();
}
#endif

void wivrn::android::audio::speaker_error_cb(AAudioStream * stream, void * userdata, aaudio_result_t error)
{
	auto self = (wivrn::android::audio *)userdata;
	spdlog::warn("Speaker stream interrupted: {}", AAudio_convertResultToText(error));
	if (error == AAUDIO_ERROR_DISCONNECTED)
		self->recreate_stream(stream);
}

void wivrn::android::audio::microphone_error_cb(AAudioStream * stream, void * userdata, aaudio_result_t error)
{
	auto self = (wivrn::android::audio *)userdata;
	spdlog::warn("Microphone stream interrupted: {}", AAudio_convertResultToText(error));
	if (error == AAUDIO_ERROR_DISCONNECTED)
		self->recreate_stream(stream);
}

wivrn::android::audio::audio(const wivrn::to_headset::audio_stream_description & desc, wivrn_session & session, xr::instance & instance) :
        session(session), instance(instance)
{
	std::unique_lock lock(mutex);
	AAudioStreamBuilder * builder;
	aaudio_result_t result = AAudio_createStreamBuilder(&builder);
	if (result != AAUDIO_OK)
		throw std::runtime_error(std::string("Cannot create stream builder: ") + AAudio_convertResultToText(result));

	if (desc.microphone)
		build_microphone(builder, desc.microphone->sample_rate, desc.microphone->num_channels);

	if (desc.speaker)
		build_speaker(builder, desc.speaker->sample_rate, desc.speaker->num_channels);

	AAudioStreamBuilder_delete(builder);

#if WIVRN_MIC_SILENCE_WATCHDOG
	if (microphone)
		start_mic_watchdog();
#endif
}

wivrn::android::audio::~audio()
{
#if WIVRN_MIC_SILENCE_WATCHDOG
	// Before exit(): the watchdog owns the microphone stream lifetime while it
	// runs.
	stop_mic_watchdog();
#endif

	exit();

	for (auto stream: {speaker, microphone})
	{
		if (stream)
			AAudioStream_close(stream);
	}

	std::unique_lock lock(mutex);
	if (recreate_thread.joinable())
		recreate_thread.join();
}

void wivrn::android::audio::operator()(wivrn::audio_data && data)
{
	auto size = data.payload.size_bytes();
	if (output_buffer.write(std::move(data)))
		buffer_size_bytes.fetch_add(size);
}

void wivrn::android::audio::set_mic_state(bool running)
{
	if (not microphone)
		return;

	auto old = mic_running.exchange(running);
	if (old == running)
		return;
	if (running)
		AAudioStream_requestStart(microphone);
	else
		AAudioStream_requestStop(microphone);
}

void wivrn::android::audio::get_audio_description(wivrn::from_headset::headset_info_packet & info)
{
	AAudioStreamBuilder * builder;

	aaudio_result_t result = AAudio_createStreamBuilder(&builder);
	if (result != AAUDIO_OK)
		return;

	AAudioStreamBuilder_setDirection(builder, AAUDIO_DIRECTION_OUTPUT);
	AAudioStream * stream;
	result = AAudioStreamBuilder_openStream(builder, &stream);

	if (result == AAUDIO_OK)
	{
		info.speaker = {
		        .num_channels = (uint8_t)AAudioStream_getChannelCount(stream),
		        .sample_rate = (uint32_t)AAudioStream_getSampleRate(stream)};

		AAudioStream_close(stream);
	}

	AAudioStreamBuilder_setDirection(builder, AAUDIO_DIRECTION_INPUT);

	AAudioStreamBuilder_setSampleRate(builder, 48'000);
	result = AAudioStreamBuilder_openStream(builder, &stream);

	if (result != AAUDIO_OK)
	{
		AAudioStreamBuilder_setSampleRate(builder, AAUDIO_UNSPECIFIED);
		result = AAudioStreamBuilder_openStream(builder, &stream);
	}

	if (result == AAUDIO_OK)
	{
		info.microphone = {
		        .num_channels = 1, // Some headsets report 2 channels but then fail
		        .sample_rate = (uint32_t)AAudioStream_getSampleRate(stream),
		};

		AAudioStream_close(stream);
	}

	AAudioStreamBuilder_delete(builder);
}
