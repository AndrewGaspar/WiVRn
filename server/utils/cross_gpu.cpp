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

#include "cross_gpu.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <string>
#include <string_view>
#include <vector>

namespace
{

/*!
 * The only modifier every driver pair measured on a heterogeneous machine has
 * in common. The compositor allocates cross-device swapchain images with
 * exactly this one, so it is the only one worth agreeing about.
 *
 * Spelled out rather than included from drm_fourcc.h: this file is linked into
 * a test harness that has no libdrm.
 */
constexpr uint64_t drm_format_mod_linear = 0;

struct instance_functions
{
	PFN_vkEnumeratePhysicalDevices enumerate;
	PFN_vkGetPhysicalDeviceProperties2 properties2;
	PFN_vkGetPhysicalDeviceImageFormatProperties2 image_format_properties2;

	bool complete() const
	{
		return enumerate && properties2 && image_format_properties2;
	}
};

instance_functions
load(VkInstance instance, PFN_vkGetInstanceProcAddr get_instance_proc_addr)
{
	instance_functions fn{};
	if (get_instance_proc_addr == nullptr)
		return fn;

	auto get = [&](const char * name) { return get_instance_proc_addr(instance, name); };

	fn.enumerate = reinterpret_cast<PFN_vkEnumeratePhysicalDevices>(get("vkEnumeratePhysicalDevices"));
	fn.properties2 = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties2>(get("vkGetPhysicalDeviceProperties2"));
	fn.image_format_properties2 = reinterpret_cast<PFN_vkGetPhysicalDeviceImageFormatProperties2>(
	        get("vkGetPhysicalDeviceImageFormatProperties2"));

	// Vulkan 1.0 spelling, in case the instance was created at that version.
	if (not fn.properties2)
		fn.properties2 = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties2>(
		        get("vkGetPhysicalDeviceProperties2KHR"));
	if (not fn.image_format_properties2)
		fn.image_format_properties2 = reinterpret_cast<PFN_vkGetPhysicalDeviceImageFormatProperties2>(
		        get("vkGetPhysicalDeviceImageFormatProperties2KHR"));

	return fn;
}

std::vector<VkPhysicalDevice>
enumerate(const instance_functions & fn, VkInstance instance)
{
	uint32_t count = 0;
	if (fn.enumerate(instance, &count, nullptr) != VK_SUCCESS or count == 0)
		return {};

	std::vector<VkPhysicalDevice> devices(count);
	if (fn.enumerate(instance, &count, devices.data()) != VK_SUCCESS)
		return {};

	devices.resize(count);
	return devices;
}

void describe(const instance_functions & fn, VkPhysicalDevice device, xg_gpu_description & out)
{
	out = {};
	out.device = device;

	VkPhysicalDeviceDrmPropertiesEXT drm{
	        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRM_PROPERTIES_EXT,
	};
	VkPhysicalDeviceIDProperties id{
	        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES,
	        .pNext = &drm,
	};
	VkPhysicalDeviceProperties2 props{
	        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2,
	        .pNext = &id,
	};

	fn.properties2(device, &props);

	std::memcpy(out.uuid, id.deviceUUID, VK_UUID_SIZE);
	std::snprintf(out.name, sizeof(out.name), "%s", props.properties.deviceName);

	/*
	 * VK_EXT_physical_device_drm is not universal. When it is absent the
	 * chained struct comes back zeroed, which reads as "no nodes" -- the
	 * honest answer, and the UUID spelling still resolves such a device.
	 */
	if (drm.hasRender)
		std::snprintf(out.render_node, sizeof(out.render_node), "/dev/dri/renderD%lld", static_cast<long long>(drm.renderMinor));
	if (drm.hasPrimary)
		std::snprintf(out.primary_node, sizeof(out.primary_node), "/dev/dri/card%lld", static_cast<long long>(drm.primaryMinor));
}

std::string
uuid_to_hex(const uint8_t (&uuid)[VK_UUID_SIZE])
{
	std::string out;
	out.reserve(VK_UUID_SIZE * 2);
	for (uint8_t byte: uuid)
	{
		char buf[3];
		std::snprintf(buf, sizeof(buf), "%02x", byte);
		out += buf;
	}
	return out;
}

//! Lower-case, with the separators people put in UUIDs removed.
std::string
canonical_uuid_spelling(std::string_view spec)
{
	std::string out;
	for (char c: spec)
	{
		if (c == '-' or c == ':' or c == ' ' or c == '\t')
			continue;
		out += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
	}
	return out;
}

bool is_hex_uuid(const std::string & canonical)
{
	return canonical.size() == VK_UUID_SIZE * 2 and
	       std::ranges::all_of(canonical, [](char c) { return std::isxdigit(static_cast<unsigned char>(c)); });
}

bool matches(const xg_gpu_description & gpu, const std::string & spec, const std::string & canonical)
{
	if (is_hex_uuid(canonical) and canonical == uuid_to_hex(gpu.uuid))
		return true;

	for (const char * node: {gpu.render_node, gpu.primary_node})
	{
		if (node[0] == '\0')
			continue;

		if (spec == node)
			return true;

		// The bare node name, "renderD128", as the logs abbreviate it.
		const std::string_view full{node};
		const auto slash = full.rfind('/');
		if (slash != std::string_view::npos and spec == full.substr(slash + 1))
			return true;
	}

	return false;
}

void write_error(char * out_error, size_t error_size, const std::string & message)
{
	if (out_error == nullptr or error_size == 0)
		return;

	std::snprintf(out_error, error_size, "%s", message.c_str());
}

std::string
describe_candidates(const std::vector<xg_gpu_description> & gpus)
{
	std::string listing;
	for (const auto & gpu: gpus)
	{
		listing += "\n\t";
		listing += gpu.name;
		listing += "\n\t    uuid: ";
		listing += uuid_to_hex(gpu.uuid);
		if (gpu.render_node[0] != '\0')
		{
			listing += "\n\t    render node: ";
			listing += gpu.render_node;
		}
		if (gpu.primary_node[0] != '\0')
		{
			listing += "\n\t    primary node: ";
			listing += gpu.primary_node;
		}
	}
	return listing;
}

} // namespace

