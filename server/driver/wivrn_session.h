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

#include "app_pacer.h"
#include "clock_offset.h"
#include "compositor/compositor.h"
#include "hypxr_transfer_pacer.h"
#include "inplace_vector.hpp"
#include "recenter_retry.h"
#include "tracking_control.h"
#include "utils/thread_safe.h"
#include "wivrn_android_face_tracker.h"
#include "wivrn_connection.h"
#include "wivrn_controller.h"
#include "wivrn_eye_tracker.h"
#include "wivrn_fb_face2_tracker.h"
#include "wivrn_generic_tracker.h"
#include "wivrn_hmd.h"
#include "wivrn_htc_face_tracker.h"
#include "wivrn_ipc.h"
#include "wivrn_packets.h"
#include "wivrn_uinput.h"
#include "xrt/xrt_results.h"
#include "xrt/xrt_system.h"
#include <atomic>
#include <chrono>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>

struct b_system;
struct ipc_server;
struct xrt_space_overseer;
struct xrt_system_compositor;
union xrt_session_event;

namespace wivrn
{
class wivrn_eye_tracker;
class wivrn_android_face_tracker;
class wivrn_fb_face2_tracker;
class wivrn_htc_face_tracker;
class wivrn_generic_tracker;
struct audio_device;

class wivrn_session : public xrt_system_devices
{
	std::unique_ptr<wivrn_connection> connection;
	from_headset::headset_info_packet headset_info;
	// run-time editable settings
	thread_safe<from_headset::settings_changed> settings;

	wivrn::compositor compositor;
	pacing_app_factory app_pacers;

	b_system & xrt_system;
	ipc_server * mnd_ipc_server;
	xrt_space_overseer * space_overseer;
	xrt_system_compositor * system_compositor;

	std::mutex roles_mutex;
	xrt_system_roles roles{
	        .generation_id = 1,
	        .left = -1,
	        .right = -1,
	        .gamepad = -1,
	};

	tracking_control control;

	wivrn_hmd hmd;
	wivrn_controller left_controller;
	int32_t left_controller_index;
	wivrn_controller right_controller;
	int32_t right_controller_index;
	wivrn_controller left_hand_interaction;
	int32_t left_hand_interaction_index;
	wivrn_controller right_hand_interaction;
	int32_t right_hand_interaction_index;
	std::optional<wivrn_eye_tracker> eye_tracker;
	std::optional<wivrn_android_face_tracker> android_face_tracker;
	std::optional<wivrn_fb_face2_tracker> fb_face2_tracker;
	std::optional<wivrn_htc_face_tracker> htc_face_tracker;
	beman::inplace_vector::inplace_vector<wivrn_generic_tracker, from_headset::body_tracking::max_tracked_poses> generic_trackers;
	std::optional<wivrn_uinput> uinput_handler;

	clock_offset_estimator offset_est;
	std::atomic<XrDuration> tracking_latency; // production to reception time
	recenter_retry recenter;

	// The headset runtime is allowed to move its STAGE reference space while we stream --
	// a guardian redraw, a room re-scan, a space re-setup. Every pose the client sends is
	// expressed in STAGE and every pose we send back is interpreted in STAGE, so an
	// uncompensated change teleports the whole streamed world.
	//
	// stage_correction maps the client's CURRENT stage frame to the stage frame this
	// session started in. It is applied on ingress ONLY, by parking the WiVRn tracking
	// origin (which every streamed device hangs off) at that pose, so head, controllers,
	// hands and body trackers all move together and application content stays where the
	// room put it. There is deliberately no egress half: the view poses the compositor
	// stamps never carry the correction, so "undoing" it there would rotate them. See the
	// long note in compositor.cpp.
	//
	// It is dead reckoning -- deltas integrated, ground truth never observed -- so it is
	// only meaningful while the server has watched one client's frame without a break.
	// reset_stage_correction() drops it at the boundaries where that stops being true.
	// stage_corrected is the fast path for the usual case of "the runtime never moved
	// anything".
	std::mutex stage_correction_mutex;
	xrt_pose stage_correction = XRT_POSE_IDENTITY;
	std::atomic<bool> stage_corrected = false;

