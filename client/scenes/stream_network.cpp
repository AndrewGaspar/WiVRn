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

#include "stream.h"

#ifdef __ANDROID__
#include "android/hypxr_recorder_control.h"
#include "application.h"
#include "xr/instance.h"
#include <ctime>
#endif

#include "utils/named_thread.h"

#include <spdlog/spdlog.h>
#include <uni_algo/case.h>

void scenes::stream::process_packets()
{
#ifdef __ANDROID__
	application::instance().setup_jni();
#endif
	while (state_ != state::shutdown)
	{
		try
		{
			network_session->poll(*this, std::chrono::milliseconds(500));
		}
		catch (std::exception & e)
		{
			spdlog::info("Exception in network thread, exiting: {}", e.what());
			exit();
		}
	}
}

void scenes::stream::operator()(to_headset::server_message && message)
{
	switch (message.kind)
	{
		case to_headset::server_message::kind::toast:
		case to_headset::server_message::kind::toast_urgent: {
			auto toast = gui_toast.lock();
			toast->emplace(message.msg, message.kind == to_headset::server_message::kind::toast_urgent);

			gui_status_last_change = instance.now();
			break;
		}

		case to_headset::server_message::kind::error: {
			auto queue = stream_error_queue.lock();
			queue->emplace(std::move(message.msg));

			break;
		}
	}
}

void scenes::stream::operator()(to_headset::video_stream_data_shard && shard)
{
	std::shared_lock lock(decoder_mutex);
	uint8_t idx = shard.stream_item_idx;
	if (idx >= decoders.size())
	{
		// We don't know (yet?) about this stream, ignore packet
		return;
	}
	decoders[idx].decoder->push_shard(std::move(shard));
}

void scenes::stream::operator()(to_headset::feature_control && control)
{
	switch (control.f)
	{
		case wivrn::to_headset::feature_control::hid_input:
			hid_forwarding = control.state;
			return;
		case wivrn::to_headset::feature_control::microphone:
			if (audio_handle)
				audio_handle->set_mic_state(control.state);
			return;
	}
}
void scenes::stream::operator()(to_headset::audio_stream_description && desc)
{
	audio_handle.emplace(desc, *network_session, instance);
}

void scenes::stream::operator()(to_headset::video_stream_description && desc)
{
	setup(desc);

	if (not tracking_thread)
	{
		tracking_thread = utils::named_thread("tracking_thread", &stream::tracking, this);
	}
}

void scenes::stream::operator()(to_headset::refresh_rate_change && rate)
{
	spdlog::info("refresh rate change request: {}", rate.hz);
	session.set_refresh_rate(rate.hz);
	std::shared_lock lock(decoder_mutex);
	if (video_stream_description)
		video_stream_description->refresh_rate = rate.hz;
}

void scenes::stream::operator()(to_headset::stream_tab_change && tab)
{
	next_gui_status = tab.tab;
}

void scenes::stream::operator()(to_headset::timesync_query && query)
{
	network_session->send_stream(from_headset::timesync_response{
	        .query = query.query,
	        .response = instance.now(),
	});
}

void scenes::stream::operator()(audio_data && data)
{
	if (audio_handle)
		(*audio_handle)(std::move(data));
}

void scenes::stream::send_feedback(const wivrn::from_headset::feedback & feedback)
{
	try
	{
		network_session->send_control(wivrn::from_headset::feedback{feedback});
	}
	catch (std::exception & e)
	{
		spdlog::warn("Exception while sending feedback packet: {}", e.what());
	}
}

void scenes::stream::operator()(to_headset::application_list && l)
{
	apps(std::move(l));
}

void scenes::stream::operator()(to_headset::application_icon && icon)
{
	apps(std::move(icon));
}

void scenes::stream::operator()(to_headset::running_applications && apps)
{
	*running_applications.lock() = std::move(apps);
}

#ifdef __ANDROID__
namespace
{
// The three clocks a take has to reconcile, read as close together as three
// calls allow. XrTime is what every packet this client streams is stamped with;
// Camera2 reports its sensor timestamps on CLOCK_MONOTONIC or CLOCK_BOOTTIME
// depending on what SENSOR_INFO_TIMESTAMP_SOURCE says, and Horizon OS does not
// document which. Sampling all three here is what lets the take convert either
// answer instead of guessing one.
//
// It happens on the network thread, on the way to the take, so the immersive
// frame loop is not involved at any point.
void sample_clocks(xr::instance & instance, wivrn::recorder_device_take_request & take)
{
	timespec monotonic{};
	timespec boottime{};
	clock_gettime(CLOCK_MONOTONIC, &monotonic);
	const XrTime now = instance.now();
	clock_gettime(CLOCK_BOOTTIME, &boottime);

	take.xr_time_ns = int64_t(now);
	take.monotonic_ns = int64_t(monotonic.tv_sec) * 1'000'000'000 + monotonic.tv_nsec;
	take.boottime_ns = int64_t(boottime.tv_sec) * 1'000'000'000 + boottime.tv_nsec;
}
} // namespace
#endif

void scenes::stream::operator()(to_headset::recorder_control && control)
{
	const bool is_take = control.command == recorder_command_kind::take_start or
	                     control.command == recorder_command_kind::take_stop or
	                     control.command == recorder_command_kind::take_status;
#ifdef __ANDROID__
	if (is_take)
	{
		sample_clocks(instance, control.take);
		network_session->send_control(hypxr_recorder_control::device_take(control.request_id, control.command, control.take));
		return;
	}
	network_session->send_control(hypxr_recorder_control::command(control.request_id, control.command, control.capture));
#else
	network_session->send_control(from_headset::recorder_status{
	        .request_id = control.request_id,
	        .result = recorder_result::unsupported,
	        .state = recorder_state::unavailable,
	        .detail = is_take ? "device takes are only available on Android"
	                          : "recorder control is only available on Android",
	});
#endif
}

void scenes::stream::operator()(to_headset::recorder_list && request)
{
	if (not recorder_transfer)
	{
		network_session->send_control(from_headset::recorder_listing{
		        .request_id = request.request_id,
		        .result = recorder_result::unsupported,
		        .detail = "recorder control is not available on this client",
		});
		return;
	}

	recorder_transfer->list(request.request_id);
}

void scenes::stream::operator()(to_headset::recorder_pull && request)
{
	if (not recorder_transfer)
	{
		network_session->send_control(from_headset::recorder_transfer_end{
		        .request_id = request.request_id,
		        .result = recorder_result::unsupported,
		        .detail = "recorder control is not available on this client",
		});
		return;
	}

	recorder_transfer->pull(request);
}

void scenes::stream::operator()(to_headset::recorder_pull_cancel && request)
{
	if (recorder_transfer)
		recorder_transfer->cancel(request.request_id);
}

void scenes::stream::start_application(std::string appid)
{
	network_session->send_control(wivrn::from_headset::start_app{
	        .app_id = std::move(appid),
	});
}
