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

#include "hypxr_take_capture.h"

#include "driver/hypxr_take.h"
#include "utils/hypxr_ffmpeg_pipe.h"
#include "utils/wivrn_vk_bundle.h"
#include "vk/vk_allocator.h"

#include "util/u_logging.h"

#include <format>
#include <pthread.h>
#include <stdexcept>

namespace
{
// Per eye. Two of these run at once; on a 24-thread box that leaves the stream
// encoder and the compositor room to breathe, and ffv1 stops scaling past this
// anyway (see docs/hypxrtake-host-capture.md).
constexpr uint32_t encoder_threads = 8;

// What the composited eye buffer actually carries. Read out of the blend
// pipeline rather than assumed, because the offline compositor gets it visibly
// wrong either way and cannot tell from the pixels:
//
//   - The squash path runs monado's layer.comp, whose accumulator starts at
//     (0,0,0,0) and blends `accum.rgb = accum.rgb * (1 - src.a) + src.rgb` --
//     Porter-Duff OVER written in premultiplied form. A layer that declared
//     itself unpremultiplied is multiplied by its own alpha on the way in
//     (layer.comp's `mix(accum.rgb, rgba.rgb, rgba.a)` branch). The result is
//     never divided by accum.a, so it is premultiplied, unconditionally.
//   - The fast path forwards the application's own image, and OpenXR's default
//     -- XR_COMPOSITION_LAYER_UNPREMULTIPLIED_ALPHA_BIT unset -- is
//     premultiplied. Where the bit is unset there is nothing to convert.
//   - The client says the same thing out loud: reprojection.glsl divides the
//     received colour by its alpha (`outColor.rgb /= outColor.a`) before using
//     it. Dividing only makes sense if what arrived was colour times alpha.
//
// See docs/hypxrtake-host-capture.md, and note that the multiply happens in
// linear light with the sRGB encode applied after it.
constexpr wivrn::take_alpha composited_alpha = wivrn::take_alpha::premultiplied;

uint32_t divide_and_round_up(uint32_t a, uint32_t b)
{
	return (a + (b - 1)) / b;
}

} // namespace

