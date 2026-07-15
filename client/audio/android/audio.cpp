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
#include <algorithm>
#include <cmath>
#include <cstring>
#include <memory>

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
	// Stop AND join the mic sender thread here, while `session`/`instance` are
	// still alive: the jthread member is destroyed after them, so we must not
	// leave it running past exit(). It may be blocked in mic_notify.wait(), so
	// request_stop alone is not enough - bump the notify to wake it.
	if (mic_sender.joinable())
	{
		mic_stop.store(true, std::memory_order_release);
		mic_notify.fetch_add(1, std::memory_order_release);
		mic_notify.notify_one();
		mic_sender.join();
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

	// Stop capturing if we are shutting down, or if the sender thread saw the
	// session die (broken pipe): keeping AAudio running would just pile up sends
	// that can never succeed.
	if (self->exiting or self->mic_send_failed)
	{
		self->microphone_stop_ack = true;
		self->microphone_stop_ack.notify_all();
		self->mic_running = false;
		return AAUDIO_CALLBACK_RESULT_STOP;
	}

	// The whole pipeline (server + wivrn.source node) expects MONO S16. But AAudio
	// opens the Quest mic in STEREO, and the hardware HAL is 32-bit, so the format
	// we get is not necessarily what we might naively assume. We must NOT force the
	// system to convert into S16: requesting AAUDIO_FORMAT_PCM_I16 on a 32-bit HAL
	// makes Android run memcpy_to_i16_from_i32() in AudioRecord::processAudioBuffer,
	// which SIGSEGVs on this device (crash thread "AudioRecord"). So build_microphone
	// requests FLOAT (Android's native processing format, no i16 conversion), and
	// here we QUERY the actually-opened format and downmix to mono S16 OURSELVES,
	// reading exactly channels*num_frames input elements and writing num_frames S16.
	const int channels = std::max(1, AAudioStream_getChannelCount(stream));
	const aaudio_format_t fmt = AAudioStream_getFormat(stream);
	const size_t nbytes = size_t(num_frames) * sizeof(int16_t); // mono S16 on the wire

	std::shared_ptr<uint8_t[]> owned(new uint8_t[nbytes]);
	int16_t * out = reinterpret_cast<int16_t *>(owned.get());

	// Take the first (left) channel only - simplest and crash-proof: no averaging,
	// no cross-channel math, just one strided read per output frame.
	switch (fmt)
	{
		case AAUDIO_FORMAT_PCM_FLOAT:
		{
			const float * in = reinterpret_cast<const float *>(audio_data);
			for (int32_t f = 0; f < num_frames; ++f)
			{
				float v = in[size_t(f) * channels];
				v = v < -1.0f ? -1.0f : (v > 1.0f ? 1.0f : v);
				out[f] = int16_t(lrintf(v * 32767.0f));
			}
			break;
		}
		case AAUDIO_FORMAT_PCM_I16:
		{
			const int16_t * in = reinterpret_cast<const int16_t *>(audio_data);
			for (int32_t f = 0; f < num_frames; ++f)
				out[f] = in[size_t(f) * channels];
			break;
		}
		case AAUDIO_FORMAT_PCM_I32:
		{
			const int32_t * in = reinterpret_cast<const int32_t *>(audio_data);
			for (int32_t f = 0; f < num_frames; ++f)
				out[f] = int16_t(in[size_t(f) * channels] >> 16);
			break;
		}
		default:
			// Unknown format: never over-read - emit silence for this callback.
			memset(out, 0, nbytes);
			break;
	}

	wivrn::audio_data sample{
	        .timestamp = self->instance.now(),
	        .payload = std::span<uint8_t>(owned.get(), nbytes),
	        .data = {owned},
	};

	if (self->mic_buffer.write(std::move(sample)))
	{
		// wake the sender thread
		self->mic_notify.fetch_add(1, std::memory_order_release);
		self->mic_notify.notify_one();
	}
	else
	{
		// Ring full: the sender is blocked (uplink congested). Drop this packet
		// rather than block the capture callback. AAudio keeps running, so we
		// lose a little audio but avoid capture-side holes, and recover as soon
		// as the uplink frees up.
		self->mic_dropped.fetch_add(num_frames, std::memory_order_relaxed);
	}

	return AAUDIO_CALLBACK_RESULT_CONTINUE;
}

