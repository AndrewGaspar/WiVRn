#define XR_USE_GRAPHICS_API_VULKAN

#include <vulkan/vulkan.h>
#include <openxr/openxr.h>
#include <openxr/openxr_platform.h>

#include <array>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <thread>
#include <vector>

static bool
xr_ok(XrResult result, const char * call)
{
	if (XR_SUCCEEDED(result))
		return true;
	std::fprintf(stderr, "FAIL: %s returned %d\n", call, result);
	return false;
}

static bool
vk_ok(VkResult result, const char * call)
{
	if (result == VK_SUCCESS)
		return true;
	std::fprintf(stderr, "FAIL: %s returned %d\n", call, result);
	return false;
}

#define XR_CHECK(CALL)                     \
	do                                 \
	{                                  \
		if (!xr_ok((CALL), #CALL)) \
			return 1;          \
	} while (false)

#define VK_CHECK(CALL)                     \
	do                                 \
	{                                  \
		if (!vk_ok((CALL), #CALL)) \
			return 1;          \
	} while (false)

struct SSwapchain
{
	XrSwapchain handle = XR_NULL_HANDLE;
	std::vector<XrSwapchainImageVulkanKHR> images;
	std::vector<VkImageView> views;
	std::vector<VkFramebuffer> framebuffers;
	VkRenderPass renderPass = VK_NULL_HANDLE;
};

static bool
has_extension(const std::vector<XrExtensionProperties> & extensions, const char * name)
{
	for (const auto & extension: extensions)
	{
		if (std::strcmp(extension.extensionName, name) == 0)
			return true;
	}
	return false;
}

static bool
has_format(const std::vector<int64_t> & formats, int64_t wanted)
{
	for (int64_t format: formats)
	{
		if (format == wanted)
			return true;
	}
	return false;
}

static int
create_swapchain(XrSession session,
                 VkDevice device,
                 VkFormat format,
                 XrSwapchainUsageFlags usage,
                 uint32_t width,
                 uint32_t height,
                 bool depth,
                 SSwapchain & out)
{
	std::printf("Creating %s swapchain: format=%d extent=%ux%u usage=0x%llx\n",
	            depth ? "depth" : "color",
	            static_cast<int>(format),
	            width,
	            height,
	            static_cast<unsigned long long>(usage));
	std::fflush(stdout);
	XrSwapchainCreateInfo info{
	        .type = XR_TYPE_SWAPCHAIN_CREATE_INFO,
	        .usageFlags = usage,
	        .format = format,
	        .sampleCount = 1,
	        .width = width,
	        .height = height,
	        .faceCount = 1,
	        .arraySize = 1,
	        .mipCount = 1,
	};
	XR_CHECK(xrCreateSwapchain(session, &info, &out.handle));

	uint32_t imageCount = 0;
	XR_CHECK(xrEnumerateSwapchainImages(out.handle, 0, &imageCount, nullptr));
	out.images.resize(imageCount, XrSwapchainImageVulkanKHR{XR_TYPE_SWAPCHAIN_IMAGE_VULKAN_KHR});
	XR_CHECK(xrEnumerateSwapchainImages(out.handle,
	                                    imageCount,
	                                    &imageCount,
	                                    reinterpret_cast<XrSwapchainImageBaseHeader *>(out.images.data())));

	VkAttachmentDescription attachment{
	        .format = format,
	        .samples = VK_SAMPLE_COUNT_1_BIT,
	        .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR,
	        .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
	        .stencilLoadOp = depth ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_DONT_CARE,
	        .stencilStoreOp = depth ? VK_ATTACHMENT_STORE_OP_STORE : VK_ATTACHMENT_STORE_OP_DONT_CARE,
	        .initialLayout = depth ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL
	                               : VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
	        .finalLayout = depth ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL
	                             : VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
	};
	VkAttachmentReference reference{.attachment = 0, .layout = attachment.initialLayout};
	VkSubpassDescription subpass{
	        .pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS,
	        .colorAttachmentCount = depth ? 0u : 1u,
	        .pColorAttachments = depth ? nullptr : &reference,
	        .pDepthStencilAttachment = depth ? &reference : nullptr,
	};
	VkRenderPassCreateInfo renderPassInfo{
	        .sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
	        .attachmentCount = 1,
	        .pAttachments = &attachment,
	        .subpassCount = 1,
	        .pSubpasses = &subpass,
	};
	VK_CHECK(vkCreateRenderPass(device, &renderPassInfo, nullptr, &out.renderPass));

	out.views.resize(imageCount);
	out.framebuffers.resize(imageCount);
	for (uint32_t i = 0; i < imageCount; i++)
	{
		VkImageViewCreateInfo viewInfo{
		        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
		        .image = out.images[i].image,
		        .viewType = VK_IMAGE_VIEW_TYPE_2D,
		        .format = format,
		        .subresourceRange = {
		                .aspectMask = depth ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT,
		                .levelCount = 1,
		                .layerCount = 1,
		        },
		};
		VK_CHECK(vkCreateImageView(device, &viewInfo, nullptr, &out.views[i]));

		VkFramebufferCreateInfo framebufferInfo{
		        .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
		        .renderPass = out.renderPass,
		        .attachmentCount = 1,
		        .pAttachments = &out.views[i],
		        .width = width,
		        .height = height,
		        .layers = 1,
		};
		VK_CHECK(vkCreateFramebuffer(device, &framebufferInfo, nullptr, &out.framebuffers[i]));
	}

	return 0;
}

static int
render_once(const SSwapchain & swapchain,
            VkDevice device,
            VkQueue queue,
            VkCommandPool pool,
            uint32_t width,
            uint32_t height,
            bool depth)
{
	uint32_t index = 0;
	XrSwapchainImageAcquireInfo acquireInfo{XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
	XR_CHECK(xrAcquireSwapchainImage(swapchain.handle, &acquireInfo, &index));
	XrSwapchainImageWaitInfo waitInfo{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
	waitInfo.timeout = XR_INFINITE_DURATION;
	XR_CHECK(xrWaitSwapchainImage(swapchain.handle, &waitInfo));

	VkCommandBufferAllocateInfo allocateInfo{
	        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
	        .commandPool = pool,
	        .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
	        .commandBufferCount = 1,
	};
	VkCommandBuffer command = VK_NULL_HANDLE;
	VK_CHECK(vkAllocateCommandBuffers(device, &allocateInfo, &command));
	VkCommandBufferBeginInfo beginInfo{
	        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
	        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
	};
	VK_CHECK(vkBeginCommandBuffer(command, &beginInfo));

	VkClearValue clear{};
	if (depth)
	{
		clear.depthStencil.depth = 0.5F;
		clear.depthStencil.stencil = 0x5a;
	}
	else
	{
		clear.color.float32[0] = 0.1F;
		clear.color.float32[1] = 0.3F;
		clear.color.float32[2] = 0.7F;
		clear.color.float32[3] = 1.0F;
	}
	VkRenderPassBeginInfo passInfo{
	        .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
	        .renderPass = swapchain.renderPass,
	        .framebuffer = swapchain.framebuffers.at(index),
	        .renderArea = {.extent = {width, height}},
	        .clearValueCount = 1,
	        .pClearValues = &clear,
	};
	vkCmdBeginRenderPass(command, &passInfo, VK_SUBPASS_CONTENTS_INLINE);
	vkCmdEndRenderPass(command);
	VK_CHECK(vkEndCommandBuffer(command));

	VkFenceCreateInfo fenceInfo{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
	VkFence fence = VK_NULL_HANDLE;
	VK_CHECK(vkCreateFence(device, &fenceInfo, nullptr, &fence));
	VkSubmitInfo submitInfo{
	        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
	        .commandBufferCount = 1,
	        .pCommandBuffers = &command,
	};
	VK_CHECK(vkQueueSubmit(queue, 1, &submitInfo, fence));
	VK_CHECK(vkWaitForFences(device, 1, &fence, VK_TRUE, 5'000'000'000ULL));
	vkDestroyFence(device, fence, nullptr);
	vkFreeCommandBuffers(device, pool, 1, &command);

	XrSwapchainImageReleaseInfo releaseInfo{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
	XR_CHECK(xrReleaseSwapchainImage(swapchain.handle, &releaseInfo));
	return 0;
}

int main()
{
	uint32_t extensionCount = 0;
	XR_CHECK(xrEnumerateInstanceExtensionProperties(nullptr, 0, &extensionCount, nullptr));
	std::vector<XrExtensionProperties> extensions(extensionCount,
	                                              XrExtensionProperties{XR_TYPE_EXTENSION_PROPERTIES});
	XR_CHECK(xrEnumerateInstanceExtensionProperties(nullptr, extensionCount, &extensionCount, extensions.data()));
	if (!has_extension(extensions, XR_KHR_VULKAN_ENABLE2_EXTENSION_NAME) ||
	    !has_extension(extensions, XR_KHR_COMPOSITION_LAYER_DEPTH_EXTENSION_NAME))
	{
		std::fprintf(stderr, "FAIL: runtime lacks Vulkan enable2 or composition-layer-depth\n");
		return 1;
	}

	const char * enabledExtensions[]{XR_KHR_VULKAN_ENABLE2_EXTENSION_NAME,
	                                 XR_KHR_COMPOSITION_LAYER_DEPTH_EXTENSION_NAME};
	XrInstanceCreateInfo instanceInfo{
	        .type = XR_TYPE_INSTANCE_CREATE_INFO,
	        .applicationInfo = {
	                .applicationName = "xg-depth-swapchain-probe",
	                .applicationVersion = 1,
	                .engineName = "none",
	                .engineVersion = 1,
	                .apiVersion = XR_CURRENT_API_VERSION,
	        },
	        .enabledExtensionCount = std::size(enabledExtensions),
	        .enabledExtensionNames = enabledExtensions,
	};
	XrInstance instance = XR_NULL_HANDLE;
	XR_CHECK(xrCreateInstance(&instanceInfo, &instance));

	XrSystemGetInfo systemInfo{XR_TYPE_SYSTEM_GET_INFO};
	systemInfo.formFactor = XR_FORM_FACTOR_HEAD_MOUNTED_DISPLAY;
	XrSystemId system = XR_NULL_SYSTEM_ID;
	XR_CHECK(xrGetSystem(instance, &systemInfo, &system));

	auto getFunction = [&](const char * name, PFN_xrVoidFunction * function) {
		return xrGetInstanceProcAddr(instance, name, function);
	};
	PFN_xrGetVulkanGraphicsRequirements2KHR getRequirements = nullptr;
	PFN_xrCreateVulkanInstanceKHR createVulkanInstance = nullptr;
	PFN_xrGetVulkanGraphicsDevice2KHR getVulkanDevice = nullptr;
	PFN_xrCreateVulkanDeviceKHR createVulkanDevice = nullptr;
	XR_CHECK(getFunction("xrGetVulkanGraphicsRequirements2KHR",
	                     reinterpret_cast<PFN_xrVoidFunction *>(&getRequirements)));
	XR_CHECK(getFunction("xrCreateVulkanInstanceKHR", reinterpret_cast<PFN_xrVoidFunction *>(&createVulkanInstance)));
	XR_CHECK(getFunction("xrGetVulkanGraphicsDevice2KHR", reinterpret_cast<PFN_xrVoidFunction *>(&getVulkanDevice)));
	XR_CHECK(getFunction("xrCreateVulkanDeviceKHR", reinterpret_cast<PFN_xrVoidFunction *>(&createVulkanDevice)));

	XrGraphicsRequirementsVulkan2KHR requirements{XR_TYPE_GRAPHICS_REQUIREMENTS_VULKAN2_KHR};
	XR_CHECK(getRequirements(instance, system, &requirements));
	VkApplicationInfo vkApplicationInfo{
	        .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
	        .pApplicationName = "xg-depth-swapchain-probe",
	        .apiVersion = VK_API_VERSION_1_2,
	};
	VkInstanceCreateInfo vkInstanceInfo{
	        .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
	        .pApplicationInfo = &vkApplicationInfo,
	};
	XrVulkanInstanceCreateInfoKHR xrVkInstanceInfo{
	        .type = XR_TYPE_VULKAN_INSTANCE_CREATE_INFO_KHR,
	        .systemId = system,
	        .pfnGetInstanceProcAddr = vkGetInstanceProcAddr,
	        .vulkanCreateInfo = &vkInstanceInfo,
	};
	VkInstance vkInstance = VK_NULL_HANDLE;
	VkResult vkResult = VK_SUCCESS;
	XR_CHECK(createVulkanInstance(instance, &xrVkInstanceInfo, &vkInstance, &vkResult));
	VK_CHECK(vkResult);

	XrVulkanGraphicsDeviceGetInfoKHR deviceInfo{XR_TYPE_VULKAN_GRAPHICS_DEVICE_GET_INFO_KHR};
	deviceInfo.systemId = system;
	deviceInfo.vulkanInstance = vkInstance;
	VkPhysicalDevice physicalDevice = VK_NULL_HANDLE;
	XR_CHECK(getVulkanDevice(instance, &deviceInfo, &physicalDevice));
	VkPhysicalDeviceProperties properties{};
	vkGetPhysicalDeviceProperties(physicalDevice, &properties);
	std::printf("OpenXR client GPU: %s\n", properties.deviceName);

	uint32_t queueFamilyCount = 0;
	vkGetPhysicalDeviceQueueFamilyProperties(physicalDevice, &queueFamilyCount, nullptr);
	std::vector<VkQueueFamilyProperties> queueFamilies(queueFamilyCount);
	vkGetPhysicalDeviceQueueFamilyProperties(physicalDevice, &queueFamilyCount, queueFamilies.data());
	uint32_t queueFamily = UINT32_MAX;
	for (uint32_t i = 0; i < queueFamilyCount; i++)
	{
		if ((queueFamilies[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) != 0)
		{
			queueFamily = i;
			break;
		}
	}
	if (queueFamily == UINT32_MAX)
	{
		std::fprintf(stderr, "FAIL: runtime-selected GPU has no graphics queue\n");
		return 1;
	}
	const float priority = 1.0F;
	VkDeviceQueueCreateInfo queueInfo{
	        .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
	        .queueFamilyIndex = queueFamily,
	        .queueCount = 1,
	        .pQueuePriorities = &priority,
	};
	VkDeviceCreateInfo vkDeviceInfo{
	        .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
	        .queueCreateInfoCount = 1,
	        .pQueueCreateInfos = &queueInfo,
	};
	XrVulkanDeviceCreateInfoKHR xrVkDeviceInfo{
	        .type = XR_TYPE_VULKAN_DEVICE_CREATE_INFO_KHR,
	        .systemId = system,
	        .pfnGetInstanceProcAddr = vkGetInstanceProcAddr,
	        .vulkanPhysicalDevice = physicalDevice,
	        .vulkanCreateInfo = &vkDeviceInfo,
	};
	VkDevice device = VK_NULL_HANDLE;
	XR_CHECK(createVulkanDevice(instance, &xrVkDeviceInfo, &device, &vkResult));
	VK_CHECK(vkResult);
	VkQueue queue = VK_NULL_HANDLE;
	vkGetDeviceQueue(device, queueFamily, 0, &queue);

	XrGraphicsBindingVulkan2KHR binding{XR_TYPE_GRAPHICS_BINDING_VULKAN2_KHR};
	binding.instance = vkInstance;
	binding.physicalDevice = physicalDevice;
	binding.device = device;
	binding.queueFamilyIndex = queueFamily;
	binding.queueIndex = 0;
	XrSessionCreateInfo sessionInfo{XR_TYPE_SESSION_CREATE_INFO};
	sessionInfo.next = &binding;
	sessionInfo.systemId = system;
	XrSession session = XR_NULL_HANDLE;
	XR_CHECK(xrCreateSession(instance, &sessionInfo, &session));

	uint32_t formatCount = 0;
	XR_CHECK(xrEnumerateSwapchainFormats(session, 0, &formatCount, nullptr));
	std::vector<int64_t> formats(formatCount);
	XR_CHECK(xrEnumerateSwapchainFormats(session, formatCount, &formatCount, formats.data()));
	if (!has_format(formats, VK_FORMAT_D32_SFLOAT_S8_UINT))
	{
		std::fprintf(stderr, "FAIL: D32S8 (130 / 0x82) is not advertised\n");
		return 1;
	}
	VkFormat colorFormat = VK_FORMAT_UNDEFINED;
	for (VkFormat candidate: {VK_FORMAT_R8G8B8A8_UNORM,
	                          VK_FORMAT_R8G8B8A8_SRGB,
	                          VK_FORMAT_B8G8R8A8_SRGB,
	                          VK_FORMAT_B8G8R8A8_UNORM})
	{
		if (has_format(formats, candidate))
		{
			colorFormat = candidate;
			break;
		}
	}
	if (colorFormat == VK_FORMAT_UNDEFINED)
	{
		std::fprintf(stderr, "FAIL: no probe color format is advertised\n");
		return 1;
	}

	/*
	 * Exercise the actual Quest per-eye extent. Tiny colour images can have a
	 * larger NVIDIA memory requirement than the AMD dma-buf export and are not
	 * representative of the application's swapchains.
	 */
	constexpr uint32_t width = 2064;
	constexpr uint32_t height = 2208;
	std::array<SSwapchain, 2> color;
	std::array<SSwapchain, 2> depth;
	for (uint32_t eye = 0; eye < 2; eye++)
	{
		if (create_swapchain(session,
		                     device,
		                     VK_FORMAT_D32_SFLOAT_S8_UINT,
		                     XR_SWAPCHAIN_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_SAMPLED_BIT,
		                     width,
		                     height,
		                     true,
		                     depth[eye]) != 0 ||
		    create_swapchain(session,
		                     device,
		                     colorFormat,
		                     XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_SAMPLED_BIT,
		                     width,
		                     height,
		                     false,
		                     color[eye]) != 0)
			return 1;
	}

	VkCommandPoolCreateInfo poolInfo{
	        .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
	        .flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT,
	        .queueFamilyIndex = queueFamily,
	};
	VkCommandPool pool = VK_NULL_HANDLE;
	VK_CHECK(vkCreateCommandPool(device, &poolInfo, nullptr, &pool));

	XrSessionState state = XR_SESSION_STATE_UNKNOWN;
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
	while (state != XR_SESSION_STATE_READY && std::chrono::steady_clock::now() < deadline)
	{
		XrEventDataBuffer event{XR_TYPE_EVENT_DATA_BUFFER};
		while (xrPollEvent(instance, &event) == XR_SUCCESS)
		{
			if (event.type == XR_TYPE_EVENT_DATA_SESSION_STATE_CHANGED)
				state = reinterpret_cast<XrEventDataSessionStateChanged *>(&event)->state;
			event = {XR_TYPE_EVENT_DATA_BUFFER};
		}
		std::this_thread::sleep_for(std::chrono::milliseconds(10));
	}
	if (state != XR_SESSION_STATE_READY)
	{
		std::fprintf(stderr, "SKIP: session did not become ready within ten seconds\n");
		return 77;
	}

	XrSessionBeginInfo beginSessionInfo{XR_TYPE_SESSION_BEGIN_INFO};
	beginSessionInfo.primaryViewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
	XR_CHECK(xrBeginSession(session, &beginSessionInfo));
	XrReferenceSpaceCreateInfo spaceInfo{XR_TYPE_REFERENCE_SPACE_CREATE_INFO};
	spaceInfo.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_LOCAL;
	spaceInfo.poseInReferenceSpace.orientation.w = 1.0F;
	XrSpace space = XR_NULL_HANDLE;
	XR_CHECK(xrCreateReferenceSpace(session, &spaceInfo, &space));

	XrFrameWaitInfo frameWaitInfo{XR_TYPE_FRAME_WAIT_INFO};
	XrFrameState frameState{XR_TYPE_FRAME_STATE};
	XR_CHECK(xrWaitFrame(session, &frameWaitInfo, &frameState));
	XrFrameBeginInfo frameBeginInfo{XR_TYPE_FRAME_BEGIN_INFO};
	XR_CHECK(xrBeginFrame(session, &frameBeginInfo));

	XrViewLocateInfo locateInfo{XR_TYPE_VIEW_LOCATE_INFO};
	locateInfo.viewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
	locateInfo.displayTime = frameState.predictedDisplayTime;
	locateInfo.space = space;
	XrViewState viewState{XR_TYPE_VIEW_STATE};
	std::array<XrView, 2> locatedViews{XrView{XR_TYPE_VIEW}, XrView{XR_TYPE_VIEW}};
	uint32_t viewCount = 0;
	XR_CHECK(xrLocateViews(session,
	                       &locateInfo,
	                       &viewState,
	                       locatedViews.size(),
	                       &viewCount,
	                       locatedViews.data()));
	if (viewCount != 2)
	{
		std::fprintf(stderr, "FAIL: runtime returned %u stereo views\n", viewCount);
		return 1;
	}

	std::array<XrCompositionLayerDepthInfoKHR, 2> depthInfo;
	std::array<XrCompositionLayerProjectionView, 2> projectionViews;
	for (uint32_t eye = 0; eye < 2; eye++)
	{
		if (render_once(color[eye], device, queue, pool, width, height, false) != 0 ||
		    render_once(depth[eye], device, queue, pool, width, height, true) != 0)
			return 1;

		depthInfo[eye] = {
		        .type = XR_TYPE_COMPOSITION_LAYER_DEPTH_INFO_KHR,
		        .subImage = {.swapchain = depth[eye].handle, .imageRect = {.extent = {width, height}}},
		        .minDepth = 0.0F,
		        .maxDepth = 1.0F,
		        .nearZ = 0.05F,
		        .farZ = 100.0F,
		};
		projectionViews[eye] = {
		        .type = XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW,
		        .next = &depthInfo[eye],
		        .pose = locatedViews[eye].pose,
		        .fov = locatedViews[eye].fov,
		        .subImage = {.swapchain = color[eye].handle, .imageRect = {.extent = {width, height}}},
		};
	}
	XrCompositionLayerProjection layer{XR_TYPE_COMPOSITION_LAYER_PROJECTION};
	layer.space = space;
	layer.viewCount = projectionViews.size();
	layer.views = projectionViews.data();
	const XrCompositionLayerBaseHeader * layers[]{reinterpret_cast<XrCompositionLayerBaseHeader *>(&layer)};
	XrFrameEndInfo endInfo{XR_TYPE_FRAME_END_INFO};
	endInfo.displayTime = frameState.predictedDisplayTime;
	endInfo.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
	endInfo.layerCount = 1;
	endInfo.layers = layers;
	XR_CHECK(xrEndFrame(session, &endInfo));

	std::printf("PASS: D32S8 create/enumerate/acquire/wait/render/release/depth-submit lifecycle\n");
	return 0;
}