namespace wivrn
{

hypxr_take_capture::hypxr_take_capture(vk_bundle & bundle, std::shared_ptr<hypxr_take> owner, vk::Extent2D eye_extent) :
        vk(bundle),
        take(std::move(owner)),
        extent(eye_extent),
        eye_bytes(vk::DeviceSize(eye_extent.width) * eye_extent.height * 4),
        sampler(nullptr),
        ds_layout(nullptr),
        layout(nullptr),
        pipeline(nullptr),
        descriptor_pool(nullptr),
        cmd_pool(nullptr)
{
	if (extent.width == 0 or extent.height == 0)
		throw std::runtime_error("take capture: the render extent is empty");

	if (not take->claim_overlay(extent.width, extent.height, composited_alpha))
		throw std::runtime_error("take capture: the overlay source is already claimed");

	capture_period_ns = int64_t(1'000'000'000) / std::max<uint32_t>(take->overlay_hz(), 1);

	sampler = vk::raii::Sampler(
	        vk.device,
	        vk::SamplerCreateInfo{
	                .magFilter = vk::Filter::eLinear,
	                .minFilter = vk::Filter::eLinear,
	                .mipmapMode = vk::SamplerMipmapMode::eNearest,
	                .addressModeU = vk::SamplerAddressMode::eClampToEdge,
	                .addressModeV = vk::SamplerAddressMode::eClampToEdge,
	                .addressModeW = vk::SamplerAddressMode::eClampToEdge,
	        });
	vk.name(sampler, "take capture sampler");

	std::array bindings{
	        vk::DescriptorSetLayoutBinding{
	                .binding = 0,
	                .descriptorType = vk::DescriptorType::eCombinedImageSampler,
	                .descriptorCount = 2,
	                .stageFlags = vk::ShaderStageFlagBits::eCompute,
	        },
	        vk::DescriptorSetLayoutBinding{
	                .binding = 1,
	                .descriptorType = vk::DescriptorType::eStorageBuffer,
	                .descriptorCount = 1,
	                .stageFlags = vk::ShaderStageFlagBits::eCompute,
	        },
	};
	ds_layout = vk::raii::DescriptorSetLayout(
	        vk.device,
	        vk::DescriptorSetLayoutCreateInfo{
	                .bindingCount = bindings.size(),
	                .pBindings = bindings.data(),
	        });

	const vk::PushConstantRange push_range{
	        .stageFlags = vk::ShaderStageFlagBits::eCompute,
	        .offset = 0,
	        .size = 11 * sizeof(int32_t),
	};
	layout = vk::raii::PipelineLayout(
	        vk.device,
	        vk::PipelineLayoutCreateInfo{
	                .setLayoutCount = 1,
	                .pSetLayouts = &*ds_layout,
	                .pushConstantRangeCount = 1,
	                .pPushConstantRanges = &push_range,
	        });

	pipeline = vk::raii::Pipeline(
	        vk.device,
	        nullptr,
	        vk::ComputePipelineCreateInfo{
	                .stage = {
	                        .stage = vk::ShaderStageFlagBits::eCompute,
	                        .module = *vk.load_shader("hypxr_take_capture"),
	                        .pName = "main",
	                },
	                .layout = *layout,
	        });
	vk.name(pipeline, "take capture pipeline");

	std::array pool_sizes{
	        vk::DescriptorPoolSize{
	                .type = vk::DescriptorType::eCombinedImageSampler,
	                .descriptorCount = 2 * slot_count,
	        },
	        vk::DescriptorPoolSize{
	                .type = vk::DescriptorType::eStorageBuffer,
	                .descriptorCount = slot_count,
	        },
	};
	descriptor_pool = vk::raii::DescriptorPool(
	        vk.device,
	        vk::DescriptorPoolCreateInfo{
	                .maxSets = slot_count,
	                .poolSizeCount = pool_sizes.size(),
	                .pPoolSizes = pool_sizes.data(),
	        });

	cmd_pool = vk::raii::CommandPool(
	        vk.device,
	        vk::CommandPoolCreateInfo{.queueFamilyIndex = vk.queue.family_index});

	auto command_buffers = vk.device.allocateCommandBuffers({
	        .commandPool = *cmd_pool,
	        .commandBufferCount = slot_count,
	});

	for (size_t i = 0; i < slot_count; ++i)
	{
		auto & s = slots[i];

		s.device = buffer_allocation{
		        vk.device,
		        vk::BufferCreateInfo{
		                .size = eye_bytes * 2,
		                .usage = vk::BufferUsageFlagBits::eStorageBuffer | vk::BufferUsageFlagBits::eTransferSrc,
		        },
		        VmaAllocationCreateInfo{.usage = VMA_MEMORY_USAGE_AUTO},
		        std::format("take capture staging {}", i)};

		s.host = buffer_allocation{
		        vk.device,
		        vk::BufferCreateInfo{
		                .size = eye_bytes * 2,
		                .usage = vk::BufferUsageFlagBits::eTransferDst,
		        },
		        VmaAllocationCreateInfo{
		                // Cached, not write-combined: the encoders read
		                // every byte of this from the CPU, and reads out
		                // of uncached memory are an order of magnitude
		                // slower than the copy that filled it.
		                .flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT,
		                .usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST,
		        },
		        std::format("take capture readback {}", i)};
		s.host.map();

		s.fence = vk::raii::Fence(vk.device, vk::FenceCreateInfo{});
		s.copy = std::move(command_buffers[i]);

		s.descriptor_set = *vk.device.allocateDescriptorSets({
		        .descriptorPool = *descriptor_pool,
		        .descriptorSetCount = 1,
		        .pSetLayouts = &*ds_layout,
		})[0];

		// The readback is the same command every time, so it is recorded
		// once and only ever resubmitted.
		s.copy.begin({});
		const vk::BufferCopy region{.size = eye_bytes * 2};
		s.copy.copyBuffer(s.device, s.host, region);
		const vk::MemoryBarrier2 to_host{
		        .srcStageMask = vk::PipelineStageFlagBits2::eCopy,
		        .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
		        .dstStageMask = vk::PipelineStageFlagBits2::eHost,
		        .dstAccessMask = vk::AccessFlagBits2::eHostRead,
		};
		s.copy.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &to_host});
		s.copy.end();
	}

	const auto dir = take->bundle_dir();
	for (size_t eye = 0; eye < writers.size(); ++eye)
	{
		const auto name = std::format("eye{}", eye);
		writers[eye].pipe = std::make_unique<ffmpeg_pipe>(
		        take_overlay_ffmpeg_args(take->overlay_encoder(),
		                                 extent.width,
		                                 extent.height,
		                                 take->overlay_hz(),
		                                 encoder_threads,
		                                 (dir / "overlay" / (name + ".mkv")).string()),
		        (dir / "overlay" / (name + ".ffmpeg.log")).string(),
		        "overlay " + name);
	}