void wivrn::android::audio::mic_sender_loop()
{
	uint32_t last = 0;
	while (not mic_stop.load(std::memory_order_acquire))
	{
		// Block until the callback signals new data (or we are asked to stop).
		mic_notify.wait(last, std::memory_order_acquire);
		last = mic_notify.load(std::memory_order_acquire);

		while (auto sample = mic_buffer.read())
		{
			if (mic_stop.load(std::memory_order_acquire))
				return;
			try
			{
				// This is where the (potentially blocking) network send happens,
				// off the audio callback thread.
				session.send_control(std::move(*sample));
			}
			catch (...)
			{
				// Session gone (e.g. broken pipe). Tell the capture callback to
				// stop the AAudio stream and give up sending.
				mic_send_failed = true;
				mic_running = false;
				return;
			}
		}
	}
}

void wivrn::android::audio::build_microphone(AAudioStreamBuilder * builder, int32_t sample_rate, int32_t num_channels)
{
	AAudioStreamBuilder_setDirection(builder, AAUDIO_DIRECTION_INPUT);
	AAudioStreamBuilder_setSampleRate(builder, sample_rate);
	AAudioStreamBuilder_setChannelCount(builder, num_channels);
	AAudioStreamBuilder_setPerformanceMode(builder, AAUDIO_PERFORMANCE_MODE_LOW_LATENCY);
	AAudioStreamBuilder_setSharingMode(builder, AAUDIO_SHARING_MODE_EXCLUSIVE);
	// Request FLOAT, not S16. The Quest mic HAL is 32-bit; requesting S16 makes
	// Android run memcpy_to_i16_from_i32() (AudioRecord::processAudioBuffer), which
	// SIGSEGVs on this device. FLOAT is Android's native processing format so no
	// down-conversion runs; microphone_data_cb converts float->S16 mono itself.
	AAudioStreamBuilder_setFormat(builder, AAUDIO_FORMAT_PCM_FLOAT);
	if (application::get_config().mic_unprocessed_audio)
	{
		AAudioStreamBuilder_setInputPreset(builder, AAUDIO_INPUT_PRESET_UNPROCESSED);
	}

	AAudioStreamBuilder_setDataCallback(builder, &microphone_data_cb, this);
	AAudioStreamBuilder_setErrorCallback(builder, &microphone_error_cb, this);

	aaudio_result_t result = AAudioStreamBuilder_openStream(builder, &microphone);
	if (result != AAUDIO_OK)
		spdlog::error("Cannot create input stream: {}", AAudio_convertResultToText(result));
	else
		// Log the ACTUAL opened format/channels: microphone_data_cb handles
		// FLOAT/I16/I32 and downmixes to mono S16 by taking the first channel.
		spdlog::info("Microphone opened: {}ch@{}Hz format={} (requested FLOAT; downmix to mono S16, take ch0)",
		             AAudioStream_getChannelCount(microphone), AAudioStream_getSampleRate(microphone),
		             (int)AAudioStream_getFormat(microphone));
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
	{
		build_microphone(builder, desc.microphone->sample_rate, desc.microphone->num_channels);
		// Dedicated thread that drains the mic ring and does the network sends,
		// so the AAudio capture callback never blocks on I/O.
		mic_sender = std::thread([this] { mic_sender_loop(); });
	}

	if (desc.speaker)
		build_speaker(builder, desc.speaker->sample_rate, desc.speaker->num_channels);

	AAudioStreamBuilder_delete(builder);
}

wivrn::android::audio::~audio()
{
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
