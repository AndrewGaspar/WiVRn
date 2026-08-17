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

// The overlay tap of a take: the composited eye buffers, read back
// asynchronously and handed to one lossless-class ffmpeg per eye.
//
// The compositor's frame thread never waits on any of this. It records one
// compute dispatch into the command buffer it was already building, submits one
// extra copy that nothing waits on, and moves on; a slot that is not free is a
// dropped frame, counted, never a stall. See docs/hypxrtake-host-capture.md.

#include "vk/allocation.h"

#include "xrt/xrt_defines.h"

#include <array>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <thread>
#include <vulkan/vulkan_raii.hpp>

namespace wivrn
{

struct vk_bundle;
class hypxr_take;
class ffmpeg_pipe;

class hypxr_take_capture
{
public:
	// Three deep: one being written by the GPU, one being read by the
	// encoders, one for the frame that arrives in between. Each slot costs
	// width*height*4*2 bytes of device memory and as much again of host
	// memory, so this is the number that decides what a take costs to have
	// running.
	static constexpr size_t slot_count = 3;

	// Throws if the GPU resources or the encoders cannot be created; the
	// caller records a note and carries on without an overlay.
	hypxr_take_capture(vk_bundle &, std::shared_ptr<hypxr_take>, vk::Extent2D eye_extent);
	~hypxr_take_capture();

	hypxr_take_capture(const hypxr_take_capture &) = delete;
	hypxr_take_capture & operator=(const hypxr_take_capture &) = delete;

	// True once the encoders have closed their files. The frame thread stops
	// offering frames and drops the object at its convenience.
	bool closed() const
	{
		return writers_running.load(std::memory_order_acquire) == 0;
	}

	// Frame thread, while building the compositor's command buffer. Returns
	// true when this frame's pixels were captured, which is exactly the
	// inverse of the telemetry record's "dropped".
	//
	// src, src_rect and flip_y are the same values the foveation pass is
	// about to be given.
	bool record(vk::raii::Device &,
	            vk::raii::CommandBuffer & cmd,
	            int64_t t_host_ns,
	            std::array<vk::ImageView, 2> src,
	            const std::array<xrt_rect, 2> & src_rect,
	            bool flip_y);

	// Frame thread, after the compositor has submitted the command buffer
	// record() wrote into. Submits the readback, which nothing waits on.
	void submit_readback(vk::Semaphore timeline, uint64_t value);

private:
	struct slot
	{
		buffer_allocation device; // written by the dispatch
		buffer_allocation host;   // read by the encoders
		vk::raii::CommandBuffer copy{nullptr};
		vk::raii::Fence fence{nullptr};
		vk::DescriptorSet descriptor_set;

		// free -> in flight (dispatch recorded, copy submitted) ->
		// writing (handed to both encoders) -> free
		enum class state
		{
			free,
			in_flight,
			writing,
		};
		std::atomic<state> phase{state::free};
		std::atomic<int> writers_pending{0};
	};

	vk_bundle & vk;
	std::shared_ptr<hypxr_take> take;
	const vk::Extent2D extent;
	const vk::DeviceSize eye_bytes;

	vk::raii::Sampler sampler;
	vk::raii::DescriptorSetLayout ds_layout;
	vk::raii::PipelineLayout layout;
	vk::raii::Pipeline pipeline;
	vk::raii::DescriptorPool descriptor_pool;
	vk::raii::CommandPool cmd_pool;

	std::array<slot, slot_count> slots;

	// The slot record() wrote into and submit_readback() has yet to submit.
	int pending_slot = -1;

	// Decimation to the take's target rate, decided on the frame thread from
	// the same host clock the telemetry is stamped with.
	int64_t next_capture_ns = 0;
	int64_t capture_period_ns = 0;

	struct writer
	{
		std::unique_ptr<ffmpeg_pipe> pipe;
		std::mutex mutex;
		std::condition_variable wake;
		std::deque<int> ready;
		std::jthread thread;
	};
	std::array<writer, 2> writers;
	std::atomic<int> writers_running{0};

	void run_writer(size_t eye, std::stop_token);
	void release(int index);
};

} // namespace wivrn