	void reset_stage_correction(const char * why);

	std::mutex csv_mutex;
	std::ofstream feedback_csv;

	std::unique_ptr<audio_device> audio_handle;

	// when sessions shall be destroyed, key is client id, value is timestamp
	thread_safe<std::map<uint32_t, int64_t>> session_loss;

	std::jthread net_thread;
	std::jthread worker_thread;

	wivrn_session(std::unique_ptr<wivrn_connection> connection, b_system &);

public:
	using base_t = xrt_system_devices;
	~wivrn_session();

	static xrt_result_t create_session(std::unique_ptr<wivrn_connection> connection,
	                                   b_system & system,
	                                   xrt_system_devices ** out_xsysd,
	                                   xrt_space_overseer ** out_xspovrs,
	                                   xrt_system_compositor ** out_xsysc);

	void start(ipc_server *);
	void stop();

	bool request_stop();
	void quit_if_no_client();

	clock_offset get_offset();
	bool connected();
	const from_headset::headset_info_packet & get_info() const
	{
		return headset_info;
	};

	float default_fps();

	locked<from_headset::settings_changed> get_settings()
	{
		return settings.lock();
	}

	wivrn_hmd & get_hmd()
	{
		return hmd;
	}

	// Whether the runtime has ever moved STAGE under this session. Reported in the logs
	// next to the stamped view pose; nothing in the frame path branches on it.
	bool stage_correction_active() const
	{
		return stage_corrected.load(std::memory_order_acquire);
	}

	// The correction as currently accumulated, or nothing when the runtime
	// has never moved STAGE. Takes the lock, so it is only called while a
	// take is recording: the frame path itself still branches on nothing but
	// the atomic above.
	std::optional<xrt_pose> stage_correction_snapshot();

	void add_tracking_request(device_id, int64_t at_ns, int64_t produced_ns, int64_t now);
	void add_tracking_request(device_id, int64_t at_ns, int64_t produced_ns);

	void operator()(from_headset::crypto_handshake &&) {}
	void operator()(from_headset::pin_check_1 &&) {}
	void operator()(from_headset::pin_check_3 &&) {}
	void operator()(from_headset::headset_info_packet &&);
	void operator()(const from_headset::settings_changed &);
	void operator()(from_headset::handshake &&) {}
	void operator()(const from_headset::tracking &);
	void operator()(from_headset::derived_pose &&);
	void operator()(from_headset::hand_tracking &&);
	void operator()(from_headset::body_tracking &&);
	void operator()(from_headset::inputs &&);
	void operator()(from_headset::hid::input && e);
	void operator()(from_headset::timesync_response &&);
	void operator()(from_headset::feedback &&);
	void operator()(from_headset::battery &&);
	void operator()(from_headset::visibility_mask_changed &&);
	void operator()(from_headset::session_state_changed &&);
	void operator()(from_headset::user_presence_changed &&);
	void operator()(from_headset::reference_space_changed &&);
	void operator()(from_headset::refresh_rate_changed &&);
	void operator()(from_headset::stream_tab_changed &&);
	void operator()(from_headset::override_foveation_center &&);
	void operator()(from_headset::get_application_list &&);
	void operator()(const from_headset::start_app &);
	void operator()(const from_headset::get_running_applications &);
	void operator()(const from_headset::set_active_application &);
	void operator()(const from_headset::stop_application &);
	void operator()(from_headset::recorder_status &&);
	void operator()(from_headset::recorder_listing &&);
	void operator()(from_headset::recorder_transfer_begin &&);
	void operator()(from_headset::recorder_transfer_chunk &&);
	void operator()(from_headset::recorder_transfer_end &&);
	void operator()(audio_data &&);

	void operator()(to_monado::stop &&);
	void operator()(to_monado::disconnect &&);
	void operator()(to_monado::set_bitrate &&);
	void operator()(to_headset::stream_tab_change &&);
	void operator()(to_headset::recorder_control &&);
	void operator()(to_headset::recorder_list &&);
	void operator()(to_monado::recorder_pull &&);
	void operator()(to_monado::recorder_pull_cancel &&);
	void operator()(to_monado::take_control &&);

