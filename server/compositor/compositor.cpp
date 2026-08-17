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

#include "compositor.h"

// Monado includes
#include "driver/xrt_cast.h"
#include "main/comp_frame.h"
#include "math/m_api.h"
#include "util/comp_render_helpers.h"
#include "util/comp_vulkan.h"
#include "util/u_debug.h"
#include "util/u_handles.h"
#include "util/u_time.h"
#include "vk/vk_helpers.h"

#include "driver/hypxr_take.h"
#include "driver/wivrn_session.h"
#include "encoder/video_encoder.h"
#include "hypxr_take_capture.h"
#include "inplace_vector.hpp"
#include "utils/cross_gpu.h"
#include "utils/method.h"

#include <algorithm>
#include <format>
#include <string>

#include "xrt/xrt_config_build.h" // IWYU pragma: keep
#ifdef XRT_FEATURE_RENDERDOC
#include "renderdoc_app.h"

static auto renderdoc()
{
	auto x = []() {
		RENDERDOC_API_1_5_0 * rdoc_api = nullptr;
		const char * env = std::getenv("ENABLE_VULKAN_RENDERDOC_CAPTURE");
		if (not env or env != std::string_view("1"))
			return rdoc_api;
		void * mod = dlopen("librenderdoc.so", RTLD_NOW | RTLD_NOLOAD);
		if (mod)
		{
			pRENDERDOC_GetAPI RENDERDOC_GetAPI = (pRENDERDOC_GetAPI)dlsym(mod, "RENDERDOC_GetAPI");
			XRT_MAYBE_UNUSED int ret = RENDERDOC_GetAPI(eRENDERDOC_API_Version_1_5_0, (void **)&rdoc_api);
			assert(ret == 1);
		}
		return rdoc_api;
	};
	static auto res = x();
	return res;
}
#endif

DEBUG_GET_ONCE_LOG_OPTION(log, "XRT_COMPOSITOR_LOG", U_LOGGING_INFO)

namespace details
{
template <auto Method, typename Result, typename... Args>
struct method_trait<Method, Result (wivrn::compositor::*)(Args...)>
{
	static Result magic(xrt_compositor * arg, Args... args)
	{
		return std::invoke(
		        Method,
		        static_cast<wivrn::compositor *>(reinterpret_cast<struct comp_base *>(arg)),
		        args...);
	}
};

} // namespace details

namespace
{
const comp_swapchain_image & get_layer_image(const comp_layer & layer, uint32_t swapchain_index, uint32_t image_index)
{
	return reinterpret_cast<struct comp_swapchain *>(comp_layer_get_swapchain(&layer, swapchain_index))->images[image_index];
}

std::array<vk::Format, 3> image_formats(int bit_depth)
{
	switch (bit_depth)
	{
		case 8:
			return {
			        vk::Format::eR8Unorm,
			        vk::Format::eR8G8Unorm,
			        vk::Format::eG8B8R82Plane420Unorm,
			};
		case 10:
			return {
			        vk::Format::eR16Unorm,
			        vk::Format::eR16G16Unorm,
			        vk::Format::eG10X6B10X6R10X62Plane420Unorm3Pack16,
			};
	}
	throw std::runtime_error(std::format("Unsupported bit depth {}", bit_depth));
}

std::array<wivrn::compositor::image, 2> make_images(wivrn::vk_bundle & vk, vk::CommandPool command_pool, std::span<wivrn::encoder_settings> encoders)
{
	auto formats = image_formats(encoders[0].bit_depth);

	vk::StructureChain image_info{
	        vk::ImageCreateInfo{
	                .flags = vk::ImageCreateFlagBits::eExtendedUsage | vk::ImageCreateFlagBits::eMutableFormat,
	                .imageType = vk::ImageType::e2D,
	                .format = formats.back(),
	                .extent = {
	                        .width = encoders[0].width,
	                        .height = encoders[0].height,
	                        .depth = 1,
	                },
	                .mipLevels = 1,
	                .arrayLayers = 3, // left, right then alpha
	                .samples = vk::SampleCountFlagBits::e1,
	                .usage = vk::ImageUsageFlagBits::eStorage | vk::ImageUsageFlagBits::eTransferSrc,
	        },
	        vk::ImageFormatListCreateInfo{
	                .viewFormatCount = formats.size(),
	                .pViewFormats = formats.data(),
	        },
	};
#if WIVRN_USE_VULKAN_ENCODE
	if (
	        std::get<vk::PhysicalDeviceVideoMaintenance1FeaturesKHR>(vk.feat).videoMaintenance1 and
	        std::ranges::contains(
	                encoders,
	                wivrn::encoder_vulkan,
	                &wivrn::encoder_settings::encoder_name))
	{
		image_info.get().flags |= vk::ImageCreateFlagBits::eVideoProfileIndependentKHR;
		image_info.get().usage |= vk::ImageUsageFlagBits::eVideoEncodeSrcKHR;
	}
#endif

	auto make_image = [&](int i) {
		vk::ImageViewUsageCreateInfo usage{
		        .usage = vk::ImageUsageFlagBits::eStorage,
		};
		image_allocation image{
		        vk.device,
		        image_info.get(),
		        VmaAllocationCreateInfo{.usage = VMA_MEMORY_USAGE_AUTO},
		        std::format("compositor YCbCr image {}", i),
		};
		vk::Image vk_image{image};
		return wivrn::compositor::image{
		        .image{std::move(image)},
		        .view_y{
		                vk.device,
		                {
		                        .pNext = &usage,
		                        .image = vk_image,
		                        .viewType = vk::ImageViewType::e2DArray,
		                        .format = formats[0],
		                        .subresourceRange = {
		                                .aspectMask = vk::ImageAspectFlagBits::ePlane0,
		                                .levelCount = 1,
		                                .layerCount = image_info.get().arrayLayers,
		                        },
		                },
		        },
		        .view_cbcr{
		                vk.device,
		                {
		                        .pNext = &usage,
		                        .image = vk_image,
		                        .viewType = vk::ImageViewType::e2DArray,
		                        .format = formats[1],
		                        .subresourceRange = {
		                                .aspectMask = vk::ImageAspectFlagBits::ePlane1,
		                                .levelCount = 1,
		                                .layerCount = image_info.get().arrayLayers,
		                        },
		                },
		        }};
	};

	return {make_image(0), make_image(1)};
}

vk::raii::Semaphore make_semaphore(wivrn::vk_bundle & vk)
{
	vk::raii::Semaphore res{
	        vk.device,
	        vk::StructureChain{
	                vk::SemaphoreCreateInfo{},
	                vk::SemaphoreTypeCreateInfo{
	                        .semaphoreType = vk::SemaphoreType::eTimeline,
	                },
	        }
	                .get(),
	};
	vk.name(res, "compositor semaphore");
	return res;
}

vk::Extent3D render_extent(const wivrn::from_headset::headset_info_packet & info)
{
	return {
	        .width = info.render_eye_width,
	        .height = info.render_eye_height,
	        .depth = 1,
	};
}

} // namespace

