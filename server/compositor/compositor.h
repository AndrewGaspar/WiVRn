/*
 * WiVRn VR streaming
 * Copyright (C) 2026  Patrick Nicolas <patricknicolas@laposte.net>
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

// Copyright 2019-2024, Collabora, Ltd.
// Copyright 2025-2026, NVIDIA CORPORATION.

#pragma once

#include "util/comp_base.h"
#include "util/u_logging.h"

#include "driver/fov_watch.h"
#include "encoder/encoder_settings.h"
#include "foveation.h"
#include "layer_squasher.h"
#include "pacer.h"
#include "utils/wivrn_vk_bundle.h"

#include "main/comp_compositor.h"

#include <array>
#include <atomic>
#include <memory>
#include <optional>
#include <thread>
#include <unordered_map>

namespace wivrn
{

class wivrn_session;
class video_encoder;
class hypxr_take;
class hypxr_take_capture;

class compositor : public comp_base
{
public:
	struct image
	{
		std::atomic<bool> busy = false;
		image_allocation image;
		vk::raii::ImageView view_y;
		vk::raii::ImageView view_cbcr;
		to_headset::video_stream_data_shard::view_info_t view_info{};
		uint64_t frame_index;
	};

private:
	struct timings
	{
		std::array<float, 50> values{};
		int index = 0;
		u_var_timing var{
		        .values = {
		                .data = values.data(),
		                .index_ptr = &index,
		                .length = int(values.size()),
		        },
		        .range = 1000,
		        .dynamic_rescale = true,
		        .unit = "µs",
		};

		void add(float us);
	};

	const u_logging_level log_level;
	timings squasher_times;
	timings foveation_times;
	wivrn_session & session;
	vk_bundle vk;
	vk::raii::CommandPool cmd_pool;
	vk::raii::QueryPool query_pool;

	std::array<encoder_settings, 3> settings;

	std::array<image, 2> images;
	vk::raii::CommandBuffer cmd;
	vk::raii::Semaphore sem;
	uint64_t sem_value = 0;

	std::atomic<float> requested_refresh_rate;
	std::atomic<float> frame_rate;
	wivrn::pacer pacer;

	layer_squasher squasher;
	wivrn::foveation foveation;

	// What the stream is actually stamped with, per eye. The client reprojects
	// the streamed frame into exactly this fov, so anything narrower than the
	// display's leaves that much periphery uncovered -- passthrough, in an
	// alpha-blended session. Watched on the frame thread, hence rate limited.
	std::array<fov_divergence_watch, 2> stamped_fov_watches;
	// The geometry that goes with the stamped fov: which of the two paths built
	// the frame, the source rect each eye was sampled from, and whether the
	// frame carries alpha. Logged only when one of them changes.
	struct stamp_geometry
	{
		bool squashed;
		bool alpha;
		// Whether a STAGE correction was folded into the stamped pose. The
		// client submits the streamed frame as a world-space projection
		// layer at that pose, so a rotation in the correction turns the
		// layer away from the head and uncovers a wedge of the display.
		bool stage_corrected;
		std::array<xrt_rect, 2> src_rect;

		bool operator==(const stamp_geometry &) const;
	};
	std::optional<stamp_geometry> last_stamp_geometry;

	// A .hypxrtake, when one is being recorded. Both pointers belong to the
	// frame thread and are only ever touched from it; the whole cost of a
	// take on a frame that is not being recorded is hypxr_take::active(),
	// one relaxed atomic load, and the branch below it.
	std::shared_ptr<hypxr_take> take;
	std::unique_ptr<hypxr_take_capture> take_capture;
	uint64_t take_frame_index = 0;
	bool take_capture_refused = false;
	// The one case where manifest.overlay.alpha would not be true is noted
	// once per take, not once per frame.
	bool take_alpha_warned = false;

	// Small stable ids for the swapchains a take's quad records point at. An
	// OpenXR swapchain has no identity that survives leaving the compositor,
	// so one is invented here, in order of first appearance within the take.
	std::unordered_map<const void *, uint32_t> take_swapchain_ids;
	uint32_t take_next_swapchain_id = 1;
	uint32_t take_swapchain_id(const void *);

	// Attaches to or detaches from the running take and, when it is
	// recording, writes one capture dispatch into cmd. Returns whether this
	// frame's pixels were captured.
	bool take_record(int64_t t_host_ns,
	                 std::array<vk::ImageView, 2> src,
	                 const std::array<xrt_rect, 2> & src_rect,
	                 bool flip_y);
	// After the frame has been submitted: hands the readback to the GPU and
	// the stamped pose to telemetry.jsonl.
	void take_publish(bool captured,
	                  int64_t t_host_ns,
	                  const to_headset::video_stream_data_shard::view_info_t & view_info,
	                  const vk::SemaphoreSubmitInfo & sem_info);

	std::array<std::unique_ptr<video_encoder>, 3> encoders;

#ifdef __cpp_lib_atomic_lock_free_type_aliases
	using status_type = std::atomic_signed_lock_free;
#else
	using status_type = std::atomic_int8_t;
#endif
	status_type encode_request{-1}; // id of the image to encode
	std::jthread encoder_thread;

	struct
	{
		comp_frame waited{.id = -1};
		comp_frame rendering{.id = -1};
	} frame;

	/*!
	 * Drop from the advertised swapchain format list every format the
	 * compositor's GPU and the client's GPU cannot actually share.
	 *
	 * Only called when they are two different GPUs. The list as built asks
	 * one device about optimal tiling and an opaque handle type; a
	 * cross-device swapchain is neither, and the device that has to import
	 * it was never asked at all.
	 */
	void narrow_formats_to_cross_device(::vk_bundle * monado_vk);

	xrt_result_t begin_session(const xrt_begin_session_info * info)
	{
		return XRT_SUCCESS;
	};
	xrt_result_t end_session()
	{
		return XRT_SUCCESS;
	};

	xrt_result_t predict_frame(int64_t * out_frame_id,
	                           int64_t * out_wake_time_ns,
	                           int64_t * out_predicted_gpu_time_ns,
	                           int64_t * out_predicted_display_time_ns,
	                           int64_t * out_predicted_display_period_ns);

	xrt_result_t mark_frame(int64_t frame_id,
	                        xrt_compositor_frame_point point,
	                        int64_t when_ns);

	xrt_result_t begin_frame(int64_t frame_id)
	{
		return XRT_SUCCESS;
	}
	xrt_result_t discard_frame(int64_t frame_id)
	{
		return XRT_SUCCESS;
	};

	xrt_result_t layer_commit(xrt_graphics_sync_handle_t sync_handle);

	xrt_result_t get_display_refresh_rate(float * out_display_refresh_rate_hz);

