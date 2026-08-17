/*
 * WiVRn VR streaming
 * Copyright (C) 2024  Patrick Nicolas <patricknicolas@laposte.net>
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

#include "audio_pipewire.h"

#include "driver/hypxr_take.h"
#include "driver/wivrn_session.h"
#include "os/os_time.h"
#include "util/u_logging.h"
#include "utils/ring_buffer.h"
#include <magic_enum.hpp>
#include <memory>
#include <pipewire/pipewire.h>
#include <spa/param/audio/format-utils.h>

namespace wivrn
{

namespace
{
struct deleter
{
	void operator()(pw_main_loop * loop)
	{
		pw_main_loop_destroy(loop);
	}
	void operator()(pw_stream * stream)
	{
		pw_stream_destroy(stream);
	}
};

struct pipewire_device : public audio_device
{
	to_headset::audio_stream_description desc;
	wivrn_session & session;

	std::unique_ptr<pw_main_loop, deleter> pw_loop;

	std::unique_ptr<pw_stream, deleter> speaker;
	pw_stream_events speaker_events{
	        .version = PW_VERSION_STREAM_EVENTS,
	        .process = &pipewire_device::speaker_process,
	};

	utils::ring_buffer<audio_data, 100> mic_samples;
	std::atomic<size_t> mic_buffer_size_bytes;
	audio_data mic_current;
	// Jitter buffer state: the mic is fed by ~5ms packets arriving over a
	// (TCP) network link whose arrival timing jitters, while the PipeWire
	// source node is drained at a fixed ~5ms quantum. Without a target fill
	// level the buffer parks at empty and underruns on every timing hiccup,
	// producing choppy/robotic audio (see WiVRn issues #229, #1012). We hold
	// a low-water mark: after an underrun we (re)accumulate mic_prebuffer_bytes
	// of audio before resuming playback, and while starved we emit silence
	// instead of short/empty chunks so the graph clock stays stable.
	bool mic_prebuffering = true;

	// --- temporary mic-path instrumentation (1 Hz logs, remove after diagnosis) ---
	// producer side (network thread)
	uint64_t in_pkts = 0, in_bytes = 0, in_gaps = 0;
	uint64_t in_zero_samples = 0, in_total_samples = 0; // silence present in RECEIVED audio (client-origin)
	int64_t in_gap_sum_ns = 0;
	XrTime in_first_ts = 0, in_last_ts = 0;
	size_t in_last_bytes = 0, in_pkt_min = SIZE_MAX, in_pkt_max = 0;
	int64_t in_log_t = 0;
	// consumer side (pipewire thread)
	uint64_t out_cycles = 0, out_real_bytes = 0, out_pad_bytes = 0, out_gate_bytes = 0, out_disc_bytes = 0, out_underruns = 0;
	size_t out_ring_min = SIZE_MAX, out_ring_max = 0, out_req_min = SIZE_MAX, out_req_max = 0, out_maxsize = 0;
	int64_t out_log_t = 0;
	// --- end instrumentation ---
	std::unique_ptr<pw_stream, deleter> microphone;
	std::atomic<std::underlying_type_t<pw_stream_state>> mic_state{PW_STREAM_STATE_UNCONNECTED};
	pw_stream_events mic_events{
	        .version = PW_VERSION_STREAM_EVENTS,
	        .state_changed = &pipewire_device::mic_state_changed,
	        .process = &pipewire_device::mic_process,
	};
	std::jthread thread;

	to_headset::audio_stream_description description() const override
	{
		return desc;
	};

	static void speaker_process(void * self_v);
	static void mic_process(void * self_v);
	static void mic_state_changed(void * self_v, pw_stream_state old, pw_stream_state state, const char * error);
	void mic_instrumentation_log();

	void process_mic_data(wivrn::audio_data &&) override;
	void pause() override;
	void resume() override;

	~pipewire_device()
	{
		pw_main_loop_quit(pw_loop.get());
	};

	pipewire_device(
	        const std::string & source_name,
	        const std::string & source_description,
	        const std::string & sink_name,
	        const std::string & sink_description,
	        const wivrn::from_headset::headset_info_packet & info,
	        wivrn::wivrn_session & session) :
	        session(session)
	{
		int argc = 0;
		pw_init(&argc, nullptr);

		pw_loop.reset(pw_main_loop_new(nullptr));
		if (info.speaker)
		{
			desc.speaker = {
			        .num_channels = info.speaker->num_channels,
			        .sample_rate = info.speaker->sample_rate,
			};

			// Calculate quantum size: 5ms buffer for low latency while maintaining stability
			// Smaller buffers (<5ms) risk underruns, larger ones (>10ms) add perceptible latency
			uint32_t quantum_size = (desc.speaker->sample_rate * 5) / 1000;
			uint32_t frame_size = desc.speaker->num_channels * sizeof(int16_t);

			std::string rate_str = std::format("1/{}", desc.speaker->sample_rate);
			std::string latency_str = std::format("{}/{}", quantum_size, desc.speaker->sample_rate);

			speaker.reset(pw_stream_new_simple(
			        pw_main_loop_get_loop(pw_loop.get()),
			        sink_name.c_str(),
			        pw_properties_new(
			                PW_KEY_NODE_NAME,
			                sink_name.c_str(),
			                PW_KEY_NODE_DESCRIPTION,
			                sink_description.c_str(),
			                PW_KEY_MEDIA_TYPE,
			                "Audio",
			                PW_KEY_MEDIA_CATEGORY,
			                "Capture",
			                PW_KEY_MEDIA_CLASS,
			                "Audio/Sink",
			                PW_KEY_MEDIA_ROLE,
			                "Game",
			                // Set stream rate to match client, preventing PipeWire from doing
			                // unnecessary resampling which degrades audio quality
			                PW_KEY_NODE_RATE,
			                rate_str.c_str(),
			                // Declare target latency to help PipeWire optimize buffering
			                PW_KEY_NODE_LATENCY,
			                latency_str.c_str(),
			                NULL),
			        &speaker_events,
			        this));

			std::vector<uint8_t> buffer(1024);
			spa_pod_builder b = SPA_POD_BUILDER_INIT(buffer.data(), uint32_t(buffer.size()));

			spa_audio_info_raw audio_info{
			        .format = SPA_AUDIO_FORMAT_S16,
			        .rate = desc.speaker->sample_rate,
			        .channels = desc.speaker->num_channels,
			};

			switch (audio_info.channels)
			{
				case 1:
					audio_info.position[0] = SPA_AUDIO_CHANNEL_MONO;
					break;
				case 2:
					audio_info.position[0] = SPA_AUDIO_CHANNEL_FL;
					audio_info.position[1] = SPA_AUDIO_CHANNEL_FR;
					break;
				default:
					U_LOG_W("No known audio mapping for %d channels speaker", audio_info.channels);
			}

			const spa_pod * params[1];
			params[0] = spa_format_audio_raw_build(&b, SPA_PARAM_EnumFormat, &audio_info);

			// Stream flags:
			// - DRIVER: makes this node the graph clock master, preventing sync drift in the audio chain
			if (pw_stream_connect(
			            speaker.get(),
			            PW_DIRECTION_INPUT,
			            PW_ID_ANY,
			            pw_stream_flags(PW_STREAM_FLAG_AUTOCONNECT | PW_STREAM_FLAG_MAP_BUFFERS | PW_STREAM_FLAG_RT_PROCESS),
			            params,
			            1) < 0)
				throw std::runtime_error("failed to connect speaker stream");
			U_LOG_I("pipewire speaker stream created (quantum: %u frames, %.2f ms)", quantum_size, (quantum_size * 1000.0) / desc.speaker->sample_rate);
		}

		if (info.microphone)
		{
			desc.microphone = {
			        .num_channels = info.microphone->num_channels,
			        .sample_rate = info.microphone->sample_rate,
			};

			// Calculate quantum size: 5ms buffer for low latency while maintaining stability
			// Smaller buffers (<5ms) risk underruns, larger ones (>10ms) add perceptible latency
			uint32_t quantum_size = (desc.microphone->sample_rate * 5) / 1000;
			uint32_t frame_size = desc.microphone->num_channels * sizeof(int16_t);

			std::string rate_str = std::format("1/{}", desc.microphone->sample_rate);
			std::string latency_str = std::format("{}/{}", quantum_size, desc.microphone->sample_rate);

			microphone.reset(pw_stream_new_simple(
			        pw_main_loop_get_loop(pw_loop.get()),
			        source_name.c_str(),
			        pw_properties_new(
			                PW_KEY_NODE_NAME,
			                source_name.c_str(),
			                PW_KEY_NODE_DESCRIPTION,
			                source_description.c_str(),
			                PW_KEY_MEDIA_TYPE,
			                "Audio",
			                PW_KEY_MEDIA_CATEGORY,
			                "Playback",
			                PW_KEY_MEDIA_CLASS,
			                "Audio/Source",
			                PW_KEY_MEDIA_ROLE,
			                "Game",
			                // Set stream rate to match client, preventing PipeWire from doing
			                // unnecessary resampling which degrades audio quality
			                PW_KEY_NODE_RATE,
			                rate_str.c_str(),
			                // Declare target latency to help PipeWire optimize buffering
			                PW_KEY_NODE_LATENCY,
			                latency_str.c_str(),
			                NULL),
			        &mic_events,
			        this));
			std::vector<uint8_t> buffer(1024);
			spa_pod_builder b = SPA_POD_BUILDER_INIT(buffer.data(), uint32_t(buffer.size()));

			spa_audio_info_raw audio_info{
			        .format = SPA_AUDIO_FORMAT_S16,
			        .rate = desc.microphone->sample_rate,
			        .channels = desc.microphone->num_channels,
			};

			switch (audio_info.channels)
			{
				case 1:
					audio_info.position[0] = SPA_AUDIO_CHANNEL_MONO;
					break;
				case 2:
					audio_info.position[0] = SPA_AUDIO_CHANNEL_FL;
					audio_info.position[1] = SPA_AUDIO_CHANNEL_FR;
					break;
				default:
					U_LOG_W("No known audio mapping for %d channels microphone", audio_info.channels);
			}

			const spa_pod * params[1];
			params[0] = spa_format_audio_raw_build(&b, SPA_PARAM_EnumFormat, &audio_info);

			if (pw_stream_connect(
			            microphone.get(),
			            PW_DIRECTION_OUTPUT,
			            PW_ID_ANY,
			            pw_stream_flags(PW_STREAM_FLAG_AUTOCONNECT | PW_STREAM_FLAG_MAP_BUFFERS),
			            params,
			            1) < 0)
				throw std::runtime_error("failed to connect microphone stream");
			U_LOG_I("pipewire microphone stream created (quantum: %u frames, %.2f ms)", quantum_size, (quantum_size * 1000.0) / desc.microphone->sample_rate);
		}

		if (desc.speaker or desc.microphone)
			thread = std::jthread(
			        [this](std::stop_token) {
				pw_main_loop_run(pw_loop.get());
				speaker.reset();
				microphone.reset();
				; });
	}
};
} // namespace

void pipewire_device::mic_process(void * self_v)
{
	// std::cerr << "mic_process" << std::endl;
	auto self = (pipewire_device *)self_v;
	auto buffer = pw_stream_dequeue_buffer(self->microphone.get());
	if (not buffer)
	{
		U_LOG_W("Out of buffers: %s", strerror(errno));
		return;
	}

	const auto & data = buffer->buffer->datas[0];
	uint8_t * data_ptr = (uint8_t *)data.data;
	if (not data.data)
	{
		pw_stream_queue_buffer(self->microphone.get(), buffer);
		return;
	}

	const size_t frame_size = self->desc.microphone->num_channels * sizeof(int16_t);

	// Use consistent buffer size based on stream quantum
#if PW_CHECK_VERSION(0, 3, 49)
	size_t num_frames = buffer->requested;
#else
	size_t num_frames = 0;
#endif
	if (num_frames == 0)
	{
		uint32_t quantum_size = (self->desc.microphone->sample_rate * 5) / 1000;
		num_frames = quantum_size;
	}
	// never write past the buffer, whatever `requested` says
	num_frames = std::min<size_t>(num_frames, data.maxsize / frame_size);
	data.chunk->offset = 0;
	data.chunk->size = 0;
	data.chunk->stride = frame_size;

	// instrumentation (pw thread only)
	self->out_cycles++;
	self->out_req_min = std::min(self->out_req_min, num_frames);
	self->out_req_max = std::max(self->out_req_max, num_frames);
	self->out_maxsize = data.maxsize;
	{
		size_t occ = self->mic_buffer_size_bytes;
		self->out_ring_min = std::min(self->out_ring_min, occ);
		self->out_ring_max = std::max(self->out_ring_max, occ);
	}

	// Low-water mark: minimum audio (in bytes) we want buffered before we
	// start/resume draining. 40 ms absorbs the network arrival jitter of the
	// ~5 ms mic packets. This sits below the 80 ms discard high-water mark
	// below, so in steady state the buffer rides between 40 and 80 ms.
	const size_t mic_prebuffer_bytes = frame_size * self->desc.microphone->sample_rate * 0.04;

	// While (re)filling the jitter buffer, output silence rather than a short
	// chunk: this keeps the source node producing a full quantum every cycle
	// (stable clock) and turns an underrun into an inaudible silence gap
	// instead of a truncated/garbage buffer.
	if (self->mic_prebuffering)
	{
		if (self->mic_buffer_size_bytes >= mic_prebuffer_bytes)
			self->mic_prebuffering = false;
		else
		{
			memset(data_ptr, 0, num_frames * frame_size);
			data.chunk->size = num_frames * frame_size;
			self->out_gate_bytes += num_frames * frame_size;
			pw_stream_queue_buffer(self->microphone.get(), buffer);
			self->mic_instrumentation_log();
			return;
		}
	}

	while (num_frames != 0)
	{
		// remaining bytes in existing buffer
		auto & current = self->mic_current;
		ptrdiff_t tmp_remain = current.payload.size_bytes();
		// limit to requested frames
		tmp_remain = std::min<ptrdiff_t>(tmp_remain, num_frames * frame_size);
		if (tmp_remain)
		{
			memcpy(data_ptr, current.payload.data(), tmp_remain);
			current.payload = current.payload.subspan(tmp_remain);
			data_ptr += tmp_remain;
			data.chunk->size += tmp_remain;
			num_frames -= tmp_remain / frame_size;
			self->mic_buffer_size_bytes -= tmp_remain;
			self->out_real_bytes += tmp_remain;
		}
		else
		{
			auto tmp = self->mic_samples.read();
			if (not tmp)
			{
				// Underrun: pad the rest of the quantum with silence and
				// re-enter prebuffering so we rebuild the cushion before
				// resuming, instead of emitting a short chunk.
				memset(data_ptr, 0, num_frames * frame_size);
				data.chunk->size += num_frames * frame_size;
				self->out_pad_bytes += num_frames * frame_size;
				self->out_underruns++;
				self->mic_prebuffering = true;
				break;
			}
			self->mic_current = std::move(*tmp);
		}
	}
	pw_stream_queue_buffer(self->microphone.get(), buffer);

	// discard excess data, so we don't accumulate latency
	size_t target_buffer_size = frame_size * self->desc.microphone->sample_rate * 0.08;
	while (self->mic_buffer_size_bytes > target_buffer_size and self->mic_samples.size() > 1)
	{
		auto tmp = self->mic_samples.read();
		if (not tmp)
			break;
		self->mic_buffer_size_bytes -= tmp->payload.size_bytes();
		self->out_disc_bytes += tmp->payload.size_bytes();
		U_LOG_D("Audio sync: discard %zd bytes", tmp->payload.size_bytes());
	}
	self->mic_instrumentation_log();
}

void pipewire_device::mic_instrumentation_log()
{
	int64_t now = os_monotonic_get_ns();
	if (out_log_t == 0)
		out_log_t = now;
	if (now - out_log_t < 1'000'000'000)
		return;
	double dt = (now - out_log_t) * 1e-9;
	// NOTE: logged at WARN level on purpose: the WiVRn/Monado global u_log level
	// defaults to U_LOGGING_WARN (XRT_LOG unset), so U_LOG_I would be filtered
	// out of the journal. This is temporary diagnostics; remove with the counters.
	U_LOG_W("[mic-diag] out: %.2fs cycles=%zu req=[%zu..%zu]fr maxsize=%zu real=%zuB/s pad=%zuB/s gate=%zuB/s disc=%zuB/s underruns=%zu ring=[%zu..%zu]B",
	        dt,
	        (size_t)out_cycles,
	        out_req_min == SIZE_MAX ? 0 : out_req_min,
	        out_req_max,
	        out_maxsize,
	        (size_t)(out_real_bytes / dt),
	        (size_t)(out_pad_bytes / dt),
	        (size_t)(out_gate_bytes / dt),
	        (size_t)(out_disc_bytes / dt),
	        (size_t)out_underruns,
	        out_ring_min == SIZE_MAX ? 0 : out_ring_min,
	        out_ring_max);
	out_cycles = out_real_bytes = out_pad_bytes = out_gate_bytes = out_disc_bytes = out_underruns = 0;
	out_ring_min = SIZE_MAX;
	out_ring_max = 0;
	out_req_min = SIZE_MAX;
	out_req_max = 0;
	out_log_t = now;
}

void pipewire_device::mic_state_changed(void * self_v, pw_stream_state old, pw_stream_state state, const char * error)
{
	auto self = (pipewire_device *)self_v;
	self->mic_state = state;
	if (error)
		U_LOG_I("Microphone state changed from %s to %s (error: %s)", magic_enum::enum_name(old).data(), magic_enum::enum_name(state).data(), error);
	else
		U_LOG_I("Microphone state changed from %s to %s", magic_enum::enum_name(old).data(), magic_enum::enum_name(state).data());
	switch (state)
	{
		case PW_STREAM_STATE_ERROR:
			U_LOG_W("Error on microphone stream: %s", error);
			return;
		case PW_STREAM_STATE_UNCONNECTED:
		case PW_STREAM_STATE_CONNECTING:
		case PW_STREAM_STATE_PAUSED:
			try
			{
				self->session.send_control(to_headset::feature_control{to_headset::feature_control::microphone, false});
			}
			catch (std::exception & e)
			{
				U_LOG_W("failed to update microphone state: %s", e.what());
			}
			return;
		case PW_STREAM_STATE_STREAMING:
			try
			{
				self->session.send_control(to_headset::feature_control{to_headset::feature_control::microphone, true});
			}
			catch (std::exception & e)
			{
				U_LOG_W("failed to update microphone state: %s", e.what());
			}
			return;
	}
}

void pipewire_device::speaker_process(void * self_v)
{
	auto self = (pipewire_device *)self_v;
	auto buffer = pw_stream_dequeue_buffer(self->speaker.get());
	if (not buffer)
	{
		U_LOG_W("Out of buffers: %s", strerror(errno));
		return;
	}

	const auto & data = buffer->buffer->datas[0];
	if (not data.data)
		return;

	const int64_t now_ns = os_monotonic_get_ns();

	// The take's copy of the application audio is taken here, before the
	// packet exists: this is the last place the host has the pristine PCM it
	// is about to hand to the network. The tee never waits -- a take it
	// cannot get into right now counts a hole rather than delaying the audio
	// the wearer is hearing.
	if (hypxr_take::active()) [[unlikely]]
		hypxr_take::push_audio(
		        (const uint8_t *)data.data + data.chunk->offset,
		        data.chunk->size,
		        self->desc.speaker->sample_rate,
		        self->desc.speaker->num_channels,
		        now_ns);

	try
	{
		self->session.send_control(audio_data{
		        .timestamp = self->session.get_offset().to_headset(now_ns),
		        .payload = std::span(
		                (uint8_t *)data.data + data.chunk->offset,
		                data.chunk->size),
		});
	}
	catch (std::exception & e)
	{
		U_LOG_D("Failed to send audio data: %s", e.what());
	}
	pw_stream_queue_buffer(self->speaker.get(), buffer);
}

void pipewire_device::process_mic_data(wivrn::audio_data && sample)
{
	auto size = sample.payload.size_bytes();

	// instrumentation (network thread only): is the CLIENT capture continuous?
	// Compare each packet's timestamp advance to the audio duration of the
	// previous packet. Contiguous capture => gap ~= 0; client-side sample loss
	// (AAudio overrun / rate mismatch) => positive gaps.
	if (desc.microphone)
	{
		const size_t frame_size = desc.microphone->num_channels * sizeof(int16_t);
		if (in_last_ts != 0)
		{
			int64_t expected_ns = int64_t(in_last_bytes) * 1'000'000'000 / (int64_t(frame_size) * desc.microphone->sample_rate);
			int64_t gap = (sample.timestamp - in_last_ts) - expected_ns;
			if (gap > 2'000'000 or gap < -2'000'000) // |gap| > 2ms
			{
				in_gaps++;
				in_gap_sum_ns += gap;
			}
		}
		if (in_first_ts == 0)
			in_first_ts = sample.timestamp;
		in_last_ts = sample.timestamp;
		in_last_bytes = size;
		in_pkts++;
		in_bytes += size;
		in_pkt_min = std::min(in_pkt_min, size);
		in_pkt_max = std::max(in_pkt_max, size);

		// DECISIVE metric: how much of the RECEIVED audio is already exact zero?
		// High here  => the silence originates client-side (AAudio delivering
		//               silence, or a client capture/downmix bug) - NOT the server.
		// Low here but high pad on the out side => the server buffer manufactures
		//               the silence (jitter/prebuffer over-padding).
		{
			const int16_t * s = reinterpret_cast<const int16_t *>(sample.payload.data());
			size_t nsamp = sample.payload.size_bytes() / sizeof(int16_t);
			for (size_t i = 0; i < nsamp; ++i)
				if (s[i] == 0)
					in_zero_samples++;
			in_total_samples += nsamp;
		}

		int64_t now = os_monotonic_get_ns();
		if (in_log_t == 0)
			in_log_t = now;
		if (now - in_log_t >= 1'000'000'000)
		{
			double dt = (now - in_log_t) * 1e-9;
			double ts_span_ms = (in_last_ts - in_first_ts) * 1e-6;
			// WARN level on purpose (default global u_log level is WARN; INFO is filtered)
			U_LOG_W("[mic-diag] in: %.2fs pkts=%zu bytes=%zuB/s pkt=[%zu..%zu]B ts_span=%.0fms gaps>2ms=%zu gap_sum=%.1fms recv-zero=%.0f%%",
			        dt,
			        (size_t)in_pkts,
			        (size_t)(in_bytes / dt),
			        in_pkt_min == SIZE_MAX ? 0 : in_pkt_min,
			        in_pkt_max,
			        ts_span_ms,
			        (size_t)in_gaps,
			        in_gap_sum_ns * 1e-6,
			        in_total_samples ? 100.0 * in_zero_samples / in_total_samples : 0.0);
			in_pkts = in_bytes = in_gaps = 0;
			in_zero_samples = in_total_samples = 0;
			in_gap_sum_ns = 0;
			in_first_ts = 0;
			in_pkt_min = SIZE_MAX;
			in_pkt_max = 0;
			in_log_t = now;
		}
	}

	if (mic_samples.write(std::move(sample)))
		mic_buffer_size_bytes += size;
}

void pipewire_device::pause()
{
}

void pipewire_device::resume()
{
	session.send_control(description());
	session.send_control(to_headset::feature_control{to_headset::feature_control::microphone, mic_state == PW_STREAM_STATE_STREAMING});
}

std::unique_ptr<audio_device> create_pipewire_handle(
        const std::string & source_name,
        const std::string & source_description,
        const std::string & sink_name,
        const std::string & sink_description,
        const wivrn::from_headset::headset_info_packet & info,
        wivrn_session & session)
{
	try
	{
		return std::make_unique<pipewire_device>(
		        source_name, source_description, sink_name, sink_description, info, session);
	}
	catch (std::exception & e)
	{
		U_LOG_I("Pipewire backend creation failed: %s", e.what());
		return nullptr;
	}
}
} // namespace wivrn
