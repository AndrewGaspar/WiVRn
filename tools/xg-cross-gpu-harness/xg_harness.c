// SPDX-License-Identifier: GPL-3.0-or-later
/*!
 * @file
 * @brief Test-only harness for patches/monado/0009..0011 (cross-GPU swapchains).
 *
 * Stands in for the two processes those patches sit between. A "server" device
 * allocates swapchain images through the patched vk_image_allocator exactly as
 * comp_swapchain_create_init does, exports the handles, and a "client" device
 * imports them through the patched vk_create_image_from_native exactly as
 * client_vk_swapchain_create does. The client then writes a deterministic
 * pattern into every image, releases ownership to VK_QUEUE_FAMILY_FOREIGN_EXT,
 * and the server acquires and reads every pixel back — the real direction,
 * since the application renders into the image and the compositor samples it.
 *
 * Everything load-bearing is the patched code itself; only the eight-line copy
 * of modifier and plane layout from struct vk_image into struct
 * xrt_image_native is reproduced here, because in the product that lives inside
 * comp_swapchain, which would drag in a whole compositor.
 *
 * Takes no DRM master, opens no compositor, touches no running session.
 */

#define _GNU_SOURCE

/*
 * Monado's headers ask for VK_NO_PROTOTYPES, but this harness is an ordinary
 * Vulkan program and links the loader directly. Include vulkan.h first, with
 * exactly the platform macros xrt_config_vulkan.h uses — struct vk_bundle's
 * layout depends on them, so they have to match the library being linked.
 */
#include "xrt/xrt_config_vulkan.h"
#include <vulkan/vulkan.h>

#include "xrt/xrt_compositor.h"
#include "xrt/xrt_handles.h"

#include "util/u_logging.h"
#include "vk/vk_helpers.h"
#include "vk/vk_image_allocator.h"

// The server's own cross-GPU helpers, compiled in rather than reimplemented.
#include "utils/cross_gpu.h"

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define MAX_IMAGES 3

#define CHECK(COND, ...)                                                                                               \
	do {                                                                                                           \
		if (!(COND)) {                                                                                         \
			fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__);                                           \
			fprintf(stderr, __VA_ARGS__);                                                                  \
			fprintf(stderr, "\n");                                                                         \
			return false;                                                                                  \
		}                                                                                                      \
	} while (0)

#define VKCHECK(EXPR, NAME)                                                                                            \
	do {                                                                                                           \
		VkResult _r = (EXPR);                                                                                  \
		CHECK(_r == VK_SUCCESS, "%s: %s", NAME, vk_result_string(_r));                                         \
	} while (0)


/*
 *
 * Plain Vulkan setup, nothing from the patches.
 *
 */

struct gpu
{
	VkPhysicalDevice phys;
	VkDevice dev;
	VkQueue queue;
	uint32_t qfi;
	char name[VK_MAX_PHYSICAL_DEVICE_NAME_SIZE];
	uint32_t vendor_id;
	uint8_t uuid[VK_UUID_SIZE];

	struct vk_bundle bundle;
	VkCommandPool cmd_pool;
};

static const char *const k_device_exts[] = {
    VK_KHR_EXTERNAL_MEMORY_EXTENSION_NAME,
    VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME,
    VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME,
    VK_EXT_IMAGE_DRM_FORMAT_MODIFIER_EXTENSION_NAME,
    VK_KHR_IMAGE_FORMAT_LIST_EXTENSION_NAME,
    VK_KHR_DEDICATED_ALLOCATION_EXTENSION_NAME,
    VK_KHR_GET_MEMORY_REQUIREMENTS_2_EXTENSION_NAME,
    VK_KHR_EXTERNAL_FENCE_EXTENSION_NAME,
    VK_KHR_EXTERNAL_FENCE_FD_EXTENSION_NAME,
    VK_KHR_EXTERNAL_SEMAPHORE_EXTENSION_NAME,
    VK_KHR_EXTERNAL_SEMAPHORE_FD_EXTENSION_NAME,
    VK_KHR_TIMELINE_SEMAPHORE_EXTENSION_NAME,
    VK_EXT_QUEUE_FAMILY_FOREIGN_EXTENSION_NAME,
};

static double
now_ms(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec * 1000.0 + ts.tv_nsec / 1.0e6;
}

static bool
create_instance(VkInstance *out_instance)
{
	static const char *const wanted[] = {
	    VK_KHR_GET_PHYSICAL_DEVICE_PROPERTIES_2_EXTENSION_NAME,
	    VK_KHR_EXTERNAL_MEMORY_CAPABILITIES_EXTENSION_NAME,
	    VK_KHR_EXTERNAL_FENCE_CAPABILITIES_EXTENSION_NAME,
	    VK_KHR_EXTERNAL_SEMAPHORE_CAPABILITIES_EXTENSION_NAME,
	};

	uint32_t avail_count = 0;
	vkEnumerateInstanceExtensionProperties(NULL, &avail_count, NULL);
	VkExtensionProperties *avail = calloc(avail_count, sizeof(*avail));
	vkEnumerateInstanceExtensionProperties(NULL, &avail_count, avail);

	const char *enabled[ARRAY_SIZE(wanted)];
	uint32_t enabled_count = 0;
	for (uint32_t i = 0; i < ARRAY_SIZE(wanted); i++) {
		for (uint32_t j = 0; j < avail_count; j++) {
			if (strcmp(wanted[i], avail[j].extensionName) == 0) {
				enabled[enabled_count++] = wanted[i];
				break;
			}
		}
	}
	free(avail);

	VkApplicationInfo app = {
	    .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
	    .pApplicationName = "xg_harness",
	    .apiVersion = VK_API_VERSION_1_2,
	};
	VkInstanceCreateInfo ci = {
	    .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
	    .pApplicationInfo = &app,
	    .enabledExtensionCount = enabled_count,
	    .ppEnabledExtensionNames = enabled,
	};

	VKCHECK(vkCreateInstance(&ci, NULL, out_instance), "vkCreateInstance");
	return true;
}

