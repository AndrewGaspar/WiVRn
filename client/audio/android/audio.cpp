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
#include "utils/named_thread.h"
#include "wivrn_client.h"
#include "xr/instance.h"

#include "spdlog/spdlog.h"
#include <aaudio/AAudio.h>
#include <chrono>

#if WIVRN_MIC_SILENCE_WATCHDOG
namespace
{
// How often the watchdog thread samples the state of the capture stream.
const auto mic_watchdog_poll_interval = std::chrono::milliseconds(1000);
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

	try
	{
		self->session.send_control(wivrn::audio_data{
		        .timestamp = self->instance.now(),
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
	if (application::get_config().mic_unprocessed_audio)
		AAudioStreamBuilder_setInputPreset(builder, AAUDIO_INPUT_PRESET_UNPROCESSED);
	else
		AAudioStreamBuilder_setInputPreset(builder, AAUDIO_INPUT_PRESET_VOICE_COMMUNICATION);

	AAudioStreamBuilder_setDataCallback(builder, &microphone_data_cb, this);
	AAudioStreamBuilder_setErrorCallback(builder, &microphone_error_cb, this);

	aaudio_result_t result = AAudioStreamBuilder_openStream(builder, &microphone);
	if (result != AAUDIO_OK)
		spdlog::error("Cannot create input stream: {}", AAudio_convertResultToText(result));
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

	aaudio_result_t result = AAudioStreamBuilder_openStream(builder, &speaker);
	if (result != AAUDIO_OK)
		spdlog::error("Cannot create output stream: {}", AAudio_convertResultToText(result));

	AAudioStream_requestStart(speaker);
	if (result == AAUDIO_OK)
		spdlog::info("Speaker stream started");
	else
	{
		AAudioStream_close(speaker);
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

	if (was_running)
		set_mic_state(true);

	return true;
}

void wivrn::android::audio::mic_watchdog_main()
{
	const auto epoch = std::chrono::steady_clock::now();
	auto now_ms = [&]() {
		return (mic_silence_watchdog::time_ms)std::chrono::duration_cast<std::chrono::milliseconds>(
		               std::chrono::steady_clock::now() - epoch)
		        .count();
	};

	mic_silence_watchdog watchdog;
	bool was_running = false;
	uint64_t generation = mic_stream_generation;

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
		// from scratch, it is a new draw in the same lottery.
		if (uint64_t gen = mic_stream_generation; gen != generation)
		{
			generation = gen;
			was_running = mic_running;
			if (was_running)
				watchdog.mic_started(now_ms(), mic_data_callbacks);
			else
				watchdog.mic_stopped();
		}

		// The microphone is started and stopped by the server, watch it only
		// while it is supposed to be capturing.
		bool running = mic_running;
		if (running != was_running)
		{
			was_running = running;
			if (running)
				watchdog.mic_started(now_ms(), mic_data_callbacks);
			else
				watchdog.mic_stopped();
		}
		if (not running)
			continue;

		auto silence = watchdog.current_timeout();
		switch (watchdog.poll(now_ms(), mic_data_callbacks, mic_has_signal))
		{
			case mic_silence_watchdog::action::none:
				break;

			case mic_silence_watchdog::action::recovered:
				if (watchdog.reopen_count() > 0)
					spdlog::info("Microphone: capture recovered after {} re-open(s)", watchdog.reopen_count());
				break;

			case mic_silence_watchdog::action::reopen:
				spdlog::warn("Microphone: captured only digital silence for {}ms, re-opening the capture stream (attempt {})",
				             silence,
				             watchdog.reopen_count());
				if (reopen_microphone())
				{
					watchdog.stream_reopened(now_ms(), mic_data_callbacks);
					was_running = mic_running;
				}
				else
				{
					spdlog::error("Microphone: cannot re-open the capture stream, silence watchdog disabled");
					watchdog.reopen_failed();
				}
				break;

			case mic_silence_watchdog::action::give_up:
				spdlog::error("Microphone: still capturing digital silence after {} re-opens, silence watchdog disabled "
				              "(microphone muted, or capture permission revoked?)",
				              watchdog.reopen_count());
				break;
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