namespace wivrn
{

void compositor::timings::add(float us)
{
	int index = this->index;
	this->index = (this->index + 1) % values.size();
	values[index] = us;
}

xrt_result_t compositor::predict_frame(int64_t * out_frame_id,
                                       int64_t * out_wake_time_ns,
                                       int64_t * out_predicted_gpu_time_ns,
                                       int64_t * out_predicted_display_time_ns,
                                       int64_t * out_predicted_display_period_ns)
{
	int64_t frame_id = -1;
	int64_t wake_up_time_ns = 0;
	int64_t present_slop_ns = 0;
	int64_t desired_present_time_ns = 0;
	int64_t predicted_display_time_ns = 0;
	pacer.predict(
	        frame_id,
	        wake_up_time_ns,
	        desired_present_time_ns,
	        present_slop_ns,
	        predicted_display_time_ns);

	frame.waited.id = frame_id;
	frame.waited.desired_present_time_ns = desired_present_time_ns;
	frame.waited.present_slop_ns = present_slop_ns;
	frame.waited.predicted_display_time_ns = predicted_display_time_ns;

	*out_frame_id = frame_id;
	*out_wake_time_ns = wake_up_time_ns;
	*out_predicted_gpu_time_ns = desired_present_time_ns; // Not quite right but close enough.
	*out_predicted_display_time_ns = predicted_display_time_ns;
	*out_predicted_display_period_ns = pacer.get_frame_duration();
	return XRT_SUCCESS;
}

xrt_result_t compositor::mark_frame(int64_t frame_id,
                                    xrt_compositor_frame_point point,
                                    int64_t when_ns)
{
	switch (point)
	{
		case XRT_COMPOSITOR_FRAME_POINT_WOKE:
			session.dump_time("wake_up", frame_id, when_ns);
			return XRT_SUCCESS;
		default:
			assert(false);
	}
	return XRT_ERROR_VULKAN;
}

xrt_result_t compositor::layer_commit(xrt_graphics_sync_handle_t sync_handle)
{
	u_graphics_sync_unref(&sync_handle);

	// Move waited frame to rendering frame, clear waited.
	comp_frame_move_and_clear_locked(&frame.rendering, &frame.waited);

	U_LOG_IFL_D(log_level, "frame %ld commit %d layers", frame.rendering.id, layer_accum.layer_count);

	if (encode_request >= 0 // encoders have not picked up the previous frame
	    or not session.connected() or not session.get_offset())
	{
		comp_frame_clear_locked(&frame.rendering);
		return XRT_SUCCESS;
	}

	int i = acquire_image();
	if (i < 0)
	{
		comp_frame_clear_locked(&frame.rendering);
		return XRT_SUCCESS;
	}

#ifdef XRT_FEATURE_RENDERDOC
	if (auto r = renderdoc())
		r->StartFrameCapture(NULL, NULL);
#endif

	auto & view_info = images[i].view_info;
	images[i].frame_index = frame.rendering.id;
	view_info = {
	        .display_time = session.get_offset().to_headset(frame.rendering.predicted_display_time_ns),
	        .alpha = layer_accum.data.env_blend_mode == XRT_BLEND_MODE_ALPHA_BLEND,
	};

	session.dump_time("begin", frame.rendering.id, os_monotonic_get_ns());

	cmd_pool.reset();
	cmd.begin({.flags = vk::CommandBufferUsageFlagBits::eOneTimeSubmit});

	cmd.resetQueryPool(*query_pool, 0, 3);
	cmd.writeTimestamp(vk::PipelineStageFlagBits::eTopOfPipe, *query_pool, 0);

	bool flip_y = false;
	bool squashed = false;
	std::array<vk::ImageView, 2> src;
	std::array<xrt_rect, 2> src_rect;
	std::array<xrt_fov, 2> src_fov;

	beman::inplace_vector::inplace_vector<vk::ImageMemoryBarrier2, 3> image_barriers;

	// Check if we can pass a layer directly to foveation
	if (layer_accum.layer_count == 1 and
	    (layer_accum.layers[0].data.type == XRT_LAYER_PROJECTION or
	     layer_accum.layers[0].data.type == XRT_LAYER_PROJECTION_DEPTH))
	{
		const auto & layer = layer_accum.layers[0];
		for (int view = 0; view < 2; ++view)
		{
			const auto & data = (layer.data.type == XRT_LAYER_PROJECTION ? layer.data.proj.v : layer.data.depth.v)[view];
			src[view] = get_image_view(
			        &get_layer_image(layer, view, data.sub.image_index),
			        layer.data.flags,
			        data.sub.array_index);
			src_rect[view] = data.sub.rect;
			src_fov[view] = data.fov;
			flip_y = layer.data.flip_y;
			view_info.pose[view] = xrt_cast(data.pose);
			view_info.fov[view] = xrt_cast(data.fov);
		}
	}
	else
	{
		// no fast-path, squash layers
		squashed = true;
		std::array<xrt_pose, 2> poses;
		const auto extent = images[0].image.info().extent;
		std::tie(poses, src_fov, src_rect) = squasher.do_layers(
		        vk.device,
		        cmd,
		        session.get_hmd(),
		        pacer.get_frame_duration(),
		        frame.rendering,
		        layer_accum,
		        xrt_rect{.extent{.w = int(extent.width), .h = int(extent.height)}});

		src = squasher.get_views();

		for (int view = 0; view < 2; ++view)
		{
			view_info.pose[view] = xrt_cast(poses[view]);
			view_info.fov[view] = xrt_cast(src_fov[view]);
		}

		image_barriers.push_back(
		        vk::ImageMemoryBarrier2{
		                .srcStageMask = vk::PipelineStageFlagBits2::eComputeShader,
		                .srcAccessMask = vk::AccessFlagBits2::eShaderStorageWrite,
		                .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
		                .dstAccessMask = vk::AccessFlagBits2::eShaderSampledRead,
		                .oldLayout = vk::ImageLayout::eGeneral,
		                .newLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
		                .image = squasher.get_image(),
		                .subresourceRange = {
		                        .aspectMask = vk::ImageAspectFlagBits::eColor,
		                        .levelCount = 1,
		                        .layerCount = 2,
		                },
		        });
	}

	// No STAGE correction is applied to the pose stamped here, and applying one would be
	// a bug. The poses that reach this point never carried the correction in the first
	// place, by either route:
	//
	//   - The fast path takes the application's projection layer pose. The OpenXR state
	//     tracker has already run it through oxr_session_frame_end.c handle_space(), which
	//     re-expresses the layer relative to the head device by composing it with the
	//     INVERSE of that same head device located in the application's space. Both terms
	//     carry the tracking origin offset, so the offset cancels: what arrives is
	//     independent of the correction.
	//
	//   - The squash path reads wivrn_hmd::get_view_poses() directly, which returns the
	//     relation exactly as the client streamed it, before the space overseer applies
	//     the offset to anything.
	//
	// So the correction's ingress half -- parking the tracking origin, which is what holds
	// application content still across a STAGE change -- does its job without the view
	// pose ever picking it up. An egress "undo" therefore does not cancel anything; it
	// rotates the stamped pose by the accumulated correction. The client submits the
	// streamed frame as a world-space projection layer at that pose, so the layer turns
	// away from the head and uncovers a wedge of the display on one side, which reads as a
	// field of view clipped in the periphery. The wedge grows with every STAGE change the
	// session accumulates and only clears when the server restarts.
	log_stamped_fov(squashed, src_rect, session.stage_correction_active(), view_info);

	image_barriers.push_back(
	        vk::ImageMemoryBarrier2{
	                .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
	                .dstAccessMask = vk::AccessFlagBits2::eShaderStorageWrite,
	                .oldLayout = vk::ImageLayout::eUndefined,
	                .newLayout = vk::ImageLayout::eGeneral,
	                .image = images[i].image,
	                .subresourceRange = {
	                        .aspectMask = vk::ImageAspectFlagBits::eColor,
	                        .levelCount = 1,
	                        .layerCount = images[i].image.info().arrayLayers,
	                },
	        });

	cmd.pipelineBarrier2({
	        .imageMemoryBarrierCount = uint32_t(image_barriers.size()),
	        .pImageMemoryBarriers = image_barriers.data(),
	});
	image_barriers.clear();

	cmd.writeTimestamp(vk::PipelineStageFlagBits::eBottomOfPipe, *query_pool, 1);

	if (session.get_info().eye_gaze)
	{
		auto now = os_monotonic_get_ns();
		session.add_tracking_request(device_id::EYE_GAZE, frame.rendering.desired_present_time_ns, now, now);
	}
	view_info.foveation = foveation.foveate(
	        vk.device,
	        cmd,
	        images[i].view_y,
	        images[i].view_cbcr,
	        flip_y,
	        src,
	        src_rect,
	        src_fov,
	        view_info.alpha);

	for (auto & encoder: encoders)
	{
		if (encoder->stream_idx == 2 and not view_info.alpha)
			continue;
		else if (encoder->need_transfer or encoder->target_queue == vk.queue.family_index)
		{
			image_barriers.push_back(
			        vk::ImageMemoryBarrier2{
			                .srcStageMask = vk::PipelineStageFlagBits2KHR::eComputeShader,
			                .srcAccessMask = vk::AccessFlagBits2::eShaderStorageWrite,
			                .dstStageMask = vk::PipelineStageFlagBits2::eAllCommands,
			                .dstAccessMask = vk::AccessFlagBits2::eMemoryRead,
			                // For a queue-family ownership transfer in EXCLUSIVE
			                // sharing mode, the release barrier's old/new layout
			                // must match the encoder-side acquire. newLayout is
			                // the encoder's target_layout; per the VkImageMemoryBarrier2
			                // spec the layout transition is executed exactly once
			                // between the queues, so this single QFOT barrier covers
			                // both the queue-family transfer and the layout
			                // transition the encoder needs.
			                .oldLayout = vk::ImageLayout::eGeneral,
			                .newLayout = encoder->target_layout,
			                .srcQueueFamilyIndex = vk.queue.family_index,
			                .dstQueueFamilyIndex = encoder->target_queue,
			                .image = images[i].image,
			                .subresourceRange = {.aspectMask = vk::ImageAspectFlagBits::eColor,
			                                     .baseMipLevel = 0,
			                                     .levelCount = 1,
			                                     .baseArrayLayer = encoder->stream_idx,
			                                     .layerCount = 1},
			        });
		}
	}

	cmd.pipelineBarrier2({
	        .imageMemoryBarrierCount = uint32_t(image_barriers.size()),
	        .pImageMemoryBarriers = image_barriers.data(),
	});
	cmd.writeTimestamp(vk::PipelineStageFlagBits::eBottomOfPipe, *query_pool, 2);

	// A take reads the composited eye buffers here: after the squasher's
	// barrier has made them readable, and from the same views, in the same
	// layout, that the foveation pass was just given -- so the recording is
	// pre-foveation, and adds no access to anyone else's images. It is placed
	// after the last timestamp so it cannot show up inside the numbers the
	// compositor reports for its own work.
	const int64_t take_t_host_ns = os_monotonic_get_ns();
	const bool take_captured = take_record(take_t_host_ns, src, src_rect, flip_y);

	cmd.end();

	const vk::SemaphoreSubmitInfo sem_info{
	        .semaphore = *sem,
	        .value = ++sem_value,
	        .stageMask = vk::PipelineStageFlagBits2::eComputeShader,
	};

	{
		vk::CommandBufferSubmitInfo cmd_info{
		        .commandBuffer = cmd,
		};
		std::unique_lock lock{vk.queue.mutex};
		vk.queue.queue.submit2(vk::SubmitInfo2{
		        .commandBufferInfoCount = 1,
		        .pCommandBufferInfos = &cmd_info,
		        .signalSemaphoreInfoCount = 1,
		        .pSignalSemaphoreInfos = &sem_info,
		});
	}

	take_publish(take_captured, take_t_host_ns, view_info, sem_info);

	pacer.mark_timing_point(COMP_TARGET_TIMING_POINT_SUBMIT_END, frame.rendering.id, os_monotonic_get_ns());
	auto info = pacer.present_to_info(frame.rendering.desired_present_time_ns);

	for (auto & encoder: encoders)
	{
		if (encoder->stream_idx == 2 and not view_info.alpha)
			continue;
		encoder->present_image(
		        images[i].image,
		        sem_info,
		        info.frame_id);
	}

	auto j = encode_request.exchange(i);
	encode_request.notify_all();
	assert(j == -1);

#ifdef XRT_FEATURE_RENDERDOC
	if (auto r = renderdoc())
		r->EndFrameCapture(NULL, NULL);
#endif

	comp_frame_clear_locked(&frame.rendering);

	if (vk.device.waitSemaphores(vk::SemaphoreWaitInfo{
	                                     .semaphoreCount = 1,
	                                     .pSemaphores = &*sem,
	                                     .pValues = &sem_info.value,
	                             },
	                             U_TIME_1S_IN_NS) == vk::Result::eTimeout)
	{
		U_LOG_IFL_W(log_level, "compositor timeout");
	}
	else
	{
		auto [res, ts] = query_pool.getResults<uint64_t>(
		        0,
		        3,
		        3 * sizeof(uint64_t),
		        sizeof(uint64_t),
		        vk::QueryResultFlagBits::e64 | vk::QueryResultFlagBits::eWait);

		if (res == vk::Result::eSuccess)
		{
			static const auto period = vk.physical_device.getProperties().limits.timestampPeriod;
			squasher_times.add((ts[1] - ts[0]) * period / 1e3);
			foveation_times.add((ts[2] - ts[1]) * period / 1e3);
		}
	}

	// Now is a good point to garbage collect.
	comp_swapchain_shared_garbage_collect(&cscs);

	return XRT_SUCCESS;
}

xrt_result_t compositor::get_display_refresh_rate(float * hz)
{
	auto settings = session.get_settings();
	// there should not be rounding errors, hz must be one of the available refresh rates
	*hz = frame_rate * settings->fps_divider;
	assert(std::ranges::contains(session.get_info().available_refresh_rates, *hz));
	return XRT_SUCCESS;
}

xrt_result_t compositor::request_display_refresh_rate(float hz)
{
	requested_refresh_rate = hz;
	U_LOG_I("request refresh rate: %fHz", hz);
	if (hz > 0)
	{
		try
		{
			session.send_control(to_headset::refresh_rate_change{.hz = hz});
		}
		catch (std::exception & e)
		{
			U_LOG_W("refresh rate change failed: %s", e.what());
		}
	}
	return XRT_SUCCESS;
}

xrt_result_t compositor::get_view_config(
        xrt_compositor_native * self,
        xrt_view_type view_type,
        xrt_view_config * out_view_config)
{
	const auto & session = reinterpret_cast<compositor *>(self)->session;
	const auto extent = render_extent(session.get_info());
	switch (view_type)
	{
		case XRT_VIEW_TYPE_MONO:
			return XRT_ERROR_UNSUPPORTED_VIEW_TYPE;
		case XRT_VIEW_TYPE_STEREO:
			*out_view_config = {
			        .view_type = XRT_VIEW_TYPE_STEREO,
			        .view_count = 2,
			        .views = {}};
			for (auto & view: std::span(out_view_config->views, out_view_config->view_count))
			{
				view = {
				        .recommended = {
				                .width_pixels = extent.width,
				                .height_pixels = extent.height,
				                .sample_count = 1,
				        },
				        .max = {
				                .width_pixels = extent.width * 2u,
				                .height_pixels = extent.height * 2u,
				                .sample_count = 1,
				        },
				};
			}
			return XRT_SUCCESS;
	}
	return XRT_ERROR_UNSUPPORTED_VIEW_TYPE;
}

int compositor::acquire_image()
{
	for (auto [i, image]: std::ranges::enumerate_view(images))
	{
		if (not image.busy.exchange(true))
			return i;
	}
	return -1;
}

void compositor::encoder_work(std::stop_token tok)
{
	while (not tok.stop_requested())
	{
		auto req = encode_request.exchange(-1);
		if (req < 0)
		{
			encode_request.wait(req);
			continue;
		}

		assert(req < images.size());
		auto & image = images[req];

		try
		{
			for (auto & encoder: encoders)
			{
				if (encoder->stream_idx < 2 or image.view_info.alpha)
					encoder->encode(session, image.view_info, image.frame_index);
			}
		}
		catch (std::exception & e)
		{
			U_LOG_W("encode error: %s", e.what());
		}
		image.busy = false;
	}
}

bool compositor::stamp_geometry::operator==(const stamp_geometry & other) const
{
	const auto same_rect = [](const xrt_rect & a, const xrt_rect & b) {
		return a.offset.w == b.offset.w and a.offset.h == b.offset.h and
		       a.extent.w == b.extent.w and a.extent.h == b.extent.h;
	};
	return squashed == other.squashed and alpha == other.alpha and
	       stage_corrected == other.stage_corrected and
	       same_rect(src_rect[0], other.src_rect[0]) and same_rect(src_rect[1], other.src_rect[1]);
}

void compositor::log_stamped_fov(bool squashed,
                                 const std::array<xrt_rect, 2> & src_rect,
                                 bool stage_corrected,
                                 const to_headset::video_stream_data_shard::view_info_t & view_info)
{
	// The last word on what the client will reproject into. Everything before
	// this point can be argued about; this is the value that ships.
	const int64_t now_ns = os_monotonic_get_ns();

	for (size_t eye = 0; eye < 2; ++eye)
	{
		const auto & f = view_info.fov[eye];
		const fov4 stamped{f.angleLeft, f.angleRight, f.angleUp, f.angleDown};
		float delta_deg = 0;
		switch (stamped_fov_watches[eye].observe(stamped, now_ns, &delta_deg))
		{
			case fov_divergence_watch::report::none:
				break;
			case fov_divergence_watch::report::first: {
				const auto deg = to_degrees(stamped);
				U_LOG_W("[fov] stream: first stamped fov, eye %zu " WIVRN_FOV_FMT, eye, WIVRN_FOV_ARGS(deg));
				break;
			}
			case fov_divergence_watch::report::diverged: {
				const auto was = to_degrees(stamped_fov_watches[eye].reference_fov());
				const auto deg = to_degrees(stamped);
				U_LOG_W("[fov] stream: eye %zu stamped fov moved %.2f deg, first " WIVRN_FOV_FMT " -> now " WIVRN_FOV_FMT,
				        eye, delta_deg, WIVRN_FOV_ARGS(was), WIVRN_FOV_ARGS(deg));
				break;
			}
		}
	}

	// The fov alone does not say how much of the frame was actually drawn into.
	// Which path built it, the rect each eye was sampled from and whether the
	// frame carries alpha decide that, and all three can change mid-session --
	// a single projection layer takes the fast path and keeps the application's
	// own fov, while any extra layer squashes and may substitute the tracked one.
	const stamp_geometry geometry{
	        .squashed = squashed,
	        .alpha = view_info.alpha,
	        .stage_corrected = stage_corrected,
	        .src_rect = src_rect,
	};
	if (last_stamp_geometry and *last_stamp_geometry == geometry)
		return;

	last_stamp_geometry = geometry;
	U_LOG_W("[fov] stream: geometry %s alpha=%d stage_corrected=%d src rect L %dx%d+%d+%d R %dx%d+%d+%d, encoded %ux%u per eye",
	        squashed ? "squashed" : "fast-path",
	        int(view_info.alpha),
	        int(stage_corrected),
	        src_rect[0].extent.w, src_rect[0].extent.h, src_rect[0].offset.w, src_rect[0].offset.h,
	        src_rect[1].extent.w, src_rect[1].extent.h, src_rect[1].offset.w, src_rect[1].offset.h,
	        images[0].image.info().extent.width, images[0].image.info().extent.height);
}

bool compositor::take_record(int64_t t_host_ns,
                             std::array<vk::ImageView, 2> src,
                             const std::array<xrt_rect, 2> & src_rect,
                             bool flip_y)
{
	if (not hypxr_take::active()) [[likely]]
	{
		if (take_capture) [[unlikely]]
		{
			// The encoders close themselves, on their own threads.
			// Waiting for that before dropping the ring is what keeps
			// the frame thread from ever joining a thread that is
			// still blocked writing into ffmpeg: the compositor must
			// not wait on a muxer, not even once, not even while
			// stopping.
			if (not take_capture->closed())
				return false;
			take_capture.reset();
		}
		if (take) [[unlikely]]
		{
			take.reset();
			take_frame_index = 0;
			take_capture_refused = false;
			take_alpha_warned = false;
			take_swapchain_ids.clear();
			take_next_swapchain_id = 1;
		}
		return false;
	}

	if (not take)
	{
		// Once per take, never per frame.
		take = hypxr_take::current();
		if (not take)
			return false;
	}

	if (not take_capture and not take_capture_refused)
	{
		const auto render = render_extent(session.get_info());
		try
		{
			take_capture = std::make_unique<hypxr_take_capture>(
			        vk,
			        take,
			        vk::Extent2D{.width = render.width, .height = render.height});
		}
		catch (const std::exception & e)
		{
			// A take without an overlay is still a take: the pose
			// track and the audio are worth having on their own.
			take_capture_refused = true;
			take->note(std::string("overlay capture could not start: ") + e.what());
			U_LOG_W("[take] overlay capture could not start: %s", e.what());
		}
	}

	if (not take_capture or take_capture->closed())
		return false;

	// manifest.overlay.alpha says premultiplied, which is what the squash
	// path always produces and what OpenXR means when an application says
	// nothing. There is exactly one way for that to become a lie: the fast
	// path forwards the application's image untouched, and WiVRn never reads
	// the unpremultiplied bit there, so an application that sets it -- and
	// asks for its alpha to be used at all -- streams straight alpha under a
	// manifest that claims otherwise. It is a narrow case and arguably a
	// WiVRn bug in its own right, but a bundle that quietly misdescribes its
	// own pixels is worse than one that says it noticed.
	if (not take_alpha_warned and
	    layer_accum.layer_count == 1 and
	    (layer_accum.layers[0].data.flags & XRT_LAYER_COMPOSITION_UNPREMULTIPLIED_ALPHA_BIT) and
	    (layer_accum.layers[0].data.flags & XRT_LAYER_COMPOSITION_BLEND_TEXTURE_SOURCE_ALPHA_BIT)) [[unlikely]]
	{
		take_alpha_warned = true;
		take->note("the application submitted a single projection layer with unpremultiplied alpha; "
		           "the fast path forwards it unconverted, so overlay.alpha reads premultiplied but "
		           "those frames are straight");
		U_LOG_W("[take] unpremultiplied alpha on the fast path: overlay.alpha is not true for these frames");
	}

	return take_capture->record(vk.device, cmd, t_host_ns, src, src_rect, flip_y);
}

uint32_t compositor::take_swapchain_id(const void * swapchain)
{
	if (not swapchain)
		return 0;
	auto [it, inserted] = take_swapchain_ids.emplace(swapchain, take_next_swapchain_id);
	if (inserted)
		++take_next_swapchain_id;
	return it->second;
}

void compositor::take_publish(bool captured,
                              int64_t t_host_ns,
                              const to_headset::video_stream_data_shard::view_info_t & view_info,
                              const vk::SemaphoreSubmitInfo & sem_info)
{
	if (not take) [[likely]]
		return;

	if (captured and take_capture)
		take_capture->submit_readback(*sem, sem_info.value);

	take_telemetry_record record;
	record.t_host_ns = t_host_ns;
	record.frame = take_frame_index++;
	for (size_t eye = 0; eye < 2; ++eye)
	{
		const auto & pose = view_info.pose[eye];
		const auto & fov = view_info.fov[eye];
		record.eyes[eye] = take_eye{
		        .pose = {
		                .pos = {pose.position.x, pose.position.y, pose.position.z},
		                .quat = {pose.orientation.x, pose.orientation.y, pose.orientation.z, pose.orientation.w},
		        },
		        .fov = {
		                .l = fov.angleLeft,
		                .r = fov.angleRight,
		                .u = fov.angleUp,
		                .d = fov.angleDown,
		        },
		};
	}
	// The head the eyes and the quads hang off. Taken from the same call the
	// squash path makes, at the same predicted display time, so head and eyes
	// describe one instant rather than two.
	{
		xrt_space_relation head{};
		std::array<xrt_fov, 2> fovs{};
		std::array<xrt_pose, 2> poses{};
		if (session.get_hmd().get_view_poses(nullptr,
		                                     frame.rendering.predicted_display_time_ns,
		                                     XRT_VIEW_TYPE_STEREO,
		                                     poses.size(),
		                                     &head,
		                                     fovs.data(),
		                                     poses.data()) == XRT_SUCCESS)
		{
			record.head = take_pose{
			        .pos = {head.pose.position.x, head.pose.position.y, head.pose.position.z},
			        .quat = {head.pose.orientation.x, head.pose.orientation.y, head.pose.orientation.z, head.pose.orientation.w},
			};
		}
	}

	// Grade B: what the frame was made of, not just what it came out looking
	// like. Tiny next to the pixels, and the only thing that will let the
	// offline compositor re-render these layers itself at any resolution
	// instead of reprojecting the matte they were baked into. A quad pose
	// that is not recorded on the frame it belonged to cannot be recovered
	// from anything else in the bundle.
	for (uint32_t i = 0; i < layer_accum.layer_count; ++i)
	{
		const auto & layer = layer_accum.layers[i];
		if (layer.data.type != XRT_LAYER_QUAD)
			continue;

		const auto & q = layer.data.quad;
		auto visibility = take_eye_visibility::none;
		switch (q.visibility)
		{
			case XRT_LAYER_EYE_VISIBILITY_BOTH:
				visibility = take_eye_visibility::both;
				break;
			case XRT_LAYER_EYE_VISIBILITY_LEFT_BIT:
				visibility = take_eye_visibility::left;
				break;
			case XRT_LAYER_EYE_VISIBILITY_RIGHT_BIT:
				visibility = take_eye_visibility::right;
				break;
			case XRT_LAYER_EYE_VISIBILITY_NONE:
				break;
		}

		record.quads.push_back(take_quad{
		        .index = i,
		        // Nothing in an OpenXR composition layer names it, so
		        // there is nothing truthful to put here yet.
		        .name = std::nullopt,
		        .pose = {
		                .pos = {q.pose.position.x, q.pose.position.y, q.pose.position.z},
		                .quat = {q.pose.orientation.x, q.pose.orientation.y, q.pose.orientation.z, q.pose.orientation.w},
		        },
		        .size = {q.size.x, q.size.y},
		        .visibility = visibility,
		        // Which way the pose is meant to be read: locked to the
		        // head, or re-anchored to where the head actually is.
		        .view_space = is_layer_view_space(&layer.data),
		        .swapchain = take_swapchain_id(comp_layer_get_swapchain(&layer, 0)),
		        .image = q.sub.image_index,
		        .array_layer = q.sub.array_index,
		        .rect = {q.sub.rect.offset.w, q.sub.rect.offset.h, q.sub.rect.extent.w, q.sub.rect.extent.h},
		});
	}

	if (const auto correction = session.stage_correction_snapshot())
	{
		record.stage_correction = take_pose{
		        .pos = {correction->position.x, correction->position.y, correction->position.z},
		        .quat = {correction->orientation.x, correction->orientation.y, correction->orientation.z, correction->orientation.w},
		};
	}
	record.alpha_blend = view_info.alpha;
	record.dropped = not captured;

	take->push_telemetry(std::move(record));
}

void compositor::send_video_stream_description()

{
	to_headset::video_stream_description desc{
	        .width = uint16_t(images[0].image.info().extent.width),
	        .height = uint16_t(images[0].image.info().extent.height),
	        .frame_rate = settings[0].fps,
	};
	get_display_refresh_rate(&desc.refresh_rate);
	static_assert(std::tuple_size_v<decltype(settings)> == std::tuple_size_v<decltype(desc.codec)>);
	std::ranges::transform(settings, desc.codec.begin(), &encoder_settings::codec);

	U_LOG_W("[fov] stream setup: %ux%u per eye at %.1f Hz, refresh %.1f Hz",
	        desc.width, desc.height, desc.frame_rate, desc.refresh_rate);

	session.send_control(std::move(desc));
}

compositor::compositor(wivrn_session & session) :
        comp_base{
                .base = {
                        .base = {
                                .info{},
                                .begin_session = method_pointer<&compositor::begin_session>,
                                .end_session = method_pointer<&compositor::end_session>,
                                .predict_frame = method_pointer<&compositor::predict_frame>,
                                .mark_frame = method_pointer<&compositor::mark_frame>,
                                .begin_frame = method_pointer<&compositor::begin_frame>,
                                .discard_frame = method_pointer<&compositor::discard_frame>,
                                .layer_commit = method_pointer<&compositor::layer_commit>,
                                .get_display_refresh_rate = method_pointer<&compositor::get_display_refresh_rate>,
                                .request_display_refresh_rate = method_pointer<&compositor::request_display_refresh_rate>,
                                .destroy = method_pointer<&compositor::destroy>,
                        },
                },
        },
        log_level(debug_get_log_option_log()),
        session(session),
        cmd_pool(vk.device, vk::CommandPoolCreateInfo{
                                    .flags = vk::CommandPoolCreateFlagBits::eTransient,
                                    .queueFamilyIndex = vk.queue.family_index,
                            }),
        query_pool(vk.device, vk::QueryPoolCreateInfo{
                                      .queryType = vk::QueryType::eTimestamp,
                                      .queryCount = 3,
                              }),
        settings(get_encoder_settings(vk, session)),
        images{make_images(vk, cmd_pool, settings)},
        cmd{std::move(vk.device.allocateCommandBuffers({.commandPool = *cmd_pool, .commandBufferCount = 1})[0])},
        sem{make_semaphore(vk)},
        frame_rate(settings[0].fps),
        pacer(U_TIME_1S_IN_NS / frame_rate),
        squasher(vk, render_extent(session.get_info())),
        foveation(vk, images[0].image.info().extent)
{
	comp_base * c_base = this;
	// Ensure we can safely cast pointers
	assert(intptr_t(&base) == intptr_t(this));
	auto res = vk_init_from_given(
	        &c_base->vk,
	        (PFN_vkGetInstanceProcAddr)vk.instance.getProcAddr("vkGetInstanceProcAddr"),
	        *vk.instance,
	        *vk.physical_device,
	        *vk.device,
	        vk.queue.family_index,
	        0,
	        vk.has_device_ext(VK_KHR_EXTERNAL_FENCE_FD_EXTENSION_NAME),
	        vk.has_device_ext(VK_KHR_EXTERNAL_SEMAPHORE_FD_EXTENSION_NAME),
	        std::get<vk::PhysicalDeviceVulkan12Features>(vk.feat).timelineSemaphore,
	        true, // in Vulkan 1.2
	        // Needed to allocate swapchain images a client on another GPU can import.
	        vk.has_device_ext(VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME) and
	                vk.has_device_ext(VK_EXT_IMAGE_DRM_FORMAT_MODIFIER_EXTENSION_NAME),
	        vk.has_instance_ext(VK_EXT_DEBUG_UTILS_EXTENSION_NAME),
	        log_level);
	vk::detail::resultCheck(vk::Result(res), "vk_init_from_given");

	// vk_init_from_given assumes a graphics queue was provided
	c_base->vk.graphics_queue = nullptr;

	// Monado submits to the main queue from IPC client threads under
	// main_queue->mutex: our own submissions must take the same lock.
	vk::detail::resultCheck(vk::Result(vk_init_mutex(&c_base->vk)), "vk_init_mutex");
	if (c_base->vk.main_queue)
		vk.queue.mutex.share(c_base->vk.main_queue->mutex.mutex);

	{
		comp_vulkan_formats formats{};
		comp_vulkan_formats_check(&c_base->vk, &formats);
		comp_vulkan_formats_copy_to_info(&formats, &base.base.info);
		comp_vulkan_formats_log(log_level, &formats);

		if (vk.cross_device)
			narrow_formats_to_cross_device(&c_base->vk);
	}

	comp_base_init(this);

	// Tie the lifetimes of swapchains to Vulkan.
	xrt_result_t xret = comp_swapchain_shared_init(&cscs, &c_base->vk);
	if (xret != XRT_SUCCESS)
		throw std::runtime_error("comp_swapchain_shared_init failed");

	print_encoders(settings);
	for (auto [i, settings]: std::ranges::enumerate_view(settings))
		encoders[i] = video_encoder::create(vk, settings, i);
	send_video_stream_description();

	u_var_add_root(this, "Compositor", false);
	u_var_add_f32_timing(this, &squasher_times.var, "layers processing");
	u_var_add_f32_timing(this, &foveation_times.var, "foveation");

	// Start the thread after everything is initialized
	encoder_thread = std::jthread{[&](std::stop_token t) { encoder_work(t); }};
}

compositor::~compositor()
{
	// Before anything else: the take's GPU ring points at this device, and
	// its own threads have to have closed the eye files before the bundle
	// can be finished. Dropping it here is what tells a running take that
	// the streaming session is gone.
	take_capture.reset();
	take.reset();

	u_var_remove_root(this);
	encoder_thread.request_stop();
	encode_request = -2;
	encode_request.notify_all();
	comp_base * c_base = this;
	comp_swapchain_shared_garbage_collect(&cscs);
	comp_swapchain_shared_destroy(&cscs, &c_base->vk);
	comp_base_fini(this);
}

void compositor::narrow_formats_to_cross_device(::vk_bundle * monado_vk)
{
	auto & info = base.base.info;

	auto get_instance_proc_addr = (PFN_vkGetInstanceProcAddr)vk.instance.getProcAddr("vkGetInstanceProcAddr");

	// Which usage a format is evaluated for, kept in step with Monado's own list.
	auto usage_bits_for = [](VkFormat format) -> xrt_swapchain_usage_bits {
#define WIVRN_IS_COLOR(FORMAT)            \
	if (format == VK_FORMAT_##FORMAT) \
		return XRT_SWAPCHAIN_USAGE_COLOR;
#define WIVRN_IS_DS(FORMAT)               \
	if (format == VK_FORMAT_##FORMAT) \
		return XRT_SWAPCHAIN_USAGE_DEPTH_STENCIL;
		VK_CSCI_FORMATS(WIVRN_IS_COLOR, WIVRN_IS_DS, WIVRN_IS_DS, WIVRN_IS_DS)
#undef WIVRN_IS_COLOR
#undef WIVRN_IS_DS
		return XRT_SWAPCHAIN_USAGE_COLOR;
	};

	std::string kept_names;
	std::string dropped_names;
	uint32_t kept = 0;

	/*
	 * The tightest array-layer limit over the formats that survive. Reported
	 * rather than enforced here: the swapchain the limit would reject is
	 * created by the client, on the device that imposes the limit, and that
	 * is where it is refused -- with a message naming the property, instead
	 * of a format list that quietly cannot honour what it advertises.
	 */
	uint32_t max_array_layers = UINT32_MAX;

	for (uint32_t i = 0; i < info.format_count; ++i)
	{
		const auto format = VkFormat(info.formats[i]);
		const auto bits = usage_bits_for(format);
		const auto usage = vk_csci_get_image_usage_flags(monado_vk, format, bits);

		const auto agreement = xg_agree_on_format(*vk.instance,
		                                          get_instance_proc_addr,
		                                          *vk.physical_device,
		                                          vk.client_physical_device,
		                                          format,
		                                          usage);

		if (agreement.supported)
		{
			info.formats[kept++] = info.formats[i];
			max_array_layers = std::min(max_array_layers, agreement.max_array_layers);
			kept_names += std::format("\n\t{} (up to {} array layer(s))",
			                          vk_format_string(format),
			                          agreement.max_array_layers);
		}
		else
		{
			dropped_names += std::format("\n\t{}: rejected by {}",
			                             vk_format_string(format),
			                             agreement.rejected_by);
		}
	}

	info.format_count = kept;

	U_LOG_IFL_I(log_level,
	            "Swapchain formats both GPUs can share:%s",
	            kept_names.empty() ? "\n\tnone" : kept_names.c_str());

	if (not dropped_names.empty())
		U_LOG_IFL_W(log_level,
		            "Swapchain formats withdrawn because the two GPUs cannot share them:%s",
		            dropped_names.c_str());

	if (kept == 0)
		throw std::runtime_error(
		        "The compositor's GPU and the configured client GPU have no swapchain format in common. "
		        "Check the client-gpu setting; no OpenXR application can run in this configuration.");

	if (max_array_layers < 2)
		U_LOG_IFL_W(log_level,
		            "These two GPUs can share at most %u swapchain array layer(s), so multiview "
		            "swapchains will be refused. Applications that submit one texture per eye are "
		            "unaffected.",
		            max_array_layers);
}

xrt_system_compositor_info compositor::sys_info() const
{
	const auto & info = session.get_info();
	auto [prop, dev_id] = vk.physical_device.getProperties2<vk::PhysicalDeviceProperties2, vk::PhysicalDeviceIDProperties>();
	xrt_system_compositor_info res{
	        .view_type_count = 1,
	        .view_types = {
	                XRT_VIEW_TYPE_STEREO,
	        },
	        .max_layers = squasher.max_layers(prop.properties),
	        .supported_blend_modes = {
	                XRT_BLEND_MODE_OPAQUE,
	                XRT_BLEND_MODE_ALPHA_BLEND,
	        },
	        .supported_blend_mode_count = uint8_t(1 + info.passthrough),
	        .refresh_rate_count = std::min<uint32_t>(info.available_refresh_rates.size(), std::size(res.refresh_rates_hz)),
	        .supports_fov_mutable = true,
	};

	/*
	 * These two are not the same question and stopped having the same
	 * answer. The first is the device this process renders on; the second is
	 * the device an OpenXR client is told to render on, which the
	 * "client-gpu" configuration key may point elsewhere.
	 *
	 * Everything cross-device downstream -- how the compositor allocates
	 * swapchain images, how the client imports them, which per frame sync
	 * path is negotiated, which queue family owns an image between the two
	 * -- is decided by a client comparing its own device's UUID against the
	 * first of these. Publishing both correctly on every path, including the
	 * ordinary path where they are equal, is therefore what makes that
	 * comparison mean anything.
	 */
	std::ranges::copy(vk.compositor_device_uuid, res.compositor_vk_deviceUUID.data);
	std::ranges::copy(vk.client_device_uuid, res.client_vk_deviceUUID.data);

	// The compositor's device is what dev_id was read from; agreeing is not optional.
	assert(std::ranges::equal(dev_id.deviceUUID, vk.compositor_device_uuid));
	std::ranges::copy(std::span(info.available_refresh_rates).subspan(0, res.refresh_rate_count), res.refresh_rates_hz);
	return res;
}

void compositor::set_bitrate(uint32_t bitrate)
{
	for (auto & encoder: encoders)
		encoder->set_bitrate(bitrate);
}

void compositor::set_framerate(float hz)
{
	if (frame_rate.exchange(hz) == hz)
		return;
	U_LOG_IFL_D(log_level, "Framerate change from %.0f to %.0f", frame_rate.load(), hz);
	pacer.set_frame_duration(U_TIME_1S_IN_NS / hz);
	for (auto & encoder: encoders)
		encoder->set_framerate(hz);
}

void compositor::update_tracking(const from_headset::tracking & tracking)
{
	foveation.update_tracking(tracking);
}

void compositor::update_foveation_center_override(const from_headset::override_foveation_center & center)
{
	foveation.update_foveation_center_override(center);
}

void compositor::resume()
{
	for (auto & encoder: encoders)
		encoder->reset();
	send_video_stream_description();
}

void compositor::on_feedback(const from_headset::feedback & feedback, const clock_offset & o)
{
	uint8_t stream = feedback.stream_index;
	if (stream >= encoders.size())
		return;
	encoders[stream]->on_feedback(feedback);
	if (not o)
		return;
	pacer.on_feedback(feedback, o);
}

} // namespace wivrn