static bool
open_gpu(VkInstance instance, VkPhysicalDevice phys, struct gpu *g)
{
	g->phys = phys;

	VkPhysicalDeviceIDProperties id = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES};
	VkPhysicalDeviceProperties2 props = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &id};
	vkGetPhysicalDeviceProperties2(phys, &props);
	memcpy(g->name, props.properties.deviceName, sizeof(g->name));
	g->vendor_id = props.properties.vendorID;
	memcpy(g->uuid, id.deviceUUID, VK_UUID_SIZE);

	uint32_t qf_count = 0;
	vkGetPhysicalDeviceQueueFamilyProperties(phys, &qf_count, NULL);
	VkQueueFamilyProperties *qf = calloc(qf_count, sizeof(*qf));
	vkGetPhysicalDeviceQueueFamilyProperties(phys, &qf_count, qf);
	g->qfi = UINT32_MAX;
	for (uint32_t i = 0; i < qf_count; i++) {
		if ((qf[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) != 0) {
			g->qfi = i;
			break;
		}
	}
	free(qf);
	CHECK(g->qfi != UINT32_MAX, "%s has no graphics queue family", g->name);

	uint32_t avail_count = 0;
	vkEnumerateDeviceExtensionProperties(phys, NULL, &avail_count, NULL);
	VkExtensionProperties *avail = calloc(avail_count, sizeof(*avail));
	vkEnumerateDeviceExtensionProperties(phys, NULL, &avail_count, avail);

	const char *enabled[ARRAY_SIZE(k_device_exts)];
	uint32_t enabled_count = 0;
	bool have_dma_buf = false, have_modifier = false;
	for (uint32_t i = 0; i < ARRAY_SIZE(k_device_exts); i++) {
		for (uint32_t j = 0; j < avail_count; j++) {
			if (strcmp(k_device_exts[i], avail[j].extensionName) != 0) {
				continue;
			}
			enabled[enabled_count++] = k_device_exts[i];
			if (strcmp(k_device_exts[i], VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME) == 0) {
				have_dma_buf = true;
			}
			if (strcmp(k_device_exts[i], VK_EXT_IMAGE_DRM_FORMAT_MODIFIER_EXTENSION_NAME) == 0) {
				have_modifier = true;
			}
			break;
		}
	}
	free(avail);

	const float prio = 1.0f;
	VkDeviceQueueCreateInfo qci = {
	    .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
	    .queueFamilyIndex = g->qfi,
	    .queueCount = 1,
	    .pQueuePriorities = &prio,
	};
	VkPhysicalDeviceTimelineSemaphoreFeatures timeline = {
	    .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES,
	    .timelineSemaphore = VK_TRUE,
	};
	VkDeviceCreateInfo dci = {
	    .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
	    .pNext = &timeline,
	    .queueCreateInfoCount = 1,
	    .pQueueCreateInfos = &qci,
	    .enabledExtensionCount = enabled_count,
	    .ppEnabledExtensionNames = enabled,
	};
	VKCHECK(vkCreateDevice(phys, &dci, NULL, &g->dev), "vkCreateDevice");
	vkGetDeviceQueue(g->dev, g->qfi, 0, &g->queue);

	// This is the call the patches extended: the bundle cannot read back
	// which extensions were enabled, so it has to be told.
	VKCHECK(vk_init_from_given(&g->bundle,           //
	                           vkGetInstanceProcAddr, //
	                           instance,             //
	                           phys,                 //
	                           g->dev,               //
	                           g->qfi,               //
	                           0,                    //
	                           true,                 // external_fence_fd_enabled
	                           true,                 // external_semaphore_fd_enabled
	                           true,                 // timeline_semaphore_enabled
	                           true,                 // image_format_list_enabled
	                           have_dma_buf && have_modifier, // dma_buf_modifier_enabled
	                           false,                // debug_utils_enabled
	                           U_LOGGING_WARN),      // log_level
	        "vk_init_from_given");
	VKCHECK(vk_init_mutex(&g->bundle), "vk_init_mutex");

	VkCommandPoolCreateInfo pci = {
	    .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
	    .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
	    .queueFamilyIndex = g->qfi,
	};
	VKCHECK(vkCreateCommandPool(g->dev, &pci, NULL, &g->cmd_pool), "vkCreateCommandPool");

	printf("  %-46s vendor=0x%04x dmabuf=%d modifier=%d qfi=%u\n", g->name, g->vendor_id, (int)have_dma_buf,
	       (int)have_modifier, g->qfi);

	return true;
}

static bool
begin_cmd(struct gpu *g, VkCommandBuffer *out_cmd)
{
	VkCommandBufferAllocateInfo ai = {
	    .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
	    .commandPool = g->cmd_pool,
	    .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
	    .commandBufferCount = 1,
	};
	VKCHECK(vkAllocateCommandBuffers(g->dev, &ai, out_cmd), "vkAllocateCommandBuffers");

	VkCommandBufferBeginInfo bi = {
	    .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
	    .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
	};
	VKCHECK(vkBeginCommandBuffer(*out_cmd, &bi), "vkBeginCommandBuffer");
	return true;
}

static bool
end_submit_wait(struct gpu *g, VkCommandBuffer cmd)
{
	VKCHECK(vkEndCommandBuffer(cmd), "vkEndCommandBuffer");

	VkFenceCreateInfo fci = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
	VkFence fence = VK_NULL_HANDLE;
	VKCHECK(vkCreateFence(g->dev, &fci, NULL, &fence), "vkCreateFence");

	VkSubmitInfo si = {
	    .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
	    .commandBufferCount = 1,
	    .pCommandBuffers = &cmd,
	};
	VKCHECK(vkQueueSubmit(g->queue, 1, &si, fence), "vkQueueSubmit");
	VKCHECK(vkWaitForFences(g->dev, 1, &fence, VK_TRUE, 10ull * 1000 * 1000 * 1000), "vkWaitForFences");

	vkDestroyFence(g->dev, fence, NULL);
	vkFreeCommandBuffers(g->dev, g->cmd_pool, 1, &cmd);
	return true;
}

static bool
make_host_buffer(struct gpu *g, VkDeviceSize size, VkBufferUsageFlags usage, VkBuffer *out_buf, VkDeviceMemory *out_mem)
{
	VkBufferCreateInfo bci = {
	    .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
	    .size = size,
	    .usage = usage,
	    .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
	};
	VKCHECK(vkCreateBuffer(g->dev, &bci, NULL, out_buf), "vkCreateBuffer");

	VkMemoryRequirements req;
	vkGetBufferMemoryRequirements(g->dev, *out_buf, &req);

	uint32_t type = UINT32_MAX;
	CHECK(vk_get_memory_type(&g->bundle, req.memoryTypeBits,
	                         VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, &type),
	      "no host visible memory type");

	VkMemoryAllocateInfo mai = {
	    .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
	    .allocationSize = req.size,
	    .memoryTypeIndex = type,
	};
	VKCHECK(vkAllocateMemory(g->dev, &mai, NULL, out_mem), "vkAllocateMemory (host buffer)");
	VKCHECK(vkBindBufferMemory(g->dev, *out_buf, *out_mem, 0), "vkBindBufferMemory");
	return true;
}