bool xg_describe_gpu(VkInstance instance,
                     PFN_vkGetInstanceProcAddr get_instance_proc_addr,
                     VkPhysicalDevice device,
                     struct xg_gpu_description * out_description)
{
	if (out_description == nullptr)
		return false;

	const auto fn = load(instance, get_instance_proc_addr);
	if (not fn.complete() or device == VK_NULL_HANDLE)
		return false;

	describe(fn, device, *out_description);
	return true;
}

bool xg_resolve_client_gpu(VkInstance instance,
                           PFN_vkGetInstanceProcAddr get_instance_proc_addr,
                           VkPhysicalDevice compositor_device,
                           const char * spec,
                           struct xg_gpu_description * out_description,
                           char * out_error,
                           size_t error_size)
{
	if (out_description == nullptr)
		return false;

	const auto fn = load(instance, get_instance_proc_addr);
	if (not fn.complete())
	{
		write_error(out_error, error_size, "Could not load the Vulkan entry points needed to enumerate GPUs");
		return false;
	}

	/*
	 * No key, no change: the client is told to use the compositor's own
	 * device, the two UUIDs come out equal, and nothing downstream ever
	 * takes a cross-device path. This is the case every existing
	 * installation is in and it must stay bit-identical.
	 */
	const bool unset = spec == nullptr or spec[0] == '\0';
	if (unset)
	{
		describe(fn, compositor_device, *out_description);
		return true;
	}

	const std::string wanted{spec};
	const std::string canonical = canonical_uuid_spelling(wanted);

	std::vector<xg_gpu_description> gpus;
	for (VkPhysicalDevice device: enumerate(fn, instance))
	{
		xg_gpu_description gpu{};
		describe(fn, device, gpu);
		gpus.push_back(gpu);
	}

	if (gpus.empty())
	{
		write_error(out_error, error_size, "No Vulkan physical device to resolve \"" + wanted + "\" against");
		return false;
	}

	std::vector<const xg_gpu_description *> found;
	for (const auto & gpu: gpus)
	{
		if (matches(gpu, wanted, canonical))
			found.push_back(&gpu);
	}

	if (found.empty())
	{
		write_error(out_error, error_size, "client-gpu \"" + wanted + "\" matches none of the GPUs this process can see. Give a DRM node path "
		                                                              "(/dev/dri/renderD128), a node name (renderD128), or a 32 hex digit device "
		                                                              "UUID. Note that an ICD filter such as VK_DRIVER_FILES will hide devices "
		                                                              "from this list." +
		                                           describe_candidates(gpus));
		return false;
	}

	/*
	 * Two devices answering to one name means the spelling was ambiguous --
	 * two ICDs exposing the same physical GPU, most plausibly. Picking one
	 * silently would decide which driver renders the game by enumeration
	 * order, so it is refused and the UUIDs, which are unambiguous, are
	 * offered instead.
	 */
	if (found.size() > 1)
	{
		write_error(out_error, error_size, "client-gpu \"" + wanted + "\" matches " + std::to_string(found.size()) + " GPUs. Name one by its device UUID instead." + describe_candidates(gpus));
		return false;
	}

	*out_description = *found.front();
	return true;
}