	// Called by the encoders every time a frame starts going out. Recording
	// transfers share the radio with video, so they need to know.
	void note_video_sent();

	// Whether video went out recently enough that a bulk transfer would
	// contend with it for airtime.
	bool is_streaming() const;

	bool has_stream()
	{
		return connection->has_stream();
	}
	template <typename T>
	void send_stream(T && packet)
	{
		connection->send_stream(std::forward<T>(packet));
	}

	template <typename T>
	void send_control(T && packet)
	{
		connection->send_control(std::forward<T>(packet));
	}

	xrt_result_t push_event(const xrt_session_event &);

	void set_foveated_size(uint32_t width, uint32_t height);

	void dump_time(const std::string & event, uint64_t frame, int64_t time, uint8_t stream = -1, const char * extra = "");

private:
	void run_net(std::stop_token stop);
	void run_worker(std::stop_token stop);
	void reconnect(std::stop_token stop);

	void pause_session();
	void resume_session();

	void update_client_states(bool visible, bool focused);
	void poll_session_loss();

	// Last battery state forwarded to the main process for the D-Bus "Battery" property,
	// used to rate-limit notifications (present=false so the first real packet is sent).
	from_headset::battery last_reported_battery{};

	// Set every time a video frame starts going out, read to decide whether a
	// recording transfer has to be throttled.
	std::atomic<int64_t> last_video_sent_ns = 0;

	// The one recording transfer in flight, owned by the network thread. Bulk
	// data never crosses the IPC socket to the main loop: the driver writes it
	// to the destination file, and the main loop verifies and renames it.
	struct recorder_transfer
	{
		uint64_t request_id;
		std::string name;
		std::string destination;
		int fd = -1;
		uint64_t position = 0; // next expected chunk offset
		uint64_t total = 0;    // size announced by the headset
		bool streaming_pace = false;
		std::chrono::steady_clock::time_point last_report;
		// Rate-limits re-pacing so an intermittent video stream cannot make the
		// pacing flap once per chunk
		std::chrono::steady_clock::time_point last_pace_change;

		// Governs the throttled pace only. Idle transfers are not paced at all,
		// so there is nothing to scavenge around.
		hypxr_transfer_pacer pacer;
		transfer_pace pace;
		std::chrono::steady_clock::time_point last_rtt_sample;
		std::chrono::steady_clock::time_point last_budget_log;
		// Cleared by a getsockopt that cannot answer: the transfer then keeps
		// the fixed sip for the rest of its life, and says so once.
		bool rtt_available = true;
	};
	std::optional<recorder_transfer> transfer;

	void close_recorder_transfer(bool discard_empty);
	void finish_recorder_transfer(recorder_result result, std::string detail, uint64_t headset_size, const recorder_digest & digest, bool digest_valid);
	void abort_recorder_transfer(const std::string & detail);
	void send_recorder_pull(uint64_t request_id, const std::string & name, uint64_t offset, transfer_pace pace);
	// Feeds the scavenger and re-paces the transfer in place when its answer
	// changed. Only called while video is going out.
	void update_recorder_pacing(std::chrono::steady_clock::time_point now);

	// Wear state forwarded to the main process, which gates its idle inhibitor on it.
	// wear_present is only meaningful once the headset has actually reported presence,
	// see update_wear_state().
	bool wear_presence_reported = false;
	bool wear_present = true;
	bool wear_visible = true;
	std::optional<bool> wear_sent;

	// Updates the HMD presence and notifies OpenXR clients, without recording that the
	// headset reported it: also used for the presence synthesized on pause and resume.
	void set_presence(bool present);
	void update_wear_state();

	// checks if a headset is usable with this session
	std::pair<bool, std::optional<std::string>> validate_headset_info(const from_headset::headset_info_packet & info);

	// xrt_system implementation
	xrt_result_t get_roles(xrt_system_roles * out_roles);
	xrt_result_t feature_inc(xrt_device_feature_type type);
	xrt_result_t feature_dec(xrt_device_feature_type type);
	void destroy();
};

} // namespace wivrn