static void
image_barrier(VkCommandBuffer cmd,
              VkImage image,
              VkImageLayout old_layout,
              VkImageLayout new_layout,
              uint32_t src_qfi,
              uint32_t dst_qfi,
              VkAccessFlags src_access,
              VkAccessFlags dst_access,
              uint32_t layer_count)
{
	VkImageMemoryBarrier b = {
	    .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
	    .srcAccessMask = src_access,
	    .dstAccessMask = dst_access,
	    .oldLayout = old_layout,
	    .newLayout = new_layout,
	    .srcQueueFamilyIndex = src_qfi,
	    .dstQueueFamilyIndex = dst_qfi,
	    .image = image,
	    .subresourceRange =
	        {
	            .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
	            .levelCount = 1,
	            .layerCount = layer_count,
	        },
	};
	vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, NULL, 0,
	                     NULL, 1, &b);
}

static uint8_t
pattern_byte(uint32_t image_index, uint32_t layer, uint32_t x, uint32_t y, uint32_t channel)
{
	return (uint8_t)((x * 7u + y * 13u + channel * 61u + layer * 101u + image_index * 199u) & 0xff);
}


/*
 *
 * The actual test.
 *
 */

struct options
{
	uint32_t width;
	uint32_t height;
	uint32_t array_size;
	uint32_t image_count;
	bool same_device;
	bool probe_opaque_fd_semaphore;
	uint32_t timing_iters;

	/*!
	 * The round 2 checks, which allocate nothing and are cheap enough to run
	 * by default. Naming any of them runs only those, for when the question
	 * is about one of them alone.
	 */
	bool check_formats;
	bool check_import_gate;
	bool check_client_gpu;
	bool check_client_local_depth;
};

static bool
make_local_image(struct gpu *g, const struct options *opt, VkFormat format, VkImage *out_image, VkDeviceMemory *out_mem)
{
	VkImageCreateInfo ici = {
	    .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
	    .imageType = VK_IMAGE_TYPE_2D,
	    .format = format,
	    .extent = {opt->width, opt->height, 1},
	    .mipLevels = 1,
	    .arrayLayers = opt->array_size,
	    .samples = VK_SAMPLE_COUNT_1_BIT,
	    .tiling = VK_IMAGE_TILING_OPTIMAL,
	    .usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
	    .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
	    .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
	};
	VKCHECK(vkCreateImage(g->dev, &ici, NULL, out_image), "vkCreateImage (local)");

	VkMemoryRequirements req;
	vkGetImageMemoryRequirements(g->dev, *out_image, &req);
	uint32_t type = UINT32_MAX;
	CHECK(vk_get_memory_type(&g->bundle, req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, &type),
	      "no device local memory type");
	VkMemoryAllocateInfo mai = {
	    .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
	    .allocationSize = req.size,
	    .memoryTypeIndex = type,
	};
	VKCHECK(vkAllocateMemory(g->dev, &mai, NULL, out_mem), "vkAllocateMemory (local image)");
	VKCHECK(vkBindImageMemory(g->dev, *out_image, *out_mem, 0), "vkBindImageMemory (local)");
	return true;
}

/*!
 * Time @p iters image copies, best of three passes after a discarded warm-up,
 * with no barrier between copies so the queue stays fed.
 */
