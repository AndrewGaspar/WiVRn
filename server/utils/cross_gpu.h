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

/*!
 * @file
 * @brief Choosing, and agreeing with, a GPU other than the compositor's.
 *
 * Two questions, both answerable from physical devices alone, which is why they
 * live apart from the compositor: which device does the "client-gpu"
 * configuration key name, and what can that device and the compositor's device
 * both do with a swapchain image they have to share.
 *
 * The interface is deliberately plain C over raw Vulkan handles and a loader
 * entry point, so that the cross-GPU test harness -- which has no WiVRn
 * compositor, no VkDevice on either side, and is written in C -- exercises the
 * same code the server runs rather than a second copy of it.
 */

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <vulkan/vulkan.h>

#ifdef __cplusplus
extern "C"
{
#endif

	/*!
	 * A physical device, described the way the logs and the error messages do.
	 */
	struct xg_gpu_description
	{
		VkPhysicalDevice device;
		uint8_t uuid[VK_UUID_SIZE];
		char name[VK_MAX_PHYSICAL_DEVICE_NAME_SIZE];
		//! "/dev/dri/renderD128", or empty when the driver reports no render node.
		char render_node[32];
		//! "/dev/dri/card1", or empty when the driver reports no primary node.
		char primary_node[32];
	};

	/*!
	 * Describe one physical device.
	 *
	 * @return false only if @p device is not one of @p instance's.
	 */
	bool
	xg_describe_gpu(VkInstance instance,
	                PFN_vkGetInstanceProcAddr get_instance_proc_addr,
	                VkPhysicalDevice device,
	                struct xg_gpu_description * out_description);

	/*!
	 * Resolve the "client-gpu" configuration key to a physical device.
	 *
	 * Accepted spellings of @p spec, in the order they are tried:
	 *
	 * - a DRM node path, `/dev/dri/renderD128` or `/dev/dri/card1`;
	 * - the bare node name, `renderD128` or `card1`;
	 * - a device UUID as 32 hexadecimal digits, with `-`, `:` and spaces ignored
	 *   and case ignored, which is what Vulkan tools and this project's logs print.
	 *
	 * A NULL or empty @p spec resolves to @p compositor_device, so that a
	 * configuration which does not mention a client GPU behaves exactly as it did
	 * before the key existed.
	 *
	 * On failure @p out_error is filled with a message naming every device this
	 * VkInstance can see, because the usual cause is that the wanted one is not
	 * among them -- an ICD filter such as VK_DRIVER_FILES, most often.
	 */
	bool
	xg_resolve_client_gpu(VkInstance instance,
	                      PFN_vkGetInstanceProcAddr get_instance_proc_addr,
	                      VkPhysicalDevice compositor_device,
	                      const char * spec,
	                      struct xg_gpu_description * out_description,
	                      char * out_error,
	                      size_t error_size);

	/*!
	 * What a pair of devices can agree on for one swapchain format.
	 */
	struct xg_format_agreement
	{
		//! Both devices can share an image of this format as a LINEAR dma-buf.
		bool supported;
		//! The smaller of the two devices' array-layer limits; 0 when unsupported.
		uint32_t max_array_layers;
		//! Which side said no, for the log line. Never NULL.
		const char * rejected_by;
	};

	/*!
	 * Can the compositor's device export, and the client's device import, an image
	 * of this format and usage as a dma-buf with a LINEAR DRM format modifier?
	 *
	 * This is the question the advertised swapchain format list should have been
	 * answering all along for a cross-device client. The list is otherwise built by
	 * asking one device about `VK_IMAGE_TILING_OPTIMAL` and an opaque handle type,
	 * which is neither the tiling nor the handle type such a swapchain uses, and
	 * says nothing whatever about the device that has to import it.
	 *
	 * @p usage is the image usage the compositor would allocate with; the caller
	 * computes it, since deriving it from swapchain usage bits is the compositor's
	 * business and not this file's.
	 *
	 * Passing the same handle for both devices is meaningful and supported: it asks
	 * whether a device can share with itself, which is what the same-device
	 * regression case in the harness checks.
	 */
	struct xg_format_agreement
	xg_agree_on_format(VkInstance instance,
	                   PFN_vkGetInstanceProcAddr get_instance_proc_addr,
	                   VkPhysicalDevice server_device,
	                   VkPhysicalDevice client_device,
	                   VkFormat format,
	                   VkImageUsageFlags usage);

#ifdef __cplusplus
}
#endif
