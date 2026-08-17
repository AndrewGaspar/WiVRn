/*
 * WiVRn VR streaming
 * Copyright (C) 2022  Guillaume Meunier <guillaume.meunier@centraliens.net>
 * Copyright (C) 2022  Patrick Nicolas <patricknicolas@laposte.net>
 * Copyright (C) 2025  Sapphire <imsapphire0@gmail.com>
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

#include "wivrn_session.h"

#include "accept_connection.h"
#include "application.h"
#include "configuration.h"
#include "driver/app_pacer.h"
#include "fov_watch.h"
#include "server/ipc_server.h"
#include "utils/load_icon.h"
#include "utils/method.h"
#include "utils/scoped_lock.h"

#include "audio/audio_setup.h"
#include "wivrn_android_face_tracker.h"
#include "wivrn_config.h"
#include "wivrn_eye_tracker.h"
#include "wivrn_fb_face2_tracker.h"
#include "wivrn_generic_tracker.h"
#include "wivrn_htc_face_tracker.h"
#include "wivrn_ipc.h"
#include "wivrn_packets.h"
#include "xr/to_string.h"
#include "xrt_cast.h"

#include "b_hand_tracker.h"
#include "b_system.h"
#include "math/m_api.h"
#include "target_builder_helpers.h"
#include "util/u_logging.h"
#include "xrt/xrt_defines.h"
#include "xrt/xrt_device.h"
#include "xrt/xrt_session.h"
#include "xrt/xrt_space.h"

#include "hypxr_recording_name.h"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <fcntl.h>
#include <magic_enum.hpp>
#include <multi/comp_multi_interface.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <stdexcept>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>
#include <utility>
#include <vulkan/vulkan.h>

#if WIVRN_FEATURE_STEAMVR_LIGHTHOUSE
#include "steamvr_lh_interface.h"
#endif

#if WIVRN_FEATURE_SOLARXR
#include "solarxr_interface.h"
#endif

namespace wivrn
{

static bool has_valid_head_pose(const from_headset::tracking & tracking)
{
	const auto head = std::ranges::find(tracking.device_poses, device_id::HEAD, &from_headset::tracking::pose::device);
	if (head == tracking.device_poses.end())
		return false;

	constexpr uint8_t required = from_headset::tracking::orientation_valid | from_headset::tracking::position_valid;
	return (head->flags & required) == required;
}

bool is_forced_extension(const char * ext_name)
{
	const char * val = std::getenv("WIVRN_FORCE_EXTENSIONS");
	if (not val)
		return false;
	return strstr(val, ext_name);
}

wivrn::wivrn_session::wivrn_session(std::unique_ptr<wivrn_connection> connection, b_system & system) :
        xrt_system_devices{
                .get_roles = method_pointer<&wivrn_session::get_roles>,
                .create_hand_tracker = b_hand_tracker_create,
                .feature_inc = method_pointer<&wivrn_session::feature_inc>,
                .feature_dec = method_pointer<&wivrn_session::feature_dec>,
                .destroy = method_pointer<&wivrn_session::destroy>,
        },
        connection(std::move(connection)),
        headset_info(this->connection->info()),
        settings(get_info().settings),
        compositor(*this),
        xrt_system(system),
        control(*this->connection),
        hmd(this, get_info()),
        left_controller(XRT_DEVICE_TOUCH_CONTROLLER, 0, &hmd, this),
        right_controller(XRT_DEVICE_TOUCH_CONTROLLER, 1, &hmd, this),
        left_hand_interaction(XRT_DEVICE_EXT_HAND_INTERACTION, 0, &hmd, this),
        right_hand_interaction(XRT_DEVICE_EXT_HAND_INTERACTION, 1, &hmd, this)
{
	try
	{
		audio_handle = audio_device::create(
		        "wivrn.source",
		        "WiVRn(microphone)",
		        "wivrn.sink",
		        "WiVRn",
		        get_info(),
		        *this);
	}
	catch (const std::exception & e)
	{
		U_LOG_E("Failed to register audio device: %s", e.what());
		throw;
	}

	static_roles.head = static_xdevs[static_xdev_count++] = &hmd;

	if (hmd.supported.face_tracking)
		static_roles.face = &hmd;

	roles.left = left_controller_index = static_xdev_count++;
	static_roles.hand_tracking.unobstructed.left = static_xdevs[left_controller_index] = &left_controller;
	static_xdevs[left_hand_interaction_index = static_xdev_count++] = &left_hand_interaction;

	roles.right = right_controller_index = static_xdev_count++;
	static_roles.hand_tracking.unobstructed.right = static_xdevs[right_controller_index] = &right_controller;
	static_xdevs[right_hand_interaction_index = static_xdev_count++] = &right_hand_interaction;

#if WIVRN_FEATURE_STEAMVR_LIGHTHOUSE
	auto use_steamvr_lh = configuration().use_steamvr_lh || std::getenv("WIVRN_USE_STEAMVR_LH");
	xrt_system_devices * lhdevs = NULL;

	if (use_steamvr_lh)
	{
		U_LOG_W("=====================");
		U_LOG_W("Disregard lighthousedb / chaperone related error messages from the lighthouse driver. These are irrelevant in case of WiVRn.");
		U_LOG_W("If getting a SIGSEGV right after this, you are likely using an unsupported SteamVR version!");
		U_LOG_W("=====================");
		if (steamvr_lh_create_devices(nullptr, &lhdevs) == XRT_SUCCESS)
		{
			for (int i = 0; i < lhdevs->static_xdev_count; i++)
			{
				auto lhdev = lhdevs->static_xdevs[i];
				switch (lhdev->device_type)
				{
					case XRT_DEVICE_TYPE_LEFT_HAND_CONTROLLER:
						roles.left = static_xdev_count;
						static_roles.hand_tracking.unobstructed.left = nullptr;
						static_roles.hand_tracking.conforming.left = lhdev;
						break;
					case XRT_DEVICE_TYPE_RIGHT_HAND_CONTROLLER:
						roles.right = static_xdev_count;
						static_roles.hand_tracking.unobstructed.right = nullptr;
						static_roles.hand_tracking.conforming.right = lhdev;
						break;
					case XRT_DEVICE_TYPE_ANY_HAND_CONTROLLER:
						if (roles.left == left_controller_index)
						{
							roles.left = static_xdev_count;
							static_roles.hand_tracking.unobstructed.left = nullptr;
							static_roles.hand_tracking.conforming.left = lhdev;
						}
						else if (roles.right == right_controller_index)
						{
							roles.right = static_xdev_count;
							static_roles.hand_tracking.unobstructed.right = nullptr;
							static_roles.hand_tracking.conforming.right = lhdev;
						}
						break;
					default:
						break;
				}
				static_xdevs[static_xdev_count++] = lhdev;
			}
		}
	}
#endif
	if (get_info().eye_gaze || is_forced_extension("EXT_eye_gaze_interaction"))
	{
		// The tracker space needs to be attached to the head pose once the space overseer is created
		static_xdevs[static_xdev_count++] = static_roles.eyes = &eye_tracker.emplace(*this);
	}

	auto face = get_info().face_tracking;
	if (face == from_headset::face_type::android || is_forced_extension("ANDROID_face_tracking"))
		static_xdevs[static_xdev_count++] = static_roles.face = &android_face_tracker.emplace(&hmd, *this);
	else if (face == from_headset::face_type::fb2 || is_forced_extension("FB_face_tracking2"))
		static_xdevs[static_xdev_count++] = static_roles.face = &fb_face2_tracker.emplace(&hmd, *this);
	else if (face == wivrn::from_headset::face_type::htc || is_forced_extension("HTC_facial_tracking"))
		static_xdevs[static_xdev_count++] = static_roles.face = &htc_face_tracker.emplace(&hmd, *this);

	auto num_generic_trackers = get_info().num_generic_trackers;
	if (num_generic_trackers > 0)
	{
		if (num_generic_trackers > from_headset::body_tracking::max_tracked_poses)
		{
			U_LOG_W("reported generic trackers %d larger than maximum %lu",
			        num_generic_trackers,
			        from_headset::body_tracking::max_tracked_poses);
			num_generic_trackers = from_headset::body_tracking::max_tracked_poses;
		}
		if (num_generic_trackers + static_xdev_count > std::size(static_xdevs))
		{
			U_LOG_W("Too many generic trackers: %d, only %lu will be active",
			        num_generic_trackers,
			        std::size(static_xdevs) - static_xdev_count);
			num_generic_trackers = std::size(static_xdevs) - static_xdev_count;
		}
		U_LOG_I("Creating %d generic trackers", num_generic_trackers);

		for (int i = 0; i < num_generic_trackers; ++i)
			static_xdevs[static_xdev_count++] = &generic_trackers.emplace_back(i, &hmd, *this);
	}

#if WIVRN_FEATURE_SOLARXR
	uint32_t num_devs = solarxr_device_create_xdevs(static_cast<xrt_device>(hmd).tracking_origin, &static_xdevs[static_xdev_count], ARRAY_SIZE(static_xdevs) - static_xdev_count);
	if (num_devs != 0)
	{
		static_roles.body = static_xdevs[static_xdev_count];
		solarxr_device_set_feeder_devices(static_roles.body, static_xdevs, static_xdev_count);
	}
	static_xdev_count += num_devs;
#endif

	if (roles.left >= 0)
		roles.left_profile = static_xdevs[roles.left]->name;
	if (roles.right >= 0)
		roles.right_profile = static_xdevs[roles.right]->name;
	if (roles.gamepad >= 0)
		roles.gamepad_profile = static_xdevs[roles.gamepad]->name;

	if (auto system_name = get_info().system_name; !system_name.empty())
	{
		system_name += " on WiVRn";
		strlcpy(xrt_system.base.properties.name, system_name.c_str(), std::size(xrt_system.base.properties.name));
	}

	if (configuration().hid_forwarding)
	{
		try
		{
			uinput_handler.emplace();
		}
		catch (...)
		{
			U_LOG_W("Could not initialize keyboard & mouse forwarding");
			U_LOG_W("Ensure that the uinput kernel module is loaded and your user is in the input group.");
			wivrn_ipc_socket_monado->send(from_monado::server_error{
			        .where = "Could not initialize keyboard & mouse forwarding",
			        .message = "Ensure that the uinput kernel module is loaded and your user is in the input group.",
			});
		}
	}
}

wivrn_session::~wivrn_session()
{
#if WIVRN_FEATURE_SOLARXR
	solarxr_device_clear_feeder_devices(static_roles.body);
#endif

	for (size_t i = 0; i < ARRAY_SIZE(static_xdevs); i++)
	{
		xrt_device_destroy(&static_xdevs[i]);
	}

	connection->shutdown();
}

xrt_result_t wivrn::wivrn_session::create_session(std::unique_ptr<wivrn_connection> connection,
                                                  b_system & system,
                                                  xrt_system_devices ** out_xsysd,
                                                  xrt_space_overseer ** out_xspovrs,
                                                  xrt_system_compositor ** out_xsysc)
{
	std::unique_ptr<wivrn_session> self;
	try
	{
		self.reset(new wivrn_session(std::move(connection), system));
	}
	catch (std::exception & e)
	{
		U_LOG_E("Error creating WiVRn session: %s", e.what());
		return XRT_ERROR_DEVICE_CREATION_FAILED;
	}

	const auto & info = self->get_info();
	send_to_main(info);

	// Seed the main process with the initial wear state: a headset that has just connected
	// is assumed to be worn, the packets that say otherwise come later.
	self->update_wear_state();

	auto sys_info{self->compositor.sys_info()};
	auto xret = comp_multi_create_system_compositor(&self->compositor.base, &self->app_pacers, &compositor::get_view_config, &sys_info, false, out_xsysc);
	if (xret != XRT_SUCCESS)
	{
		U_LOG_E("Failed to create system compositor: %s", u_str_xrt_result(xret));
		return xret;
	}
	self->system_compositor = *out_xsysc;

	t_builder_create_space_overseer_legacy(
	        &self->xrt_system.broadcast,
	        &self->hmd,
	        self->static_roles.eyes,
	        &self->left_controller,
	        &self->right_controller,
	        nullptr,
	        self->static_xdevs,
	        self->static_xdev_count,
	        false,
	        false,
	        out_xspovrs);
	self->space_overseer = *out_xspovrs;

	if (self->eye_tracker)
	{
		xrt_space * head_space = nullptr;
		auto res = xrt_space_overseer_create_pose_space(self->space_overseer, &self->hmd, XRT_INPUT_GENERIC_HEAD_POSE, &head_space);
		if (res == XRT_SUCCESS)
		{
			res = xrt_space_overseer_attach_device(self->space_overseer, self->static_roles.eyes, head_space);
			xrt_space_reference(&head_space, NULL);
		}
		if (res != XRT_SUCCESS)
		{
			U_LOG_W("failed to initialize eye tracker: %s", u_str_xrt_result(xret));
			self->static_roles.eyes = nullptr;
			self->eye_tracker.reset();
		}
	}

	auto dump_file = std::getenv("WIVRN_DUMP_TIMINGS");
	if (dump_file)
	{
		self->feedback_csv.open(dump_file);
	}

	*out_xsysd = self.release();
	return XRT_SUCCESS;
}

void wivrn_session::start(ipc_server * server)
{
	assert(not net_thread.joinable());
	mnd_ipc_server = server;
	net_thread = std::jthread([this](auto stop_token) { return run_net(stop_token); });
	resume_session();
}

void wivrn_session::stop()
{
	net_thread = std::jthread();
	worker_thread = std::jthread();
}

bool wivrn_session::request_stop()
{
	assert(mnd_ipc_server);
	bool b = net_thread.request_stop();
	worker_thread.request_stop();
	ipc_server_stop(mnd_ipc_server);
	return b;
}

void wivrn_session::pause_session()
{
	assert(mnd_ipc_server);

	// A half-written download must not survive the disconnect: fail it here so
	// the main loop drops its pending request and deletes the partial file.
	abort_recorder_transfer("headset disconnected during the transfer");

	// notify clients about session pause

	update_client_states(false, false);

	if (get_info().user_presence)
		set_presence(false);

	// A paused session displays nothing, whether or not the headset is on a head
	wear_visible = false;
	update_wear_state();

	// pause session components

	worker_thread = std::jthread();
	offset_est.reset();

	if (audio_handle)
		audio_handle->pause();

	// FIXME: pause compositor
}

void wivrn_session::resume_session()
{
	assert(mnd_ipc_server);

	// reset session components and send descriptor packets to headset

	if (audio_handle)
		audio_handle->resume();

	if (uinput_handler)
		send_control(to_headset::feature_control{to_headset::feature_control::hid_input, true});

	{
		float target_fps = default_fps();
		auto current_fps = compositor.get_framerate();

		if (target_fps != current_fps)
		{
			compositor.set_framerate(target_fps);
			push_event(
			        {
			                .display = {
			                        .type = XRT_SESSION_EVENT_DISPLAY_REFRESH_RATE_CHANGE,
			                        .from_display_refresh_rate_hz = current_fps,
			                        .to_display_refresh_rate_hz = target_fps,
			                },
			        });
		}
	}

	compositor.resume();

	if (get_info().user_presence)
		set_presence(true);

	// Start the wear state over, as on a new connection: assume worn, and forget a presence
	// that was reported before the interruption rather than trusting it across it. The
	// client sends its session state when the stream restarts, and a headset that
	// reconnected while sitting on a desk is corrected then.
	wear_presence_reported = false;
	wear_present = true;
	wear_visible = true;
	update_wear_state();

	(*this)(from_headset::get_application_list{
	        .language = get_info().language,
	        .country = get_info().country,
	        .variant = get_info().variant,
	});

	// resume session and notify clients

	worker_thread = std::jthread([this](std::stop_token stop) { return run_worker(stop); });
	update_client_states(true, true);
}

clock_offset wivrn_session::get_offset()
{
	return offset_est.get_offset();
}

bool wivrn_session::connected()
{
	return connection->is_active();
}

float wivrn_session::default_fps()
{
	auto s = settings.lock();
	if (s->preferred_refresh_rate)
		return s->preferred_refresh_rate / s->fps_divider;
	return headset_info.available_refresh_rates.back();
}

void wivrn_session::add_tracking_request(device_id device, int64_t at_ns, int64_t produced_ns, int64_t now)
{
	control.add_request(device, now, at_ns, produced_ns);
}

void wivrn_session::add_tracking_request(device_id device, int64_t at_ns, int64_t produced_ns)
{
	control.add_request(device, os_monotonic_get_ns(), at_ns, produced_ns);
}

void wivrn_session::operator()(from_headset::headset_info_packet &&)
{
	U_LOG_W("unexpected headset info packet, ignoring");
}

void wivrn_session::operator()(const from_headset::settings_changed & settings)
{
	auto locked = this->settings.lock();
	*locked = settings;

	if (settings.bitrate_bps != 0)
		compositor.set_bitrate(settings.bitrate_bps);

	if (settings.preferred_refresh_rate != 0)
		compositor.set_framerate(settings.preferred_refresh_rate / settings.fps_divider);

	wivrn_ipc_socket_monado->send(std::move(settings));
}

static xrt_device_name get_name(interaction_profile profile)
{
	switch (profile)
	{
		case interaction_profile::none:
			return XRT_DEVICE_INVALID;
		case interaction_profile::khr_simple_controller:
			return XRT_DEVICE_SIMPLE_CONTROLLER;
		case interaction_profile::ext_hand_interaction_ext:
			return XRT_DEVICE_EXT_HAND_INTERACTION;
		case interaction_profile::bytedance_pico_neo3_controller:
			return XRT_DEVICE_PICO_NEO3_CONTROLLER;
		case interaction_profile::bytedance_pico4_controller:
		case interaction_profile::bytedance_pico4s_controller:
			return XRT_DEVICE_PICO4_CONTROLLER;
		case interaction_profile::bytedance_pico_g3_controller:
			return XRT_DEVICE_PICO_G3_CONTROLLER;
		case interaction_profile::google_daydream_controller:
			return XRT_DEVICE_DAYDREAM;
		case interaction_profile::hp_mixed_reality_controller:
		case interaction_profile::microsoft_motion_controller:
			return XRT_DEVICE_WMR_CONTROLLER;
		case interaction_profile::htc_vive_controller:
			return XRT_DEVICE_VIVE_WAND;
		case interaction_profile::htc_vive_cosmos_controller:
			return XRT_DEVICE_VIVE_COSMOS_CONTROLLER;
		case interaction_profile::htc_vive_focus3_controller:
			return XRT_DEVICE_VIVE_FOCUS3_CONTROLLER;
		case interaction_profile::htc_vive_pro:
			return XRT_DEVICE_VIVE_PRO;
		case interaction_profile::ml_ml2_controller:
			return XRT_DEVICE_ML2_CONTROLLER;
		case interaction_profile::microsoft_xbox_controller:
			return XRT_DEVICE_XBOX_CONTROLLER;
		case interaction_profile::oculus_go_controller:
			return XRT_DEVICE_GO_CONTROLLER;
		case interaction_profile::oculus_touch_controller:
		case interaction_profile::meta_touch_controller_rift_cv1:
		case interaction_profile::meta_touch_controller_quest_1_rift_s:
		case interaction_profile::meta_touch_controller_quest_2:
		case interaction_profile::yvr_touch_controller_yvr:
			return XRT_DEVICE_TOUCH_CONTROLLER;
		case interaction_profile::meta_touch_pro_controller:
			return XRT_DEVICE_TOUCH_PRO_CONTROLLER;
		case interaction_profile::meta_touch_plus_controller:
			return XRT_DEVICE_TOUCH_PLUS_CONTROLLER;
		case interaction_profile::samsung_odyssey_controller:
			return XRT_DEVICE_SAMSUNG_ODYSSEY_CONTROLLER;
		case interaction_profile::valve_index_controller:
			return XRT_DEVICE_INDEX_CONTROLLER;
	}
	throw std::runtime_error("invalid interaction profile id " + std::to_string(int(profile)));
}

void wivrn_session::operator()(const from_headset::tracking & tracking)
{
	auto left = (roles.left == -1 || roles.left == left_controller_index || roles.left == left_hand_interaction_index) ? get_name(tracking.interaction_profiles[0]) : XRT_DEVICE_INVALID;
	auto right = (roles.right == -1 || roles.right == right_controller_index || roles.right == right_hand_interaction_index) ? get_name(tracking.interaction_profiles[1]) : XRT_DEVICE_INVALID;
	if (left != roles.left_profile or right != roles.right_profile)
	{
		U_LOG_I("Updating interaction profiles: from \n"
		        "\t%s (left)  to %s\n"
		        "\t%s (right) to %s\n",
		        std::string(magic_enum::enum_name(roles.left_profile)).c_str(),
		        std::string(magic_enum::enum_name(left)).c_str(),
		        std::string(magic_enum::enum_name(roles.right_profile)).c_str(),
		        std::string(magic_enum::enum_name(right)).c_str());
		std::lock_guard lock(roles_mutex);

		// don't change role when hand from other driver is used
		if (roles.left == -1 || roles.left == left_hand_interaction_index || roles.left == left_controller_index)
		{
			if (left == XRT_DEVICE_EXT_HAND_INTERACTION)
			{
				left_hand_interaction.reset_history();
				roles.left = left_hand_interaction_index;
			}
			else if (left != XRT_DEVICE_INVALID)
			{
				left_controller.reset_history();
				roles.left = left_controller_index;
			}
			else
			{
				roles.left = -1;
			}
		}
		roles.left_profile = left;

		if (roles.right == -1 || roles.right == right_hand_interaction_index || roles.right == right_controller_index)
		{
			if (right == XRT_DEVICE_EXT_HAND_INTERACTION)
			{
				right_hand_interaction.reset_history();
				roles.right = right_hand_interaction_index;
			}
			else if (right != XRT_DEVICE_INVALID)
			{
				right_controller.reset_history();
				roles.right = right_controller_index;
			}
			else
			{
				roles.right = -1;
			}
		}
		roles.right_profile = right;

		++roles.generation_id;
	}
	if (tracking.state_flags & from_headset::tracking::state_flags::recentered)
	{
		if (recenter.request())
			U_LOG_I("recentering requested");
	}

	auto offset = offset_est.get_offset();

	if (offset)
	{
		XrDuration latency = os_monotonic_get_ns() - offset.from_headset(tracking.production_timestamp);
		tracking_latency = std::lerp(tracking_latency.load(), latency, 0.1);
	}

	hmd.update_tracking(tracking, offset);
	if (recenter.ready(has_valid_head_pose(tracking), static_cast<bool>(offset)))
	{
		if (XRT_SUCCESS == xrt_space_overseer_recenter_local_spaces(space_overseer))
		{
			recenter.succeeded();
			U_LOG_I("recentered local spaces");
		}
		else if (recenter.failed())
		{
			U_LOG_W("failed to recenter local spaces; will retry after the next valid tracking update");
		}
	}
	if (roles.left == left_hand_interaction_index)
		left_hand_interaction.update_tracking(tracking, offset);
	else
		left_controller.update_tracking(tracking, offset);

	if (roles.right == right_hand_interaction_index)
		right_hand_interaction.update_tracking(tracking, offset);
	else
		right_controller.update_tracking(tracking, offset);

	if (eye_tracker)
		eye_tracker->update_tracking(tracking, offset);
	compositor.update_tracking(tracking);

	if (android_face_tracker)
		android_face_tracker->update_tracking(tracking, offset);
	else if (fb_face2_tracker)
		fb_face2_tracker->update_tracking(tracking, offset);
	else if (htc_face_tracker)
		htc_face_tracker->update_tracking(tracking, offset);
}

void wivrn_session::operator()(from_headset::override_foveation_center && foveation_center)
{
	compositor.update_foveation_center_override(foveation_center);
}

void wivrn_session::operator()(from_headset::derived_pose && derived)
{
	left_controller.set_derived_pose(derived);
	right_controller.set_derived_pose(derived);
}

void wivrn_session::operator()(from_headset::hand_tracking && hand_tracking)
{
	auto offset = offset_est.get_offset();

	left_controller.update_hand_tracking(hand_tracking, offset);
	right_controller.update_hand_tracking(hand_tracking, offset);
}
void wivrn_session::operator()(from_headset::body_tracking && body_tracking)
{
	auto offset = offset_est.get_offset();

	for (auto [tracker, pose]: std::ranges::zip_view(generic_trackers, *body_tracking.poses))
		tracker.update_tracking(body_tracking, pose, offset);
}
void wivrn_session::operator()(from_headset::inputs && inputs)
{
	auto offset = get_offset();

	if (roles.left == left_hand_interaction_index)
		left_hand_interaction.set_inputs(inputs, offset);
	else if (roles.left == left_controller_index)
		left_controller.set_inputs(inputs, offset);

	if (roles.right == right_hand_interaction_index)
		right_hand_interaction.set_inputs(inputs, offset);
	else if (roles.right == right_controller_index)
		right_controller.set_inputs(inputs, offset);
}

void wivrn_session::operator()(from_headset::hid::input && e)
{
	try
	{
		if (uinput_handler)
			uinput_handler->handle_input(e);
	}
	catch (const std::exception & e)
	{
		wivrn_ipc_socket_monado->send(from_monado::server_error{
		        .where = "HID forwarding error",
		        .message = e.what(),
		});
		U_LOG_E("HID forwarding error: %s", e.what());
		uinput_handler.reset();
	}
}

void wivrn_session::operator()(from_headset::timesync_response && timesync)
{
	offset_est.add_sample(timesync);
}

void wivrn_session::operator()(from_headset::feedback && feedback)
{
	clock_offset o = offset_est.get_offset();
	if (not o)
		return;
	compositor.on_feedback(feedback, o);

	if (feedback.received_first_packet)
		dump_time("receive_begin", feedback.frame_index, o.from_headset(feedback.received_first_packet), feedback.stream_index);
	if (feedback.received_last_packet)
		dump_time("receive_end", feedback.frame_index, o.from_headset(feedback.received_last_packet), feedback.stream_index);
	if (feedback.sent_to_decoder)
		dump_time("decode_begin", feedback.frame_index, o.from_headset(feedback.sent_to_decoder), feedback.stream_index);
	if (feedback.received_from_decoder)
		dump_time("decode_end", feedback.frame_index, o.from_headset(feedback.received_from_decoder), feedback.stream_index);
	if (feedback.blitted)
		dump_time("blit", feedback.frame_index, o.from_headset(feedback.blitted), feedback.stream_index);
	if (feedback.displayed)
		dump_time("display", feedback.frame_index, o.from_headset(feedback.displayed), feedback.stream_index);
}

void wivrn_session::operator()(from_headset::battery && battery)
{
	hmd.update_battery(battery);

	// Forward to the main process for the D-Bus "Battery" property. Battery packets arrive
	// frequently but the charge fraction moves slowly, so rate-limit: only notify the main
	// loop on a >= 1% charge change or a present/charging transition.
	if (std::fabs(battery.charge - last_reported_battery.charge) >= 0.01f or
	    battery.present != last_reported_battery.present or
	    battery.charging != last_reported_battery.charging)
	{
		last_reported_battery = battery;
		send_to_main(battery);
	}
}

void wivrn_session::operator()(from_headset::visibility_mask_changed && mask)
{
	hmd.update_visibility_mask(mask);
	xrt_session_event event{
	        .mask_change = {
	                .type = XRT_SESSION_EVENT_VISIBILITY_MASK_CHANGE,
	                .view_index = mask.view_index,
	        },
	};
	auto result = xrt_session_event_sink_push(&xrt_system.broadcast, &event);
}

void wivrn_session::operator()(from_headset::session_state_changed && event)
{
	U_LOG_I("Session state changed: %s", xr::to_string(event.state));
	bool visible, focused;
	switch (event.state)
	{
		case XR_SESSION_STATE_VISIBLE:
			visible = true;
			focused = false;
			break;
		case XR_SESSION_STATE_FOCUSED:
			visible = true;
			focused = true;
			break;
		default:
			visible = false;
			focused = false;
			break;
	}

	update_client_states(visible, focused);

	wear_visible = visible;
	update_wear_state();
}

void wivrn_session::operator()(from_headset::user_presence_changed && event)
{
	// A presence report from the headset itself, unlike the one synthesized on pause and
	// resume: from now on it is authoritative for the wear state.
	wear_presence_reported = true;
	wear_present = event.present;

	set_presence(event.present);
	update_wear_state();
}

std::optional<xrt_pose> wivrn_session::stage_correction_snapshot()
{
	// The fast path first: the usual case is that the runtime never moved
	// STAGE, and then there is nothing to lock for.
	if (not stage_corrected.load(std::memory_order_acquire))
		return std::nullopt;

	std::lock_guard lock(stage_correction_mutex);
	return stage_correction;
}

void wivrn_session::reset_stage_correction(const char * why)
{
	// The correction is integrated from deltas the client forwards. It is only meaningful
	// as long as the server has seen every delta since it started integrating, and it has
	// no way to observe the client's frame directly to check. Across a break -- a headset
	// that disconnects and comes back, and with it a freshly created STAGE space -- any
	// change the runtime made while nobody was listening is lost for good, and carrying
	// the old correction forward applies a rotation and an offset that no longer relate
	// the two frames. Starting from identity redefines "the frame this session started in"
	// as the one the client is streaming now, which is exactly the state a freshly started
	// server would be in. That is the convergence property worth having: a server that has
	// been up for a week behaves like one started a minute ago.
	{
		std::lock_guard lock(stage_correction_mutex);
		if (not stage_corrected.load(std::memory_order_relaxed))
			return;

		stage_correction = XRT_POSE_IDENTITY;
		stage_corrected.store(false, std::memory_order_release);
	}

	U_LOG_W("[fov] stage correction reset to identity (%s)", why);

	const xrt_pose identity = XRT_POSE_IDENTITY;
	if (XRT_SUCCESS != xrt_space_overseer_set_tracking_origin_offset(
	                           space_overseer,
	                           static_cast<xrt_device &>(hmd).tracking_origin,
	                           &identity))
		U_LOG_E("failed to reset the STAGE correction on the tracking origin");
}

void wivrn_session::operator()(from_headset::reference_space_changed && event)
{
	// The client only streams poses in STAGE, so nothing else can shift the world under us.
	// Log the rest anyway, it costs nothing and it is the sort of thing you want in a log
	// when a user reports "everything moved".
	if (event.space != XR_REFERENCE_SPACE_TYPE_STAGE)
	{
		U_LOG_I("headset reference space %s changed (pose %s), no action needed",
		        xr::to_string(event.space),
		        event.pose_valid ? "valid" : "invalid");
		return;
	}

	auto offset = offset_est.get_offset();
	const int64_t change_ns = offset ? offset.from_headset(event.change_time) : os_monotonic_get_ns();

	if (not event.pose_valid)
	{
		// The runtime moved the space and refused to say by how much. There is no
		// correction to compute; the streamed world has shifted by an unknown amount and
		// will stay shifted. Say so loudly, and still tell the applications, so that
		// content anchored in the room is at least known to be suspect rather than
		// silently wrong.
		U_LOG_W("headset STAGE reference space changed with an INVALID pose: the streamed world "
		        "has shifted by an unknown amount and cannot be corrected");

		xrt_session_event ev{
		        .ref_change = {
		                .event_type = XRT_SESSION_EVENT_REFERENCE_SPACE_CHANGE_PENDING,
		                .ref_type = XRT_SPACE_REFERENCE_TYPE_STAGE,
		                .timestamp_ns = change_ns,
		                .pose_in_previous_space = XRT_POSE_IDENTITY,
		                .pose_valid = false,
		        },
		};
		auto result = xrt_session_event_sink_push(&xrt_system.broadcast, &ev);
		if (result != XRT_SUCCESS)
			U_LOG_W("failed to push the STAGE reference space change event");
		return;
	}

	// delta maps the headset's NEW stage frame to its PREVIOUS one (OpenXR's
	// poseInPreviousSpace: the new space origin expressed in the previous space). Every
	// pose from now on arrives in the new frame, so composing on the right keeps
	// stage_correction mapping "the client's current stage frame" -> "the stage frame this
	// session started in":
	//
	//     C_new = C_old * delta
	//
	// math_pose_transform(a, b, out) computes out = a * b.
	const xrt_pose delta = xrt_cast(event.pose_in_previous_space);

	xrt_pose correction;
	{
		std::lock_guard lock(stage_correction_mutex);
		math_pose_transform(&stage_correction, &delta, &stage_correction);
		correction = stage_correction;
		stage_corrected.store(true, std::memory_order_release);
	}

	// Park the WiVRn tracking origin at the session's original stage frame. Everything that
	// streams a pose -- the HMD, both controllers with all five of their poses, the hand
	// tracking joints, the generic/body trackers, the SolarXR devices -- hangs off this one
	// origin, so they all move together and stay consistent with each other. The eye tracker
	// deliberately does not: its gaze is VIEW-relative and has its own attachable origin.
	//
	// Note the member shadows xrt_device::tracking_origin, hence the cast.
	if (XRT_SUCCESS != xrt_space_overseer_set_tracking_origin_offset(
	                           space_overseer,
	                           static_cast<xrt_device &>(hmd).tracking_origin,
	                           &correction))
		U_LOG_E("failed to apply the STAGE correction to the tracking origin");

	// The compositor applies this correction to the pose it stamps on the stream, and the
	// client submits the streamed frame as a world-space projection layer at exactly that
	// pose. A rotation here therefore turns the whole rendered layer relative to the head,
	// and whatever angle it turns by is a wedge of the display the layer no longer reaches
	// -- which looks like a field of view that has been clipped on one side. Report the
	// angles, in degrees, at a level the journal keeps.
	{
		xrt_vec3 euler{};
		math_quat_to_euler_angles(&correction.orientation, &euler);
		constexpr float rad_to_deg = 180.f / float(M_PI);
		U_LOG_W("[fov] stage correction now pitch %+.2f yaw %+.2f roll %+.2f deg, offset [%+.3f %+.3f %+.3f] m",
		        euler.x * rad_to_deg, euler.y * rad_to_deg, euler.z * rad_to_deg,
		        correction.position.x, correction.position.y, correction.position.z);
	}

	U_LOG_I("headset STAGE reference space changed, accumulated correction now "
	        "[%f %f %f] [%f %f %f %f]",
	        correction.position.x,
	        correction.position.y,
	        correction.position.z,
	        correction.orientation.x,
	        correction.orientation.y,
	        correction.orientation.z,
	        correction.orientation.w);
}

void wivrn_session::set_presence(bool present)
{
	if (hmd.update_presence(present))
		push_event(
		        {
		                .presence_change = {
		                        .type = XRT_SESSION_EVENT_USER_PRESENCE_CHANGE,
		                        .is_user_present = present,
		                },
		        });
}

// Tells the main process, which gates its idle inhibitor on it, whether the headset is on
// the user's head.
//
// XR_EXT_user_presence is the direct answer, but a headset can advertise it and then never
// send an event (observed on Quest 3, where the client reports supportsUserPresence but no
// XrEventDataUserPresenceChangedEXT ever arrives). The session state is the signal every
// client reports: a headset that is taken off stops presenting the streaming app, and its
// session stops being visible. Both have to say "in use" for the headset to count as worn,
// so a presence-capable headset is still believed when it says that it was taken off while
// its client kept a visible session.
void wivrn_session::update_wear_state()
{
	const bool worn = wear_visible and (wear_present or not wear_presence_reported);

	if (wear_sent == worn)
		return;
	wear_sent = worn;

	U_LOG_I("Headset is %s (presence: %s, session: %s)",
	        worn ? "worn" : "not worn",
	        wear_presence_reported ? (wear_present ? "present" : "absent") : "not reported",
	        wear_visible ? "visible" : "hidden");

	send_to_main(from_monado::headset_wear{
	        .worn = worn,
	});
}

void wivrn_session::operator()(from_headset::refresh_rate_changed && event)
{
	auto locked = settings.lock();
	compositor.set_framerate(event.to / locked->fps_divider);
	push_event(
	        {
	                .display = {
	                        .type = XRT_SESSION_EVENT_DISPLAY_REFRESH_RATE_CHANGE,
	                        .from_display_refresh_rate_hz = event.from,
	                        .to_display_refresh_rate_hz = event.to,
	                },
	        });
}

void wivrn_session::operator()(from_headset::stream_tab_changed && event)
{
	send_to_main(std::move(event));
}

void wivrn_session::operator()(from_headset::get_application_list && request)
{
	to_headset::application_list response{
	        .language = std::move(request.language),
	        .country = std::move(request.country),
	        .variant = std::move(request.variant),
	};

	auto apps = list_applications();

	for (const auto & [id, app]: apps)
	{
		response.applications.emplace_back(
		        std::move(id),
		        // FIXME: use locale
		        app.name.at(""));
	}
	send_control(std::move(response));

	for (const auto & [id, app]: apps)
	{
		if (app.icon_path)
		{
			try
			{
				const auto & icons = load_icon(*app.icon_path);

				if (icons.empty())
					continue;

				const auto & largest_icon = std::ranges::max(icons, [](const wivrn::icon & a, const wivrn::icon & b) {
					if (a.bpp < b.bpp)
						return true;
					if (a.bpp > b.bpp)
						return false;
					return a.width * a.height < b.width * b.height;
				});

				send_control(to_headset::application_icon{
				        .id = id,
				        .image = largest_icon.png_data,
				});
			}
			catch (std::exception & e)
			{
				U_LOG_W("Error loading icon %s: %s", app.icon_path->c_str(), e.what());
			}
		}
	}
}

void wivrn_session::operator()(const from_headset::start_app & request)
{
	send_to_main(request);
}

void wivrn_session::operator()(const from_headset::get_running_applications &)
{
	assert(mnd_ipc_server);
	scoped_lock lock(mnd_ipc_server->global_state.lock);
	to_headset::running_applications msg{};
	for (auto & t: mnd_ipc_server->threads)
	{
		if (t.ics.server_thread_index < 0 or t.ics.xc == nullptr)
			continue;
		// nasty volatile
		std::array<char, sizeof(t.ics.client_state.info.application_name)> tmp;
		for (size_t i = 0; i + 1 < tmp.size(); ++i)
			tmp[i] = t.ics.client_state.info.application_name[i];
		tmp.back() = 0;
		msg.applications.push_back(
		        {
		                .name = std::string(tmp.data()),
		                .id = t.ics.client_state.id,
		                .overlay = t.ics.client_state.session_overlay,
		                .active = t.ics.server_thread_index == mnd_ipc_server->global_state.active_client_index,
		        });
	}
	connection->send_control(std::move(msg));
}

void wivrn_session::operator()(const from_headset::set_active_application & req)
{
	assert(mnd_ipc_server);
	ipc_server_set_active_client(mnd_ipc_server, req.id);
	ipc_server_update_state(mnd_ipc_server);
	// Send a refreshed application list
	(*this)(from_headset::get_running_applications{});
}

void wivrn_session::operator()(const from_headset::stop_application & req)
{
	assert(mnd_ipc_server);
	scoped_lock lock(mnd_ipc_server->global_state.lock);
	for (auto & t: mnd_ipc_server->threads)
	{
		if (t.ics.client_state.id == req.id)
		{
			if (!t.ics.xs)
			{
				U_LOG_W("Unable to stop app %s: no session!", t.ics.client_state.info.application_name);
				break;
			}

			U_LOG_I("Request exit for application %s", t.ics.client_state.info.application_name);
			xrt_result_t xret = xrt_session_request_exit(t.ics.xs);
			if (xret != XRT_SUCCESS)
			{
				U_LOG_W("Failed to request exit for application %s: %s", t.ics.client_state.info.application_name, u_str_xrt_result(xret));
			}

			auto when = os_monotonic_get_ns() + 10l * U_TIME_1S_IN_NS;
			session_loss.lock()->emplace(req.id, when);
			break;
		}
	}
}

void wivrn_session::operator()(from_headset::recorder_status && status)
{
	send_to_main(std::move(status));
}

void wivrn_session::operator()(audio_data && data)
{
	if (audio_handle)
		audio_handle->process_mic_data(std::move(data));
}

void wivrn_session::operator()(to_monado::stop &&)
{
	request_stop();
}

void wivrn_session::operator()(to_monado::disconnect &&)
{
	connection->shutdown();
	throw std::runtime_error("Disconnecting as requested by main loop");
}

void wivrn_session::operator()(to_monado::set_bitrate && data)
{
	compositor.set_bitrate(data.bitrate_bps);
}

void wivrn_session::operator()(to_headset::stream_tab_change && data)
{
	send_control(std::move(data));
}

void wivrn_session::operator()(to_headset::recorder_control && data)
{
	send_control(std::move(data));
}

void wivrn_session::operator()(to_headset::recorder_list && data)
{
	send_control(std::move(data));
}

namespace
{
// Airtime budget for a recording transfer. When nothing is being streamed the
// link is ours and the transfer runs back to back. While video is going out it
// is a guest: it starts at the rate a real session was measured to tolerate and
// the scavenger decides where to go from there.
constexpr transfer_pace idle_pace{.chunk_size = 256 * 1024, .chunk_interval_ms = 0};

// Video counts as "going out now" for this long after the last frame started
constexpr int64_t streaming_idle_timeout_ns = 1'000'000'000;

// How often the main loop hears that a transfer is still alive
constexpr auto progress_report_interval = std::chrono::milliseconds(500);

// Lower bound between two pacing changes of the same transfer
constexpr auto pace_change_interval = std::chrono::seconds(1);

// The kernel re-estimates the round trip about once per round trip; sampling it
// faster only makes the controller noisier, not quicker.
constexpr auto rtt_sample_interval = std::chrono::seconds(1);

// Lower bound between two budget lines in the log
constexpr auto budget_log_interval = std::chrono::seconds(5);

// The kernel's smoothed round trip of a TCP connection, in microseconds. Empty
// when the transport cannot answer: not TCP, or a kernel without TCP_INFO.
std::optional<hypxr_transfer_pacer::sample> tcp_rtt_sample(int fd)
{
	if (fd < 0)
		return {};

	tcp_info info{};
	socklen_t length = sizeof(info);
	if (::getsockopt(fd, IPPROTO_TCP, TCP_INFO, &info, &length) != 0)
		return {};

	// Offsetof rather than sizeof: a kernel older than the fields we read fills
	// in a shorter structure, and the tail would be zero rather than measured.
	if (length < offsetof(tcp_info, tcpi_rttvar) + sizeof(info.tcpi_rttvar))
		return {};

	if (info.tcpi_rtt == 0)
		return {};

	return hypxr_transfer_pacer::sample{
	        .srtt_us = info.tcpi_rtt,
	        .rttvar_us = info.tcpi_rttvar,
	};
}
} // namespace

void wivrn_session::note_video_sent()
{
	last_video_sent_ns.store(os_monotonic_get_ns(), std::memory_order_relaxed);
}

bool wivrn_session::is_streaming() const
{
	const int64_t last = last_video_sent_ns.load(std::memory_order_relaxed);
	if (last == 0)
		return false;

	return os_monotonic_get_ns() - last < streaming_idle_timeout_ns;
}

void wivrn_session::close_recorder_transfer(bool discard_empty)
{
	if (not transfer)
		return;

	if (transfer->fd >= 0)
	{
		::fsync(transfer->fd);
		::close(transfer->fd);
	}

	// A request that never delivered a byte leaves nothing worth resuming, and
	// an empty file next to the user's videos is just litter.
	if (discard_empty and transfer->position == 0)
		::unlink(transfer->destination.c_str());

	transfer.reset();
}

// Ends the transfer and tells the main loop how it went, whatever the reason.
void wivrn_session::finish_recorder_transfer(recorder_result result, std::string detail, uint64_t headset_size, const recorder_digest & digest, bool digest_valid)
{
	if (not transfer)
		return;

	const uint64_t request_id = transfer->request_id;
	const uint64_t size = transfer->position;
	close_recorder_transfer(result != recorder_result::ok);

	send_to_main(from_monado::recorder_pull_result{
	        .request_id = request_id,
	        .result = result,
	        .detail = std::move(detail),
	        .size = size,
	        .headset_size = headset_size,
	        .sha256 = digest,
	        .digest_valid = digest_valid,
	});
}

void wivrn_session::abort_recorder_transfer(const std::string & detail)
{
	finish_recorder_transfer(recorder_result::internal_error, detail, 0, {}, false);
}

void wivrn_session::send_recorder_pull(uint64_t request_id, const std::string & name, uint64_t offset, transfer_pace pace)
{
	send_control(to_headset::recorder_pull{
	        .request_id = request_id,
	        .name = name,
	        .offset = offset,
	        .chunk_size = pace.chunk_size,
	        .chunk_interval_ms = pace.chunk_interval_ms,
	});
}

void wivrn_session::update_recorder_pacing(std::chrono::steady_clock::time_point now)
{
	if (not transfer or not transfer->rtt_available)
		return;

	if (now - transfer->last_rtt_sample < rtt_sample_interval)
		return;
	transfer->last_rtt_sample = now;

	const auto sample = tcp_rtt_sample(connection->control_fd());
	if (not sample)
	{
		// No delay signal, no scavenger: the transfer keeps the fixed sip it
		// started at, which is what shipped before the controller existed.
		transfer->rtt_available = false;
		U_LOG_I("Recorder transfer %lu: no TCP_INFO on the control connection, holding the transfer at %lu kB/s",
		        (unsigned long)transfer->request_id,
		        (unsigned long)(transfer->pace.rate_bytes_per_s() / 1024));
		return;
	}

	const auto decision = transfer->pacer.update(*sample, now);
	if (decision.pace == transfer->pace)
		return;

	// The re-pace mechanism is the same packet the transfer started with, and
	// it costs the headset a mutex and a wakeup. One change per second is
	// plenty for a controller that samples once per second.
	if (now - transfer->last_pace_change < pace_change_interval)
		return;

	transfer->pace = decision.pace;
	transfer->last_pace_change = now;

	if (now - transfer->last_budget_log >= budget_log_interval)
	{
		transfer->last_budget_log = now;
		U_LOG_I("Recorder transfer %lu: base %.1f ms, queuing %.1f ms, budget %lu kB/s (%lu bytes every %lu ms)",
		        (unsigned long)transfer->request_id,
		        decision.base_delay_us / 1000.,
		        decision.queuing_delay_us / 1000.,
		        (unsigned long)(decision.budget_bytes_per_s / 1024),
		        (unsigned long)decision.pace.chunk_size,
		        (unsigned long)decision.pace.chunk_interval_ms);
	}

	try
	{
		send_recorder_pull(transfer->request_id, transfer->name, transfer->position, transfer->pace);
	}
	catch (const std::exception & e)
	{
		U_LOG_W("Cannot re-pace recorder transfer: %s", e.what());
	}
}

void wivrn_session::operator()(to_monado::recorder_pull && request)
{
	auto fail = [&](recorder_result result, std::string detail) {
		send_to_main(from_monado::recorder_pull_result{
		        .request_id = request.request_id,
		        .result = result,
		        .detail = std::move(detail),
		        .size = 0,
		        .headset_size = 0,
		        .sha256 = {},
		        .digest_valid = false,
		});
	};

	if (transfer)
		return fail(recorder_result::rejected, "another recording is already being transferred");

	// Defence in depth: the headset checks this too, and it is the side that
	// actually opens the file.
	if (not is_valid_recording_name(request.name))
		return fail(recorder_result::rejected, "not a recording name");

	const bool streaming = is_streaming();
	if (streaming and not request.while_streaming)
		return fail(recorder_result::rejected, "headset is streaming; pull after the session goes idle, or pass --while-streaming to trickle");

	int fd = ::open(request.destination.c_str(), O_WRONLY | O_CREAT | O_CLOEXEC, 0600);
	if (fd < 0)
		return fail(recorder_result::internal_error, "cannot open " + request.destination + ": " + strerror(errno));

	// The main loop derived the resume offset from this same file; make the
	// file match the offset exactly so the download can only ever be contiguous.
	if (::ftruncate(fd, off_t(request.offset)) != 0 or ::lseek(fd, off_t(request.offset), SEEK_SET) < 0)
	{
		const std::string detail = "cannot resume " + request.destination + ": " + strerror(errno);
		::close(fd);
		return fail(recorder_result::internal_error, detail);
	}

	const auto now = std::chrono::steady_clock::now();
	transfer = recorder_transfer{
	        .request_id = request.request_id,
	        .name = request.name,
	        .destination = request.destination,
	        .fd = fd,
	        .position = request.offset,
	        .total = 0,
	        .streaming_pace = streaming,
	        .last_report = now,
	        .last_pace_change = now,
	        .pace = streaming ? pace_for_budget(transfer_pacing::floor_bytes_per_s) : idle_pace,
	        .last_rtt_sample = now,
	        .last_budget_log = now - budget_log_interval,
	};

	U_LOG_I("Recorder transfer %lu: %s from %lu (%s)",
	        (unsigned long)request.request_id,
	        request.name.c_str(),
	        (unsigned long)request.offset,
	        streaming ? "throttled, session is streaming" : "full rate, link is idle");

	try
	{
		send_recorder_pull(request.request_id, request.name, request.offset, transfer->pace);
	}
	catch (const std::exception & e)
	{
		close_recorder_transfer(true);
		return fail(recorder_result::internal_error, e.what());
	}
}

void wivrn_session::operator()(to_monado::take_control && request)
{
	handle_take_control(request);
}

void wivrn_session::operator()(to_monado::recorder_pull_cancel && request)
{
	if (not transfer or transfer->request_id != request.request_id)
		return;

	try
	{
		send_control(to_headset::recorder_pull_cancel{.request_id = request.request_id});
	}
	catch (const std::exception & e)
	{
		U_LOG_W("Cannot cancel recorder transfer: %s", e.what());
	}

	// The headset still answers with recorder_transfer_end, but the main loop
	// has already given up on this request and will ignore it. The partial file
	// stays: the next pull resumes it.
	close_recorder_transfer(true);
}

void wivrn_session::operator()(from_headset::recorder_listing && listing)
{
	send_to_main(std::move(listing));
}

void wivrn_session::operator()(from_headset::recorder_transfer_begin && begin)
{
	if (not transfer or transfer->request_id != begin.request_id)
		return;

	if (begin.result != recorder_result::ok)
	{
		finish_recorder_transfer(begin.result, begin.detail, begin.size, {}, false);
		return;
	}

	transfer->total = begin.size;
	send_to_main(from_monado::recorder_pull_progress{
	        .request_id = transfer->request_id,
	        .transferred = transfer->position,
	        .total = transfer->total,
	});
}

void wivrn_session::operator()(from_headset::recorder_transfer_chunk && chunk)
{
	if (not transfer or transfer->request_id != chunk.request_id)
		return;

	if (chunk.offset != transfer->position)
	{
		abort_recorder_transfer("headset sent chunk at " + std::to_string(chunk.offset) + ", expected " + std::to_string(transfer->position));
		return;
	}

	const uint8_t * data = chunk.data.data();
	size_t remaining = chunk.data.size();
	while (remaining)
	{
		ssize_t written = ::write(transfer->fd, data, remaining);
		if (written <= 0)
		{
			if (errno == EINTR)
				continue;
			abort_recorder_transfer("cannot write " + transfer->destination + ": " + strerror(errno));
			return;
		}
		data += written;
		remaining -= size_t(written);
		transfer->position += uint64_t(written);
	}

	const auto now = std::chrono::steady_clock::now();

	// A session can start in the middle of a transfer. Re-pace in place rather
	// than letting a full-rate download fight the video stream for airtime.
	const bool streaming = is_streaming();
	if (streaming != transfer->streaming_pace)
	{
		if (now - transfer->last_pace_change >= pace_change_interval)
		{
			transfer->streaming_pace = streaming;
			transfer->last_pace_change = now;
			if (streaming)
			{
				// The safe rate is known, the right one is not: drop to the
				// floor now and let the scavenger earn its way back up.
				transfer->pacer.restart();
				transfer->last_rtt_sample = now;
				transfer->pace = pace_for_budget(transfer_pacing::floor_bytes_per_s);
			}
			else
			{
				transfer->pace = idle_pace;
			}
			U_LOG_I("Recorder transfer %lu re-paced: %s",
			        (unsigned long)transfer->request_id,
			        streaming ? "throttled, session started streaming" : "full rate, streaming stopped");
			try
			{
				send_recorder_pull(transfer->request_id, transfer->name, transfer->position, transfer->pace);
			}
			catch (const std::exception & e)
			{
				U_LOG_W("Cannot re-pace recorder transfer: %s", e.what());
			}
		}
	}
	else if (streaming)
	{
		update_recorder_pacing(now);
	}

	if (now - transfer->last_report >= progress_report_interval)
	{
		transfer->last_report = now;
		send_to_main(from_monado::recorder_pull_progress{
		        .request_id = transfer->request_id,
		        .transferred = transfer->position,
		        .total = transfer->total,
		});
	}
}

void wivrn_session::operator()(from_headset::recorder_transfer_end && end)
{
	if (not transfer or transfer->request_id != end.request_id)
		return;

	finish_recorder_transfer(end.result, end.detail, end.size, end.sha256, end.digest_valid);
}

struct refresh_rate_adjuster
{
	std::chrono::seconds period{10};
	std::chrono::steady_clock::time_point next = std::chrono::steady_clock::now() + period;
	pacing_app_factory & pacers;
	const from_headset::headset_info_packet & info;
	thread_safe<from_headset::settings_changed> & settings;
	float last = 0;

	refresh_rate_adjuster(const from_headset::headset_info_packet & info, thread_safe<from_headset::settings_changed> & settings, pacing_app_factory & pacers) :
	        pacers(pacers),
	        info(info),
	        settings(settings)
	{}

	bool advance(std::chrono::steady_clock::time_point now)
	{
		if (next > now)
			return false;
		next += period;
		return true;
	}

	void adjust(wivrn_connection & cnx)
	{
		auto locked = settings.lock();
		if (locked->preferred_refresh_rate != 0 or info.available_refresh_rates.size() < 2)
			return;

		// Maximum refresh rate the application can reach
		auto app_rate = float(U_TIME_1S_IN_NS) / pacers.get_frame_time();
		// Get the highest rate reachable by the application
		// If none can be reached, set it to the maximum
		auto requested = info.available_refresh_rates.back();
		for (auto rate: info.available_refresh_rates)
		{
			if (rate > locked->minimum_refresh_rate and rate < app_rate * (rate == last ? 1. : 0.9))
				requested = rate;
		}
		if (requested != last)
		{
			U_LOG_I("requesting refresh rate: %.0f (app rate %.1f)", requested, app_rate);
			cnx.send_control(to_headset::refresh_rate_change{.hz = requested});
			last = requested;
		}
	}

	void reset()
	{
		last = 0;
	}
};

void wivrn_session::run_net(std::stop_token stop)
{
	while (not stop.stop_requested())
	{
		try
		{
			connection->poll(*this, 20);

			// A take records the host<->device clock relationship as
			// WiVRn already estimates it, plus the kernel's round
			// trip when it will answer for one. Free when no take is
			// running, and rate limited to about 1 Hz inside.
			if (hypxr_take::active()) [[unlikely]]
			{
				const auto offset = get_offset();
				std::optional<uint32_t> rtt;
				if (const auto sample = tcp_rtt_sample(connection->control_fd()))
					rtt = sample->srtt_us;
				hypxr_take::sample_clock(offset.b, offset.stable, rtt);
			}
		}
		catch (const std::exception & e)
		{
			U_LOG_W("Exception in network thread: %s, Session paused.", e.what());
			pause_session();

			reconnect(stop);
			if (stop.stop_requested())
				break;

			try
			{
				resume_session();
				U_LOG_I("Headset connected, Session resumed.");
			}
			catch (const std::exception & e)
			{
				U_LOG_E("Exception on session resume: %s", e.what());
			}
		}
	}
}

void wivrn_session::run_worker(std::stop_token stop)
{
	refresh_rate_adjuster refresh(get_info(), settings, app_pacers);
	while (not stop.stop_requested())
	{
		try
		{
			std::this_thread::sleep_until(std::min(
			        {
			                refresh.next,
			                control.next,
			                offset_est.next(),
			        }));
			auto now = std::chrono::steady_clock::now();
			offset_est.request_sample(now, *connection);
			const bool do_refresh = refresh.advance(now);
			const bool do_control = control.advance(now);
			if (do_refresh or do_control)
			{
				if (do_refresh)
				{
					{
						scoped_lock lock(xrt_system.sessions.mutex);
						if (xrt_system.sessions.count == 0)
							compositor.request_display_refresh_rate(0);
					}
					if (compositor.get_requested_refresh_rate() == 0)
						refresh.adjust(*connection);
				}
				if (do_control)
					control.resolve(compositor.get_frame_duration(), tracking_latency);
			}
			poll_session_loss();
		}
		catch (const std::exception & e)
		{
			U_LOG_E("Exception in worker thread: %s", e.what());
		}
	}
}

xrt_result_t wivrn_session::push_event(const xrt_session_event & event)
{
	return xrt_session_event_sink_push(&xrt_system.broadcast, &event);
}

void wivrn_session::set_foveated_size(uint32_t width, uint32_t height)
{
	hmd.set_foveated_size(width, height);
}

void wivrn_session::dump_time(const std::string & event, uint64_t frame, int64_t time, uint8_t stream, const char * extra)
{
	if (feedback_csv)
	{
		std::lock_guard lock(csv_mutex);
		feedback_csv << std::quoted(event) << "," << frame << "," << time << "," << (int)stream << extra << std::endl;
	}
}

void wivrn_session::quit_if_no_client()
{
	scoped_lock lock(xrt_system.sessions.mutex);
	if (xrt_system.sessions.count == 0)
	{
		U_LOG_I("No OpenXR client connected, exiting");
		request_stop();
	}
}

static bool is_audio_changed(const from_headset::headset_info_packet & prev_info, const from_headset::headset_info_packet & info)
{
	bool changed = false;

	if (prev_info.speaker and info.speaker)
	{
		changed |= prev_info.speaker->num_channels != info.speaker->num_channels;
		changed |= prev_info.speaker->sample_rate != info.speaker->sample_rate;
	}

	if (prev_info.microphone and info.microphone)
	{
		changed |= prev_info.microphone->num_channels != info.microphone->num_channels;
		changed |= prev_info.microphone->sample_rate != info.microphone->sample_rate;
	}

	return changed;
}

std::pair<bool, std::optional<std::string>> wivrn_session::validate_headset_info(const from_headset::headset_info_packet & info)
{
	const auto & prev_info = get_info();

	bool refuse = false; // refuse to connect headset outright
	bool warn = false;   // allow headset but display a pop-up warning about outdated settings

	// stream settings
	{
		warn |= prev_info.render_eye_width != info.render_eye_width;
		warn |= prev_info.render_eye_height != info.render_eye_height;
		warn |= prev_info.stream_eye_width != info.stream_eye_width;
		warn |= prev_info.stream_eye_height != info.stream_eye_height;

		refuse |= prev_info.supported_codecs != info.supported_codecs;
		refuse |= prev_info.bit_depth != info.bit_depth;

		if (refuse)
		{
			return std::make_pair(false, "video codec mismatch.");
		}
	}

	// audio settings
	{
		refuse |= is_audio_changed(prev_info, info);

		warn |= (bool)prev_info.speaker != (bool)info.speaker;
		warn |= (bool)prev_info.microphone != (bool)info.microphone;

		if (refuse)
		{
			return std::make_pair(false, "audio config changed.");
		}
	}

	// headset features
	{
		// allow toggling some features but changes won't be visible to applications
		warn |= prev_info.hand_tracking != info.hand_tracking;
		warn |= prev_info.face_tracking != info.face_tracking;
		warn |= prev_info.eye_gaze != info.eye_gaze;

		warn |= prev_info.num_generic_trackers != info.num_generic_trackers;

		// only allow connecting from the "same" headset
		refuse |= prev_info.system_name != info.system_name;

		for (uint32_t i = 0; i < 2; i++)
		{
			// A reconnecting headset that announces a different fov is refused
			// outright, and the session's stored fov is never updated, so this
			// is the only place the new value can be seen at all. Log it before
			// deciding: if a fov clip is being chased, whether the headset's own
			// announcement moved is the first fact worth having.
			const auto was = to_degrees(fov4{prev_info.fov[i].angleLeft, prev_info.fov[i].angleRight, prev_info.fov[i].angleUp, prev_info.fov[i].angleDown});
			const auto now = to_degrees(fov4{info.fov[i].angleLeft, info.fov[i].angleRight, info.fov[i].angleUp, info.fov[i].angleDown});
			if (was != now)
				U_LOG_W("[fov] reconnect: headset_info eye %u changed, session " WIVRN_FOV_FMT " -> headset " WIVRN_FOV_FMT,
				        i, WIVRN_FOV_ARGS(was), WIVRN_FOV_ARGS(now));
			else
				U_LOG_W("[fov] reconnect: headset_info eye %u unchanged " WIVRN_FOV_FMT, i, WIVRN_FOV_ARGS(now));

			refuse |= prev_info.fov[i].angleDown != info.fov[i].angleDown;
			refuse |= prev_info.fov[i].angleUp != info.fov[i].angleUp;
			refuse |= prev_info.fov[i].angleRight != info.fov[i].angleRight;
			refuse |= prev_info.fov[i].angleLeft != info.fov[i].angleLeft;
		}

		refuse |= prev_info.palm_pose != info.palm_pose;
		refuse |= prev_info.user_presence != info.user_presence;
		refuse |= prev_info.passthrough != info.passthrough;

		refuse |= prev_info.available_refresh_rates != info.available_refresh_rates;

		if (refuse)
		{
			return std::make_pair(false, "headset features changed.");
		}
	}

	return std::make_pair(warn, std::nullopt);
}

void wivrn_session::reconnect(std::stop_token stop)
{
	assert(mnd_ipc_server);
	U_LOG_I("Waiting for new connection");

	while (not stop.stop_requested())
	{
		try
		{
			// await a new headset connection

			auto tcp = accept_connection(*this, stop, &wivrn_session::quit_if_no_client);
			if (stop.stop_requested())
				return;
			if (not tcp)
			{
				request_stop();
				return;
			}

			connection->reset(stop, std::move(*tcp), [this]() { quit_if_no_client(); });

			// validate if headset is compatible with the current session

			const auto & info = connection->info();
			const auto [warn_conn, refuse_conn] = validate_headset_info(info);

			// TODO: add server-side localization

			if (refuse_conn)
			{
				send_control(to_headset::server_message{
				        .kind = to_headset::server_message::kind::error,
				        .msg = std::format("Headset incompatible with session: {}", *refuse_conn),
				});

				connection->shutdown();
				throw std::runtime_error("headset config incompatible with current session");
			}

			if (warn_conn)
			{
				send_control(to_headset::server_message{
				        .kind = to_headset::server_message::kind::toast_urgent,
				        .msg = "Stream resumed with outdated settings. Restart the server for settings to apply.",
				});

				U_LOG_W("Session resumed with outdated settings. Restart the server for settings to apply.");
			}

			// The headset that just connected built a fresh STAGE space. Whatever the
			// runtime did to that space while nobody was connected was never forwarded
			// and can no longer be recovered, so the accumulated correction has stopped
			// relating the two frames. Drop it rather than integrate on top of a basis
			// that is gone.
			reset_stage_correction("headset reconnected");

			// update headset info

			headset_info.settings = info.settings;
			(*this)(headset_info.settings);

			headset_info.language = info.language;
			headset_info.country = info.country;
			headset_info.variant = info.variant;
			headset_info.recorder_control = info.recorder_control;
			send_to_main(headset_info);

			break;
		}
		catch (std::exception & e)
		{
			U_LOG_W("Exception while connecting headset: %s", e.what());
		}
	}
}

void wivrn_session::update_client_states(bool visible, bool focused)
{
	assert(mnd_ipc_server);
	scoped_lock lock(mnd_ipc_server->global_state.lock);
	auto locked = session_loss.lock();
	for (auto & t: mnd_ipc_server->threads)
	{
		auto id = t.ics.client_state.id;
		if (t.ics.server_thread_index < 0 or t.ics.xc == nullptr or locked->contains(id))
			continue;
		bool current = t.ics.client_state.session_overlay or
		               mnd_ipc_server->global_state.active_client_index == t.ics.server_thread_index;
		U_LOG_D("Setting session state for app %s: visible=%s focused=%s current=%s",
		        t.ics.client_state.info.application_name,
		        visible ? "true" : "false",
		        focused ? "true" : "false",
		        current ? "true" : "false");
		xrt_syscomp_set_state(system_compositor, t.ics.xc, visible and current, focused and current, os_monotonic_get_ns());
	}
}

void wivrn_session::poll_session_loss()
{
	assert(mnd_ipc_server);
	scoped_lock lock(mnd_ipc_server->global_state.lock);
	auto locked = session_loss.lock();
	auto now = os_monotonic_get_ns();
	if (locked->empty())
		return;
	auto it = locked->begin();
	while (it != locked->end() and it->second <= now)
	{
		for (auto & t: mnd_ipc_server->threads)
		{
			if (t.ics.client_state.id == it->first)
			{
				U_LOG_I("Terminating %s", t.ics.client_state.info.application_name);
				xrt_syscomp_notify_lost(system_compositor, t.ics.xc);
				break;
			}
		}
		it = locked->erase(it);
	}
}

xrt_result_t wivrn_session::get_roles(xrt_system_roles * out_roles)
{
	std::lock_guard lock(roles_mutex);
	*out_roles = roles;
	return XRT_SUCCESS;
}

xrt_result_t wivrn_session::feature_inc(xrt_device_feature_type type)
{
	switch (type)
	{
		case XRT_DEVICE_FEATURE_HAND_TRACKING_LEFT:
		case XRT_DEVICE_FEATURE_HAND_TRACKING_RIGHT:
		case XRT_DEVICE_FEATURE_EYE_TRACKING:
		case XRT_DEVICE_FEATURE_FACE_TRACKING:
			return XRT_SUCCESS;
		default:
			return XRT_ERROR_FEATURE_NOT_SUPPORTED;
	}
}

xrt_result_t wivrn_session::feature_dec(xrt_device_feature_type type)
{
	switch (type)
	{
		case XRT_DEVICE_FEATURE_HAND_TRACKING_LEFT:
		case XRT_DEVICE_FEATURE_HAND_TRACKING_RIGHT:
		case XRT_DEVICE_FEATURE_EYE_TRACKING:
		case XRT_DEVICE_FEATURE_FACE_TRACKING:
			return XRT_SUCCESS;
		default:
			return XRT_ERROR_FEATURE_NOT_SUPPORTED;
	}
}

void wivrn_session::destroy()
{
	delete this;
}
} // namespace wivrn