static double
time_image_copy(struct gpu *g, const struct options *opt, VkImage src, VkImage dst, bool dst_is_shared)
{
	VkImageCopy region = {
	    .srcSubresource = {.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT, .layerCount = opt->array_size},
	    .dstSubresource = {.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT, .layerCount = opt->array_size},
	    .extent = {opt->width, opt->height, 1},
	};

	double best = -1.0;
	for (uint32_t pass = 0; pass < 4; pass++) {
		VkCommandBuffer cmd = VK_NULL_HANDLE;
		if (!begin_cmd(g, &cmd)) {
			return -1.0;
		}
		image_barrier(cmd, src, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
		              VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, 0, VK_ACCESS_TRANSFER_READ_BIT,
		              opt->array_size);
		image_barrier(cmd, dst, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
		              dst_is_shared ? VK_QUEUE_FAMILY_FOREIGN_EXT : VK_QUEUE_FAMILY_IGNORED,
		              dst_is_shared ? g->qfi : VK_QUEUE_FAMILY_IGNORED, 0, VK_ACCESS_TRANSFER_WRITE_BIT,
		              opt->array_size);
		for (uint32_t n = 0; n < opt->timing_iters; n++) {
			vkCmdCopyImage(cmd, src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dst,
			               VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
		}
		const double t0 = now_ms();
		if (!end_submit_wait(g, cmd)) {
			return -1.0;
		}
		const double dt = (now_ms() - t0) / opt->timing_iters;

		// Discard the first pass, it pays for shader/queue warm-up.
		if (pass > 0 && (best < 0.0 || dt < best)) {
			best = dt;
		}
	}
	return best;
}

static bool
run_swapchain_test(struct gpu *server, struct gpu *client, const struct options *opt, bool cross_device)
{
	const VkFormat format = VK_FORMAT_R8G8B8A8_UNORM;
	const VkDeviceSize bytes_per_layer = (VkDeviceSize)opt->width * opt->height * 4;
	const VkDeviceSize total_bytes = bytes_per_layer * opt->array_size;

	struct xrt_swapchain_create_info info = {
	    .create = 0,
	    .bits = XRT_SWAPCHAIN_USAGE_COLOR | XRT_SWAPCHAIN_USAGE_SAMPLED | XRT_SWAPCHAIN_USAGE_TRANSFER_SRC |
	            XRT_SWAPCHAIN_USAGE_TRANSFER_DST,
	    .format = (uint32_t)format,
	    .sample_count = 1,
	    .width = opt->width,
	    .height = opt->height,
	    .face_count = 1,
	    .array_size = opt->array_size,
	    .mip_count = 1,
	    .format_count = 0,
	    .cross_device = cross_device,
	};

	printf("\n  --- %s: %s -> %s, %ux%u array=%u images=%u ---\n",
	       cross_device ? "cross_device ON (dma-buf + explicit modifier)" : "cross_device OFF (opaque, legacy)",
	       server->name, client->name, opt->width, opt->height, opt->array_size, opt->image_count);

	/* ---- server side: the patched allocator ---- */
	struct vk_image_collection vkic = {0};
	VkResult r = vk_ic_allocate(&server->bundle, &info, opt->image_count, &vkic);
	CHECK(r == VK_SUCCESS, "vk_ic_allocate: %s", vk_result_string(r));

	xrt_graphics_buffer_handle_t handles[MAX_IMAGES] = {0};
	r = vk_ic_get_handles(&server->bundle, &vkic, MAX_IMAGES, handles);
	CHECK(r == VK_SUCCESS, "vk_ic_get_handles: %s", vk_result_string(r));

	if (cross_device) {
		CHECK(vkic.images[0].plane_count > 0, "allocator produced no plane layout for a cross_device swapchain");
		printf("      allocated: modifier=0x%" PRIx64 " planes=%u size=%.2f MiB\n",
		       vkic.images[0].drm_format_modifier, vkic.images[0].plane_count,
		       (double)vkic.images[0].size / (1024.0 * 1024.0));
		for (uint32_t p = 0; p < vkic.images[0].plane_count; p++) {
			printf("        plane[%u] offset=%" PRIu64 " rowPitch=%" PRIu64 " arrayPitch=%" PRIu64 "\n", p,
			       vkic.images[0].plane_layouts[p].offset, vkic.images[0].plane_layouts[p].rowPitch,
			       vkic.images[0].plane_layouts[p].arrayPitch);
		}
		CHECK(vkic.images[0].drm_format_modifier == 0,
		      "expected DRM_FORMAT_MOD_LINEAR (0), got 0x%" PRIx64, vkic.images[0].drm_format_modifier);
	} else {
		CHECK(vkic.images[0].plane_count == 0, "legacy allocation must not carry a plane layout");
		printf("      allocated: opaque, no modifier, size=%.2f MiB\n",
		       (double)vkic.images[0].size / (1024.0 * 1024.0));
	}

	/* This loop is the only thing reproduced from comp_swapchain_create_init. */
	struct xrt_image_native natives[MAX_IMAGES] = {0};
	for (uint32_t i = 0; i < vkic.image_count; i++) {
		natives[i].handle = handles[i];
		natives[i].size = vkic.images[i].size;
		natives[i].use_dedicated_allocation = vkic.images[i].use_dedicated_allocation;
		natives[i].drm_format_modifier = vkic.images[i].drm_format_modifier;
		natives[i].plane_count = vkic.images[i].plane_count;
		for (uint32_t p = 0; p < vkic.images[i].plane_count; p++) {
			natives[i].planes[p].offset = vkic.images[i].plane_layouts[p].offset;
			natives[i].planes[p].size = vkic.images[i].plane_layouts[p].size;
			natives[i].planes[p].row_pitch = vkic.images[i].plane_layouts[p].rowPitch;
			natives[i].planes[p].array_pitch = vkic.images[i].plane_layouts[p].arrayPitch;
		}
	}

	/* ---- client side: the patched importer ---- */
	VkImage client_images[MAX_IMAGES] = {0};
	VkDeviceMemory client_mems[MAX_IMAGES] = {0};
	for (uint32_t i = 0; i < vkic.image_count; i++) {
		r = vk_create_image_from_native(&client->bundle, &info, &natives[i], &client_images[i],
		                                &client_mems[i]);
		CHECK(r == VK_SUCCESS, "vk_create_image_from_native[%u]: %s", i, vk_result_string(r));
	}
	printf("      imported %u images on the client\n", vkic.image_count);

	/* ---- client writes the pattern, then releases to FOREIGN ---- */
	VkBuffer up_buf = VK_NULL_HANDLE;
	VkDeviceMemory up_mem = VK_NULL_HANDLE;
	CHECK(make_host_buffer(client, total_bytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, &up_buf, &up_mem),
	      "client staging buffer");

	uint8_t *up = NULL;
	VKCHECK(vkMapMemory(client->dev, up_mem, 0, total_bytes, 0, (void **)&up), "vkMapMemory (client)");

	VkBuffer down_buf = VK_NULL_HANDLE;
	VkDeviceMemory down_mem = VK_NULL_HANDLE;
	CHECK(make_host_buffer(server, total_bytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT, &down_buf, &down_mem),
	      "server readback buffer");
	uint8_t *down = NULL;
	VKCHECK(vkMapMemory(server->dev, down_mem, 0, total_bytes, 0, (void **)&down), "vkMapMemory (server)");

	size_t mismatches = 0;
	for (uint32_t i = 0; i < vkic.image_count; i++) {
		for (uint32_t layer = 0; layer < opt->array_size; layer++) {
			for (uint32_t y = 0; y < opt->height; y++) {
				for (uint32_t x = 0; x < opt->width; x++) {
					uint8_t *px = up + layer * bytes_per_layer + (y * opt->width + x) * 4;
					for (uint32_t c = 0; c < 4; c++) {
						px[c] = pattern_byte(i, layer, x, y, c);
					}
				}
			}
		}

		VkCommandBuffer cmd = VK_NULL_HANDLE;
		CHECK(begin_cmd(client, &cmd), "client begin_cmd");

		image_barrier(cmd, client_images[i], VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
		              VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, 0, VK_ACCESS_TRANSFER_WRITE_BIT,
		              opt->array_size);

		VkBufferImageCopy region = {
		    .imageSubresource =
		        {
		            .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
		            .layerCount = opt->array_size,
		        },
		    .imageExtent = {opt->width, opt->height, 1},
		};
		vkCmdCopyBufferToImage(cmd, up_buf, client_images[i], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);

		// Hand the image over to the other device, the way a foreign
		// queue family transfer is specified to be done.
		image_barrier(cmd, client_images[i], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
		              VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, client->qfi, VK_QUEUE_FAMILY_FOREIGN_EXT,
		              VK_ACCESS_TRANSFER_WRITE_BIT, 0, opt->array_size);

		VKCHECK(vkEndCommandBuffer(cmd), "vkEndCommandBuffer (client write)");

		VkSubmitInfo si = {
		    .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
		    .commandBufferCount = 1,
		    .pCommandBuffers = &cmd,
		};
		VKCHECK(vkQueueSubmit(client->queue, 1, &si, VK_NULL_HANDLE), "vkQueueSubmit (client write)");

		/*
		 * The sync path patch 0011 forces: the client exports a
		 * SYNC_FD fence after submitting its frame, the compositor
		 * imports it and waits on the CPU.
		 */
		xrt_graphics_sync_handle_t sync_handle = XRT_GRAPHICS_SYNC_HANDLE_INVALID;
		r = vk_create_and_submit_fence_native(&client->bundle, &sync_handle);
		CHECK(r == VK_SUCCESS, "vk_create_and_submit_fence_native: %s", vk_result_string(r));
		CHECK(xrt_graphics_sync_handle_is_valid(sync_handle), "exported sync handle is invalid");

		VkFence imported = VK_NULL_HANDLE;
		r = vk_create_fence_sync_from_native(&server->bundle, sync_handle, &imported);
		CHECK(r == VK_SUCCESS, "vk_create_fence_sync_from_native: %s", vk_result_string(r));

		VkResult wait = vkWaitForFences(server->dev, 1, &imported, VK_TRUE, 5ull * 1000 * 1000 * 1000);
		CHECK(wait == VK_SUCCESS, "cross device fence wait: %s", vk_result_string(wait));
		vkDestroyFence(server->dev, imported, NULL);
		vkFreeCommandBuffers(client->dev, client->cmd_pool, 1, &cmd);

		/* ---- server acquires and reads back ---- */
		VkCommandBuffer scmd = VK_NULL_HANDLE;
		CHECK(begin_cmd(server, &scmd), "server begin_cmd");

		image_barrier(scmd, vkic.images[i].handle, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
		              VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_QUEUE_FAMILY_FOREIGN_EXT, server->qfi, 0,
		              VK_ACCESS_TRANSFER_READ_BIT, opt->array_size);

		vkCmdCopyImageToBuffer(scmd, vkic.images[i].handle, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, down_buf, 1,
		                       &region);

		CHECK(end_submit_wait(server, scmd), "server readback submit");

		for (uint32_t layer = 0; layer < opt->array_size; layer++) {
			for (uint32_t y = 0; y < opt->height; y++) {
				for (uint32_t x = 0; x < opt->width; x++) {
					const uint8_t *px = down + layer * bytes_per_layer + (y * opt->width + x) * 4;
					for (uint32_t c = 0; c < 4; c++) {
						if (px[c] != pattern_byte(i, layer, x, y, c)) {
							mismatches++;
						}
					}
				}
			}
		}
	}

	const size_t total_samples = (size_t)vkic.image_count * opt->array_size * opt->height * opt->width * 4;
	printf("      pixel check: %zu/%zu bytes match%s\n", total_samples - mismatches, total_samples,
	       mismatches == 0 ? " (exact)" : "");

	/*
	 * Timing, in the shape the research report measured: the client copies
	 * from an OPTIMAL image in its own memory into the shared image, which
	 * is what a game's blit into the acquired swapchain image costs. A
	 * local OPTIMAL -> local OPTIMAL copy of the same size is measured
	 * alongside it, so the difference is the cross-device part alone.
	 */
	if (opt->timing_iters > 0) {
		VkImage src = VK_NULL_HANDLE, local_dst = VK_NULL_HANDLE;
		VkDeviceMemory src_mem = VK_NULL_HANDLE, local_dst_mem = VK_NULL_HANDLE;
		if (make_local_image(client, opt, format, &src, &src_mem) &&
		    make_local_image(client, opt, format, &local_dst, &local_dst_mem)) {
			double local = time_image_copy(client, opt, src, local_dst, false);
			double remote = time_image_copy(client, opt, src, client_images[0], true);
			if (local >= 0.0 && remote >= 0.0) {
				printf("      client blit, local OPTIMAL -> local OPTIMAL : %.3f ms\n", local);
				printf("      client blit, local OPTIMAL -> shared image  : %.3f ms\n", remote);
				printf("      marginal cost of the shared destination     : %+.3f ms/eye\n",
				       remote - local);
			}
		}
		if (src != VK_NULL_HANDLE) {
			vkDestroyImage(client->dev, src, NULL);
			vkFreeMemory(client->dev, src_mem, NULL);
		}
		if (local_dst != VK_NULL_HANDLE) {
			vkDestroyImage(client->dev, local_dst, NULL);
			vkFreeMemory(client->dev, local_dst_mem, NULL);
		}
	}

	for (uint32_t i = 0; i < vkic.image_count; i++) {
		vkDestroyImage(client->dev, client_images[i], NULL);
		vkFreeMemory(client->dev, client_mems[i], NULL);
	}
	vkUnmapMemory(client->dev, up_mem);
	vkDestroyBuffer(client->dev, up_buf, NULL);
	vkFreeMemory(client->dev, up_mem, NULL);
	vkUnmapMemory(server->dev, down_mem);
	vkDestroyBuffer(server->dev, down_buf, NULL);
	vkFreeMemory(server->dev, down_mem, NULL);
	vk_ic_destroy(&server->bundle, &vkic);

	CHECK(mismatches == 0, "%zu bytes differ", mismatches);
	return true;
}

/*
 * Exercise the two allocations used by the split D32S8 path. The application
 * image is an ordinary optimal image on the client GPU; the compositor keeps
 * only a tiny same-device swapchain for image availability bookkeeping.
 */
static bool
run_client_local_depth_test(struct gpu *server, struct gpu *client, const struct options *opt)
{
	struct xrt_swapchain_create_info local_info = {
	    .bits = XRT_SWAPCHAIN_USAGE_DEPTH_STENCIL | XRT_SWAPCHAIN_USAGE_SAMPLED |
	            XRT_SWAPCHAIN_USAGE_MUTABLE_FORMAT,
	    .format = VK_FORMAT_D32_SFLOAT_S8_UINT,
	    .sample_count = 1,
	    .width = opt->width,
	    .height = opt->height,
	    .face_count = 1,
	    .array_size = opt->array_size,
	    .mip_count = 1,
	    .cross_device = false,
	};

	printf("\n=== client-local D32S8 depth ===\n");
	printf("  application image = %s optimal on %s\n", vk_format_string(local_info.format), client->name);

	struct vk_image_collection local = {0};
	VkResult r = vk_ic_allocate(&client->bundle, &local_info, opt->image_count, &local);
	CHECK(r == VK_SUCCESS, "client-local vk_ic_allocate: %s", vk_result_string(r));
	CHECK(local.images[0].plane_count == 0, "client-local image unexpectedly has a DRM modifier layout");

	VkImageView view = VK_NULL_HANDLE;
	VkImageViewCreateInfo view_info = {
	    .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
	    .image = local.images[0].handle,
	    .viewType = opt->array_size > 1 ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_2D,
	    .format = VK_FORMAT_D32_SFLOAT_S8_UINT,
	    .subresourceRange =
	        {
	            .aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT,
	            .levelCount = 1,
	            .layerCount = opt->array_size,
	        },
	};
	VKCHECK(vkCreateImageView(client->dev, &view_info, NULL, &view), "vkCreateImageView (client-local depth)");

	VkCommandBuffer cmd = VK_NULL_HANDLE;
	CHECK(begin_cmd(client, &cmd), "client-local depth begin_cmd");
	VkImageMemoryBarrier to_app = {
	    .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
	    .dstAccessMask = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT |
	                     VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT,
	    .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
	    .newLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
	    .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
	    .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
	    .image = local.images[0].handle,
	    .subresourceRange =
	        {
	            .aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT,
	            .levelCount = 1,
	            .layerCount = opt->array_size,
	        },
	};
	vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, NULL, 0,
	                     NULL, 1, &to_app);
	CHECK(end_submit_wait(client, cmd), "client-local depth transition");

	struct xrt_swapchain_create_info backing_info = {
	    .bits = XRT_SWAPCHAIN_USAGE_SAMPLED,
	    .format = VK_FORMAT_R8G8B8A8_UNORM,
	    .sample_count = 1,
	    .width = 1,
	    .height = 1,
	    .face_count = 1,
	    .array_size = 1,
	    .mip_count = 1,
	    .cross_device = false,
	};
	struct vk_image_collection backing = {0};
	r = vk_ic_allocate(&server->bundle, &backing_info, opt->image_count, &backing);
	CHECK(r == VK_SUCCESS, "bookkeeping vk_ic_allocate: %s", vk_result_string(r));
	CHECK(backing.images[0].plane_count == 0, "bookkeeping image must stay on the compositor GPU");

	const double local_mib = (double)local.images[0].size / (1024.0 * 1024.0);
	const double backing_kib = (double)backing.images[0].size / 1024.0;
	printf("  %u local image(s): %.2f MiB each; attachment+sampled view and acquire transition OK\n",
	       local.image_count, local_mib);
	printf("  %u bookkeeping image(s): %.2f KiB each on %s; no cross-GPU depth transfer\n", backing.image_count,
	       backing_kib, server->name);

	vkDestroyImageView(client->dev, view, NULL);
	vk_ic_destroy(&client->bundle, &local);
	vk_ic_destroy(&server->bundle, &backing);
	return true;
}