public:
	xrt_result_t request_display_refresh_rate(float display_refresh_rate_hz);

	static xrt_result_t get_view_config(xrt_compositor_native *,
	                                    xrt_view_type view_type,
	                                    xrt_view_config * out_view_config);

private:
	void destroy()
	{
		// do nothing, actually owned by wivrn_session object
	}

	int acquire_image();

	void encoder_work(std::stop_token);

	void send_video_stream_description();
	void log_stamped_fov(bool squashed,
	                     const std::array<xrt_rect, 2> & src_rect,
	                     bool stage_corrected,
	                     const to_headset::video_stream_data_shard::view_info_t & view_info);

public:
	using base_t = xrt_compositor;
	compositor(wivrn_session &);
	~compositor();

	xrt_system_compositor_info sys_info() const;

	int64_t get_frame_duration() const
	{
		return pacer.get_frame_duration();
	}

	float get_requested_refresh_rate() const
	{
		return requested_refresh_rate;
	}

	float get_framerate() const
	{
		return frame_rate;
	}
	void set_framerate(float hz);

	void set_bitrate(uint32_t);
	void update_tracking(const from_headset::tracking &);
	void update_foveation_center_override(const from_headset::override_foveation_center &);

	void resume();

	void on_feedback(const from_headset::feedback &, const clock_offset &);
};

} // namespace wivrn