struct xg_format_agreement
xg_agree_on_format(VkInstance instance,
                   PFN_vkGetInstanceProcAddr get_instance_proc_addr,
                   VkPhysicalDevice server_device,
                   VkPhysicalDevice client_device,
                   VkFormat format,
                   VkImageUsageFlags usage)
{
	xg_format_agreement result{
	        .supported = false,
	        .max_array_layers = 0,
	        .rejected_by = "the Vulkan loader",
	};

	const auto fn = load(instance, get_instance_proc_addr);
	if (not fn.complete() or server_device == VK_NULL_HANDLE or client_device == VK_NULL_HANDLE)
		return result;

	/*
	 * An empty usage means the caller's usage helper already found the format
	 * unusable and said so. Asking Vulkan about an image with no usage is
	 * invalid, and the answer is known anyway.
	 */
	if (usage == 0)
	{
		result.rejected_by = "the compositor's GPU, which supports no usage for it";
		return result;
	}

	/*!
	 * One side of the question: can this device do @p feature to a LINEAR
	 * dma-buf image of this format, and how many array layers of it?
	 *
	 * Asked with the tiling and the handle type such an image really has.
	 * The list this replaces asks about OPTIMAL tiling and an opaque handle,
	 * which for a shared image is a question about a different image.
	 */
	auto ask = [&](VkPhysicalDevice device,
	               VkExternalMemoryFeatureFlagBits feature,
	               uint32_t & out_max_array_layers) {
		VkPhysicalDeviceImageDrmFormatModifierInfoEXT modifier_info{
		        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_DRM_FORMAT_MODIFIER_INFO_EXT,
		        .drmFormatModifier = drm_format_mod_linear,
		        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
		};
		VkPhysicalDeviceExternalImageFormatInfo external_info{
		        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_IMAGE_FORMAT_INFO,
		        .pNext = &modifier_info,
		        .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT,
		};
		VkPhysicalDeviceImageFormatInfo2 format_info{
		        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2,
		        .pNext = &external_info,
		        .format = format,
		        .type = VK_IMAGE_TYPE_2D,
		        .tiling = VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT,
		        .usage = usage,
		};

		VkExternalImageFormatProperties external_properties{
		        .sType = VK_STRUCTURE_TYPE_EXTERNAL_IMAGE_FORMAT_PROPERTIES,
		};
		VkImageFormatProperties2 properties{
		        .sType = VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2,
		        .pNext = &external_properties,
		};

		if (fn.image_format_properties2(device, &format_info, &properties) != VK_SUCCESS)
			return false;

		if ((external_properties.externalMemoryProperties.externalMemoryFeatures & feature) == 0)
			return false;

		out_max_array_layers = properties.imageFormatProperties.maxArrayLayers;
		return true;
	};

	uint32_t server_layers = 0;
	if (not ask(server_device, VK_EXTERNAL_MEMORY_FEATURE_EXPORTABLE_BIT, server_layers))
	{
		result.rejected_by = "the compositor's GPU, which cannot export it";
		return result;
	}

	uint32_t client_layers = 0;
	if (not ask(client_device, VK_EXTERNAL_MEMORY_FEATURE_IMPORTABLE_BIT, client_layers))
	{
		result.rejected_by = "the client's GPU, which cannot import it";
		return result;
	}

	result.supported = true;
	result.max_array_layers = std::min(server_layers, client_layers);
	result.rejected_by = "nothing";

	/*
	 * A format both devices accept but neither will give a single layer of
	 * is not usable for anything, and reporting it as supported would send
	 * the failure downstream to vkCreateImage.
	 */
	if (result.max_array_layers == 0)
	{
		result.supported = false;
		result.rejected_by = "both GPUs, which allow zero array layers of it";
	}

	return result;
}