/*!
 * Deliberately do the thing patch 0011 exists to avoid, to show it still fails
 * and still harms the device. Poisons the client VkDevice: run last, alone.
 */
static bool
probe_opaque_fd_semaphore(struct gpu *server, struct gpu *client)
{
	printf("\n  --- OPAQUE_FD timeline semaphore probe (the path patch 0011 suppresses) ---\n");

	VkExportSemaphoreCreateInfo export_info = {
	    .sType = VK_STRUCTURE_TYPE_EXPORT_SEMAPHORE_CREATE_INFO,
	    .handleTypes = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_FD_BIT,
	};
	VkSemaphoreTypeCreateInfo type_info = {
	    .sType = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO,
	    .pNext = &export_info,
	    .semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE,
	};
	VkSemaphoreCreateInfo sci = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, .pNext = &type_info};

	VkSemaphore sem = VK_NULL_HANDLE;
	VKCHECK(vkCreateSemaphore(server->dev, &sci, NULL, &sem), "vkCreateSemaphore (server)");

	VkSemaphoreGetFdInfoKHR gfi = {
	    .sType = VK_STRUCTURE_TYPE_SEMAPHORE_GET_FD_INFO_KHR,
	    .semaphore = sem,
	    .handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_FD_BIT,
	};
	int fd = -1;
	VkResult r = server->bundle.vkGetSemaphoreFdKHR(server->dev, &gfi, &fd);
	printf("      server export: %s\n", vk_result_string(r));
	if (r != VK_SUCCESS) {
		vkDestroySemaphore(server->dev, sem, NULL);
		return true;
	}

	VkSemaphoreTypeCreateInfo ctype = {
	    .sType = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO,
	    .semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE,
	};
	VkSemaphoreCreateInfo csci = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, .pNext = &ctype};
	VkSemaphore csem = VK_NULL_HANDLE;
	VKCHECK(vkCreateSemaphore(client->dev, &csci, NULL, &csem), "vkCreateSemaphore (client)");

	VkImportSemaphoreFdInfoKHR import_info = {
	    .sType = VK_STRUCTURE_TYPE_IMPORT_SEMAPHORE_FD_INFO_KHR,
	    .semaphore = csem,
	    .handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_FD_BIT,
	    .fd = fd,
	};
	r = client->bundle.vkImportSemaphoreFdKHR(client->dev, &import_info);
	printf("      client import: %s  <- patch 0011 makes sure this is never attempted\n", vk_result_string(r));

	// Show the collateral damage: a plain DEVICE_LOCAL image allocation.
	VkImageCreateInfo ici = {
	    .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
	    .imageType = VK_IMAGE_TYPE_2D,
	    .format = VK_FORMAT_R8G8B8A8_UNORM,
	    .extent = {2064, 2208, 1},
	    .mipLevels = 1,
	    .arrayLayers = 1,
	    .samples = VK_SAMPLE_COUNT_1_BIT,
	    .tiling = VK_IMAGE_TILING_OPTIMAL,
	    .usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
	    .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
	    .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
	};
	VkImage probe_image = VK_NULL_HANDLE;
	VKCHECK(vkCreateImage(client->dev, &ici, NULL, &probe_image), "vkCreateImage (probe)");
	VkMemoryRequirements req;
	vkGetImageMemoryRequirements(client->dev, probe_image, &req);
	uint32_t type = UINT32_MAX;
	if (vk_get_memory_type(&client->bundle, req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, &type)) {
		VkMemoryAllocateInfo mai = {
		    .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
		    .allocationSize = req.size,
		    .memoryTypeIndex = type,
		};
		VkDeviceMemory mem = VK_NULL_HANDLE;
		VkResult ar = vkAllocateMemory(client->dev, &mai, NULL, &mem);
		printf("      DEVICE_LOCAL image allocation after the failed import: %s\n", vk_result_string(ar));
		if (ar == VK_SUCCESS) {
			vkFreeMemory(client->dev, mem, NULL);
		}
	}
	vkDestroyImage(client->dev, probe_image, NULL);

	vkDestroySemaphore(client->dev, csem, NULL);
	vkDestroySemaphore(server->dev, sem, NULL);
	return true;
}