	writers_running.store(writers.size(), std::memory_order_release);
	for (size_t eye = 0; eye < writers.size(); ++eye)
	{
		writers[eye].thread = std::jthread([this, eye](std::stop_token tok) {
			pthread_setname_np(pthread_self(), std::format("take-eye{}", eye).c_str());
			run_writer(eye, std::move(tok));
		});
	}

	U_LOG_W("[take] overlay capture running: %ux%u per eye, %u Hz target, %s, %.1f MB per slot",
	        extent.width,
	        extent.height,
	        take->overlay_hz(),
	        take->overlay_encoder().c_str(),
	        double(eye_bytes * 2) / 1e6);
}

hypxr_take_capture::~hypxr_take_capture()
{
	for (auto & w: writers)
	{
		w.thread.request_stop();
		w.wake.notify_all();
	}
	for (auto & w: writers)
		w.thread = {};

	// Nothing may free a buffer the GPU is still copying out of. Every slot
	// that was ever submitted has a fence; wait for the ones still armed.
	for (auto & s: slots)
	{
		if (s.phase.load(std::memory_order_acquire) == slot::state::free)
			continue;
		const auto wait = vk.device.waitForFences({*s.fence}, true, 1'000'000'000);
		if (wait != vk::Result::eSuccess)
			U_LOG_W("[take] a readback did not complete before teardown");
	}
}

bool hypxr_take_capture::record(vk::raii::Device & device,
                                vk::raii::CommandBuffer & cmd,
                                int64_t t_host_ns,
                                std::array<vk::ImageView, 2> src,
                                const std::array<xrt_rect, 2> & src_rect,
                                bool flip_y)
{
	if (closed())
		return false;

	// Decimation to the take's target rate. Advancing the deadline by whole
	// periods rather than from "now" keeps the capture cadence from drifting
	// with the compositor's own jitter.
	if (t_host_ns < next_capture_ns)
		return false;

	int index = -1;
	for (size_t i = 0; i < slots.size(); ++i)
	{
		auto expected = slot::state::free;
		if (slots[i].phase.compare_exchange_strong(expected, slot::state::in_flight))
		{
			index = int(i);
			break;
		}
	}
	// Every slot is still being copied or encoded: this frame has no pixels
	// in the video, and its telemetry record says so.
	if (index < 0)
		return false;

	next_capture_ns = std::max(t_host_ns + 1, next_capture_ns + capture_period_ns);

	auto & s = slots[index];
	s.writers_pending.store(int(writers.size()), std::memory_order_relaxed);
	device.resetFences({*s.fence});

	const std::array src_image_info{
	        vk::DescriptorImageInfo{
	                .sampler = *sampler,
	                .imageView = src[0],
	                .imageLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
	        },
	        vk::DescriptorImageInfo{
	                .sampler = *sampler,
	                .imageView = src[1],
	                .imageLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
	        },
	};
	const vk::DescriptorBufferInfo dst_info{
	        .buffer = s.device,
	        .range = vk::WholeSize,
	};
	const std::array writes{
	        vk::WriteDescriptorSet{
	                .dstSet = s.descriptor_set,
	                .dstBinding = 0,
	                .descriptorCount = src_image_info.size(),
	                .descriptorType = vk::DescriptorType::eCombinedImageSampler,
	                .pImageInfo = src_image_info.data(),
	        },
	        vk::WriteDescriptorSet{
	                .dstSet = s.descriptor_set,
	                .dstBinding = 1,
	                .descriptorCount = 1,
	                .descriptorType = vk::DescriptorType::eStorageBuffer,
	                .pBufferInfo = &dst_info,
	        },
	};
	device.updateDescriptorSets(writes, {});

	const std::array<int32_t, 11> push{
	        int32_t(extent.width),
	        int32_t(extent.height),
	        src_rect[0].offset.w,
	        src_rect[0].offset.h,
	        src_rect[0].extent.w,
	        src_rect[0].extent.h,
	        src_rect[1].offset.w,
	        src_rect[1].offset.h,
	        src_rect[1].extent.w,
	        src_rect[1].extent.h,
	        flip_y ? 1 : 0,
	};

	cmd.bindPipeline(vk::PipelineBindPoint::eCompute, *pipeline);
	cmd.bindDescriptorSets(vk::PipelineBindPoint::eCompute, *layout, 0, s.descriptor_set, {});
	cmd.pushConstants<int32_t>(*layout, vk::ShaderStageFlagBits::eCompute, 0, push);
	cmd.dispatch(divide_and_round_up(extent.width, 8), divide_and_round_up(extent.height, 8), 2);

	const vk::BufferMemoryBarrier2 to_transfer{
	        .srcStageMask = vk::PipelineStageFlagBits2::eComputeShader,
	        .srcAccessMask = vk::AccessFlagBits2::eShaderStorageWrite,
	        .dstStageMask = vk::PipelineStageFlagBits2::eCopy,
	        .dstAccessMask = vk::AccessFlagBits2::eTransferRead,
	        .buffer = s.device,
	        .size = vk::WholeSize,
	};
	cmd.pipelineBarrier2({.bufferMemoryBarrierCount = 1, .pBufferMemoryBarriers = &to_transfer});

	pending_slot = index;
	return true;
}

void hypxr_take_capture::submit_readback(vk::Semaphore timeline, uint64_t value)
{
	if (pending_slot < 0)
		return;
	auto & s = slots[pending_slot];
	const int index = std::exchange(pending_slot, -1);

	const vk::CommandBufferSubmitInfo cmd_info{.commandBuffer = *s.copy};
	const vk::SemaphoreSubmitInfo wait{
	        .semaphore = timeline,
	        .value = value,
	        .stageMask = vk::PipelineStageFlagBits2::eCopy,
	};

	try
	{
		std::unique_lock lock{vk.queue.mutex};
		vk.queue.queue.submit2(
		        vk::SubmitInfo2{
		                .waitSemaphoreInfoCount = 1,
		                .pWaitSemaphoreInfos = &wait,
		                .commandBufferInfoCount = 1,
		                .pCommandBufferInfos = &cmd_info,
		        },
		        *s.fence);
	}
	catch (const std::exception & e)
	{
		U_LOG_W("[take] readback submit failed: %s", e.what());
		s.phase.store(slot::state::free, std::memory_order_release);
		return;
	}

	for (auto & w: writers)
	{
		{
			std::lock_guard lock(w.mutex);
			w.ready.push_back(index);
		}
		w.wake.notify_one();
	}
}

void hypxr_take_capture::release(int index)
{
	slots[index].phase.store(slot::state::free, std::memory_order_release);
}

void hypxr_take_capture::run_writer(size_t eye, std::stop_token tok)
{
	block_sigpipe_on_this_thread();
	auto & self = writers[eye];

	const auto drain_one = [&](int index) {
		auto & s = slots[index];
		const auto wait = vk.device.waitForFences({*s.fence}, true, 2'000'000'000);
		if (wait == vk::Result::eSuccess)
		{
			vmaInvalidateAllocation(vk_allocator::instance(), s.host, eye * eye_bytes, eye_bytes);
			self.pipe->write(std::span(s.host.data<uint8_t>() + eye * eye_bytes, size_t(eye_bytes)));
		}
		else
		{
			U_LOG_W("[take] eye %zu: readback never completed, frame lost", eye);
		}

		if (s.writers_pending.fetch_sub(1, std::memory_order_acq_rel) == 1)
			release(index);
	};

	for (;;)
	{
		int index = -1;
		{
			std::unique_lock lock(self.mutex);
			self.wake.wait_for(lock, std::chrono::milliseconds(50), [&] { return not self.ready.empty(); });
			if (not self.ready.empty())
			{
				index = self.ready.front();
				self.ready.pop_front();
			}
		}

		if (index >= 0)
		{
			drain_one(index);
			continue;
		}

		// Nothing waiting. This is the only place the encoders shut
		// themselves down, and it is deliberately not the frame thread:
		// a take has to be able to stop when no frames are arriving at
		// all, which is exactly the case where the session died.
		if (tok.stop_requested() or take->stop_requested() or not hypxr_take::active())
			break;
	}

	// Whatever is still queued belongs in the file.
	for (;;)
	{
		int index = -1;
		{
			std::lock_guard lock(self.mutex);
			if (self.ready.empty())
				break;
			index = self.ready.front();
			self.ready.pop_front();
		}
		drain_one(index);
	}

	const int status = self.pipe->finish();
	if (status != 0)
		take->note(std::format("the eye{} encoder exited with status {}; see overlay/eye{}.ffmpeg.log",
		                       eye,
		                       status,
		                       eye));
	self.pipe.reset();

	if (writers_running.fetch_sub(1, std::memory_order_acq_rel) == 1)
		take->overlay_ended();
}

} // namespace wivrn