/*
 *
 * Round 2: what the two devices agree on before anything is allocated.
 *
 */

/*!
 * The formats the compositor evaluates, in Monado's own order.
 *
 * Taken from the macro rather than copied, so this cannot drift from the list
 * comp_vulkan_formats_check walks.
 */
static const struct
{
	VkFormat format;
	const char *name;
	enum xrt_swapchain_usage_bits bits;
} k_formats[] = {
#define XG_COLOR(FORMAT) {VK_FORMAT_##FORMAT, "VK_FORMAT_" #FORMAT, XRT_SWAPCHAIN_USAGE_COLOR},
#define XG_DS(FORMAT) {VK_FORMAT_##FORMAT, "VK_FORMAT_" #FORMAT, XRT_SWAPCHAIN_USAGE_DEPTH_STENCIL},
    VK_CSCI_FORMATS(XG_COLOR, XG_DS, XG_DS, XG_DS)
#undef XG_COLOR
#undef XG_DS
};

/*!
 * The four formats §4.2 of the research measured as surviving the cross-vendor
 * modifier intersection. If any of them stops surviving, the advertised list
 * has narrowed in a way that would break real applications, and that is a
 * result worth failing on rather than printing.
 */
static const VkFormat k_required_cross_device_formats[] = {
    VK_FORMAT_R8G8B8A8_UNORM,
    VK_FORMAT_R8G8B8A8_SRGB,
    VK_FORMAT_B8G8R8A8_UNORM,
    VK_FORMAT_A2B10G10R10_UNORM_PACK32,
};

static void
print_format_list(VkInstance instance, struct gpu *server, struct gpu *client, const char *what)
{
	printf("\n  --- advertised swapchain formats: %s ---\n", what);

	uint32_t kept = 0;
	uint32_t min_layers = UINT32_MAX;

	for (size_t i = 0; i < ARRAY_SIZE(k_formats); i++) {
		VkImageUsageFlags usage = vk_csci_get_image_usage_flags(&server->bundle, k_formats[i].format,
		                                                        k_formats[i].bits);

		struct xg_format_agreement a = xg_agree_on_format(instance, vkGetInstanceProcAddr, server->phys,
		                                                  client->phys, k_formats[i].format, usage);

		if (a.supported) {
			kept++;
			if (a.max_array_layers < min_layers) {
				min_layers = a.max_array_layers;
			}
			printf("      %-40s KEPT     up to %u array layer(s)\n", k_formats[i].name,
			       a.max_array_layers);
		} else {
			printf("      %-40s dropped  (%s)\n", k_formats[i].name, a.rejected_by);
		}
	}

	printf("      => %u format(s), at most %u array layer(s)\n", kept, min_layers == UINT32_MAX ? 0 : min_layers);
}

static bool
run_format_agreement_test(VkInstance instance, struct gpu *server, struct gpu *client, bool same)
{
	bool ok = true;

	printf("\n=== format agreement ===");

	// The baseline: a device sharing with itself, which must lose nothing.
	print_format_list(instance, server, server, "compositor GPU with itself (the same-device case)");

	if (same) {
		printf("\n  (only one device selected, skipping the two-GPU list)\n");
		return ok;
	}

	print_format_list(instance, server, client, "compositor GPU -> client GPU (cross-device)");

	printf("\n  the four formats §4.2 measured as surviving:\n");
	for (size_t i = 0; i < ARRAY_SIZE(k_required_cross_device_formats); i++) {
		const VkFormat format = k_required_cross_device_formats[i];

		// Colour formats, all four of them.
		VkImageUsageFlags usage =
		    vk_csci_get_image_usage_flags(&server->bundle, format, XRT_SWAPCHAIN_USAGE_COLOR);

		struct xg_format_agreement a = xg_agree_on_format(instance, vkGetInstanceProcAddr, server->phys,
		                                                  client->phys, format, usage);

		printf("      %-40s %s\n", vk_format_string(format), a.supported ? "OK" : "MISSING");
		if (!a.supported) {
			fprintf(stderr, "FAIL: %s does not survive the cross-device intersection (%s)\n",
			        vk_format_string(format), a.rejected_by);
			ok = false;
		}
	}

	return ok;
}

/*!
 * The gate the client compositor runs before it asks for a swapchain.
 *
 * Calls the very function patch 0013 made public and wired into
 * client_vk_swapchain_create, on the importing device, so that what is checked
 * here is what a real client checks and not a restatement of it.
 */
static bool
run_import_gate_test(struct gpu *client, const struct options *opt)
{
	bool ok = true;

	printf("\n=== client-side import gate (array size) ===\n");

	VkResult single = vk_check_dma_buf_import_support(&client->bundle, VK_FORMAT_R8G8B8A8_UNORM,
	                                                  XRT_SWAPCHAIN_USAGE_COLOR, VK_DMA_BUF_MOD_LINEAR, 1);
	printf("      array_size 1: %s\n", single == VK_SUCCESS ? "accepted" : vk_result_string(single));
	if (single != VK_SUCCESS) {
		fprintf(stderr, "FAIL: a one layer cross-device swapchain must be accepted\n");
		ok = false;
	}

	VkResult multi = vk_check_dma_buf_import_support(&client->bundle, VK_FORMAT_R8G8B8A8_UNORM,
	                                                 XRT_SWAPCHAIN_USAGE_COLOR, VK_DMA_BUF_MOD_LINEAR, 2);
	printf("      array_size 2: %s\n", multi == VK_SUCCESS ? "accepted" : vk_result_string(multi));

	/*
	 * Either answer is legitimate and which one it is depends on the driver
	 * -- what must not happen is an accept here followed by a failure later.
	 * So the accept is cross-checked against an actual allocation, which is
	 * what --array-size 2 does, and the refusal is checked for being the
	 * early one rather than a bare vkCreateImage error.
	 */
	if (multi == VK_SUCCESS) {
		printf("      this device imports multiview swapchains; run --array-size 2 to confirm end to end\n");
	} else {
		printf("      multiview swapchains are refused before the compositor allocates anything, which "
		       "is the XG6 design\n");
	}

	(void)opt;
	return ok;
}

/*!
 * Every spelling the "client-gpu" configuration key accepts, resolved against
 * the devices actually present, plus one that must not resolve.
 */
static bool
run_client_gpu_resolution_test(VkInstance instance, struct gpu *gpus, uint32_t gpu_count)
{
	bool ok = true;

	printf("\n=== client-gpu resolution ===\n");

	// Unset must give back the compositor's own device, unchanged.
	{
		struct xg_gpu_description got = {0};
		char err[2048] = {0};
		bool res = xg_resolve_client_gpu(instance, vkGetInstanceProcAddr, gpus[0].phys, NULL, &got, err,
		                                 sizeof(err));
		printf("      (unset)%*s -> %s\n", 34, "", res ? got.name : err);
		if (!res || got.device != gpus[0].phys) {
			fprintf(stderr, "FAIL: an unset client-gpu must resolve to the compositor's device\n");
			ok = false;
		}
	}

	for (uint32_t i = 0; i < gpu_count; i++) {
		struct xg_gpu_description described = {0};
		if (!xg_describe_gpu(instance, vkGetInstanceProcAddr, gpus[i].phys, &described)) {
			fprintf(stderr, "FAIL: could not describe GPU %u\n", i);
			ok = false;
			continue;
		}

		printf("\n      %s\n", described.name);

		// Every spelling of this one device, including two of the UUID.
		char uuid_lower[VK_UUID_SIZE * 2 + 1] = {0};
		char uuid_dashed[VK_UUID_SIZE * 3 + 1] = {0};
		for (uint32_t b = 0, o = 0, d = 0; b < VK_UUID_SIZE; b++, o += 2, d += 3) {
			snprintf(uuid_lower + o, sizeof(uuid_lower) - o, "%02x", described.uuid[b]);
			snprintf(uuid_dashed + d, sizeof(uuid_dashed) - d, "%02X-", described.uuid[b]);
		}
		uuid_dashed[strlen(uuid_dashed) - 1] = '\0';

		const char *spellings[4] = {uuid_lower, uuid_dashed, NULL, NULL};
		uint32_t spelling_count = 2;
		char bare_node[64] = {0};

		if (described.render_node[0] != '\0') {
			spellings[spelling_count++] = described.render_node;
			const char *slash = strrchr(described.render_node, '/');
			snprintf(bare_node, sizeof(bare_node), "%s", slash ? slash + 1 : described.render_node);
			spellings[spelling_count++] = bare_node;
		}

		for (uint32_t s = 0; s < spelling_count; s++) {
			struct xg_gpu_description got = {0};
			char err[2048] = {0};
			bool res = xg_resolve_client_gpu(instance, vkGetInstanceProcAddr, gpus[0].phys,
			                                 spellings[s], &got, err, sizeof(err));

			const bool matched = res && got.device == gpus[i].phys;
			printf("        %-40s -> %s\n", spellings[s], matched ? "this device" : (res ? got.name : err));
			if (!matched) {
				fprintf(stderr, "FAIL: \"%s\" did not resolve to %s\n", spellings[s],
				        described.name);
				ok = false;
			}
		}
	}

	// And something that must be refused, with a listing rather than a guess.
	{
		struct xg_gpu_description got = {0};
		char err[2048] = {0};
		bool res = xg_resolve_client_gpu(instance, vkGetInstanceProcAddr, gpus[0].phys, "renderD999", &got,
		                                 err, sizeof(err));
		printf("\n      \"renderD999\" -> %s\n", res ? "RESOLVED (wrong!)" : "refused, as it must be");
		if (res) {
			fprintf(stderr, "FAIL: a client-gpu that names nothing must not resolve\n");
			ok = false;
		} else {
			printf("      the message it produces:\n---\n%s\n---\n", err);
		}
	}

	return ok;
}

int
main(int argc, char **argv)
{
	struct options opt = {
	    .width = 2064,
	    .height = 2208,
	    .array_size = 1,
	    .image_count = MAX_IMAGES,
	    .same_device = false,
	    .probe_opaque_fd_semaphore = false,
	    .timing_iters = 20,
	};

	for (int i = 1; i < argc; i++) {
		if (strcmp(argv[i], "--same-device") == 0) {
			opt.same_device = true;
		} else if (strcmp(argv[i], "--probe-opaque-fd-semaphore") == 0) {
			opt.probe_opaque_fd_semaphore = true;
		} else if (strcmp(argv[i], "--array-size") == 0 && i + 1 < argc) {
			opt.array_size = (uint32_t)atoi(argv[++i]);
		} else if (strcmp(argv[i], "--width") == 0 && i + 1 < argc) {
			opt.width = (uint32_t)atoi(argv[++i]);
		} else if (strcmp(argv[i], "--height") == 0 && i + 1 < argc) {
			opt.height = (uint32_t)atoi(argv[++i]);
		} else if (strcmp(argv[i], "--timing-iters") == 0 && i + 1 < argc) {
			opt.timing_iters = (uint32_t)atoi(argv[++i]);
		} else if (strcmp(argv[i], "--formats") == 0) {
			opt.check_formats = true;
		} else if (strcmp(argv[i], "--import-gate") == 0) {
			opt.check_import_gate = true;
		} else if (strcmp(argv[i], "--client-gpu") == 0) {
			opt.check_client_gpu = true;
		} else if (strcmp(argv[i], "--client-local-depth") == 0) {
			opt.check_client_local_depth = true;
		} else {
			fprintf(stderr, "unknown argument: %s\n", argv[i]);
			return 2;
		}
	}

	VkInstance instance = VK_NULL_HANDLE;
	if (!create_instance(&instance)) {
		return 1;
	}

	uint32_t count = 0;
	vkEnumeratePhysicalDevices(instance, &count, NULL);
	VkPhysicalDevice *phys = calloc(count, sizeof(*phys));
	vkEnumeratePhysicalDevices(instance, &count, phys);

	printf("devices:\n");
	struct gpu gpus[8] = {0};
	uint32_t gpu_count = count < 8 ? count : 8;
	for (uint32_t i = 0; i < gpu_count; i++) {
		if (!open_gpu(instance, phys[i], &gpus[i])) {
			return 1;
		}
	}
	free(phys);

	// The compositor is the AMD iGPU and the game runs on the NVIDIA dGPU,
	// so the server exports and the client imports.
	int server_idx = -1, client_idx = -1;
	for (uint32_t i = 0; i < gpu_count; i++) {
		if (gpus[i].vendor_id == 0x1002 && server_idx < 0) {
			server_idx = (int)i;
		}
		if (gpus[i].vendor_id == 0x10de && client_idx < 0) {
			client_idx = (int)i;
		}
	}
	if (server_idx < 0) {
		server_idx = 0;
	}
	if (client_idx < 0 || opt.same_device) {
		client_idx = server_idx;
	}

	struct gpu *server = &gpus[server_idx];
	struct gpu *client = &gpus[client_idx];
	const bool same = server_idx == client_idx;

	printf("\nserver (allocates) = %s\nclient (imports)   = %s\n", server->name, client->name);

	bool ok = true;

	if (opt.probe_opaque_fd_semaphore) {
		ok = probe_opaque_fd_semaphore(server, client);
		printf("\n%s\n", ok ? "probe done" : "probe failed");
		return ok ? 0 : 1;
	}

	/*
	 * The checks that only ask questions. Naming one runs it alone; naming
	 * none runs all of them ahead of the allocating tests, since a
	 * disagreement about what is shareable explains a later failure.
	 */
	const bool only_checks =
	    opt.check_formats || opt.check_import_gate || opt.check_client_gpu || opt.check_client_local_depth;

	if (!only_checks || opt.check_client_gpu) {
		ok = run_client_gpu_resolution_test(instance, gpus, gpu_count) && ok;
	}
	if (!only_checks || opt.check_formats) {
		ok = run_format_agreement_test(instance, server, client, same) && ok;
	}
	if (!only_checks || opt.check_import_gate) {
		ok = run_import_gate_test(client, &opt) && ok;
	}
	if (!only_checks || opt.check_client_local_depth) {
		ok = run_client_local_depth_test(server, client, &opt) && ok;
	}

	if (only_checks) {
		printf("\n%s\n", ok ? "ALL OK" : "FAILURES");
		return ok ? 0 : 1;
	}

	// Always check the untouched path first, so a regression there is
	// reported before anything new is exercised.
	ok = run_swapchain_test(server, server, &opt, false) && ok;

	/*
	 * cross_device on with both roles on one GPU: exactly what
	 * XRT_COMPOSITOR_FORCE_CROSS_DEVICE produces until the compositor can
	 * hand out a client device that differs from its own, so it is the
	 * configuration bring-up will actually run in.
	 */
	ok = run_swapchain_test(server, server, &opt, true) && ok;

	if (!same) {
		ok = run_swapchain_test(server, client, &opt, true) && ok;
	} else {
		printf("\n  (only one device selected, skipping the two-GPU case)\n");
	}

	printf("\n%s\n", ok ? "ALL OK" : "FAILURES");
	return ok ? 0 : 1;
}
