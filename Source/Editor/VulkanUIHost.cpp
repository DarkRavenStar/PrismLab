// Source/Editor/VulkanUIHost.cpp
// Unified native Vulkan 1.3 swapchain + ImGui_ImplVulkan host.

#include "Editor/VulkanUIHost.h"

#include <algorithm>
#include <cstdint>
#include <cstring>

#include "SDL3/SDL.h"
#include "imgui.h"

#include "imgui_impl_sdl3.h"
#include "imgui_impl_vulkan.h"

#include "Core/Assert.h"
#include "Core/Log.h"

namespace
{

	constexpr u32 IMGUI_DESCRIPTOR_POOL_SIZE = 64;
	constexpr u64 FENCE_TIMEOUT_NANOSECONDS = ~0ull;

	PFN_vkVoidFunction LoadVulkanFunction(const char* functionName, void* userData)
	{
		return vkGetInstanceProcAddr(static_cast<VkInstance>(userData), functionName);
	}

	void CheckImGuiVulkanResult(VkResult result)
	{
		if (result != VK_SUCCESS)
		{
			CORE_LOG_ERROR("vulkan ui: ImGui_ImplVulkan error %d", static_cast<int>(result));
		}
	}

	VkSurfaceFormatKHR PickSurfaceFormat(VkPhysicalDevice physicalDevice, VkSurfaceKHR surface)
	{
		u32 count = 0;
		vkGetPhysicalDeviceSurfaceFormatsKHR(physicalDevice, surface, &count, nullptr);
		std::vector<VkSurfaceFormatKHR> formats(count);
		vkGetPhysicalDeviceSurfaceFormatsKHR(physicalDevice, surface, &count, formats.data());

		// Prefer UNORM formats with sRGB nonlinear color space so ImGui's sRGB vertex colors and RGBA8 panel
		// targets are not double-gamma-encoded.
		const VkFormat preferred[] = { VK_FORMAT_B8G8R8A8_UNORM, VK_FORMAT_R8G8B8A8_UNORM };

		for (VkFormat target : preferred)
		{
			for (const VkSurfaceFormatKHR& candidate : formats)
			{
				if (candidate.format == target &&
					candidate.colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR)
				{
					return candidate;
				}
			}
		}

		return formats.empty() ? VkSurfaceFormatKHR{ VK_FORMAT_B8G8R8A8_UNORM, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR } : formats[0];
	}

	VkPresentModeKHR PickPresentMode(VkPhysicalDevice physicalDevice, VkSurfaceKHR surface, bool disableVSync)
	{
		if (!disableVSync)
		{
			return VK_PRESENT_MODE_FIFO_KHR;
		}

		u32 count = 0;
		vkGetPhysicalDeviceSurfacePresentModesKHR(physicalDevice, surface, &count, nullptr);
		std::vector<VkPresentModeKHR> modes(count);
		vkGetPhysicalDeviceSurfacePresentModesKHR(physicalDevice, surface, &count, modes.data());

		const VkPresentModeKHR preferred[] =
		{
			VK_PRESENT_MODE_MAILBOX_KHR,
			VK_PRESENT_MODE_IMMEDIATE_KHR,
			VK_PRESENT_MODE_FIFO_KHR,
		};

		for (VkPresentModeKHR want : preferred)
		{
			if (std::find(modes.begin(), modes.end(), want) != modes.end())
			{
				return want;
			}
		}

		return VK_PRESENT_MODE_FIFO_KHR;
	}

	VkCompositeAlphaFlagBitsKHR PickCompositeAlpha(const VkSurfaceCapabilitiesKHR& capabilities)
	{
		const VkCompositeAlphaFlagBitsKHR preferred[] =
		{
			VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR,
			VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR,
			VK_COMPOSITE_ALPHA_PRE_MULTIPLIED_BIT_KHR,
			VK_COMPOSITE_ALPHA_POST_MULTIPLIED_BIT_KHR,
		};

		for (VkCompositeAlphaFlagBitsKHR mode : preferred)
		{
			if ((capabilities.supportedCompositeAlpha & mode) != 0)
			{
				return mode;
			}
		}

		return VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
	}

	VkExtent2D ResolveSwapchainExtent(const VkSurfaceCapabilitiesKHR& capabilities, int pixelWidth, int pixelHeight)
	{
		if (capabilities.currentExtent.width != ~0u && capabilities.currentExtent.height != ~0u)
		{
			return capabilities.currentExtent;
		}

		return
		{
			.width =
				std::clamp
			(
			static_cast<u32>(pixelWidth),
			capabilities.minImageExtent.width,
			capabilities.maxImageExtent.width
			),
			.height = std::clamp
			(
				static_cast<u32>(pixelHeight),
				capabilities.minImageExtent.height,
				capabilities.maxImageExtent.height
			),
		};
	}

	void FlushRetiredDescriptors(editor::VulkanUIHost& host)
	{
		if (host.m_RetiredDescriptors.empty() || !host.m_IsImGuiVulkanInitialized)
		{
			host.m_RetiredDescriptors.clear();

			return;
		}

		if (host.m_Handles.m_Device != VK_NULL_HANDLE)
		{
			vkDeviceWaitIdle(host.m_Handles.m_Device);
		}

		for (VkDescriptorSet set : host.m_RetiredDescriptors)
		{
			if (set != VK_NULL_HANDLE)
			{
				ImGui_ImplVulkan_RemoveTexture(set);
			}
		}

		host.m_RetiredDescriptors.clear();
	}

	void DestroySwapchainViewsAndSemaphores(editor::VulkanUIHost& host)
	{
		const VkDevice device = host.m_Handles.m_Device;
		const VkAllocationCallbacks* allocator = host.m_Handles.m_AllocationCallbacks;

		for (VkImageView view : host.m_ImageViews)
		{
			if (view != VK_NULL_HANDLE)
			{
				vkDestroyImageView(device, view, allocator);
			}
		}

		host.m_ImageViews.clear();
		host.m_Images.clear();

		for (VkSemaphore semaphore : host.m_RenderFinishedSemaphores)
		{
			if (semaphore != VK_NULL_HANDLE)
			{
				vkDestroySemaphore(device, semaphore, allocator);
			}
		}

		host.m_RenderFinishedSemaphores.clear();
	}

	void DestroySwapchain(editor::VulkanUIHost& host)
	{
		DestroySwapchainViewsAndSemaphores(host);

		if (host.m_Swapchain != VK_NULL_HANDLE)
		{
			vkDestroySwapchainKHR(host.m_Handles.m_Device, host.m_Swapchain, host.m_Handles.m_AllocationCallbacks);

			host.m_Swapchain = VK_NULL_HANDLE;
		}

		host.m_Extent = {};
		host.m_HasAcquiredImage = false;
		host.m_AcquiredImageIndex = ~0u;
	}

	bool CreateSwapchainViewsAndSemaphores(editor::VulkanUIHost& host)
	{
		const VkDevice device = host.m_Handles.m_Device;
		const VkAllocationCallbacks* allocator = host.m_Handles.m_AllocationCallbacks;
		u32 imageCount = 0;
		vkGetSwapchainImagesKHR(device, host.m_Swapchain, &imageCount, nullptr);
		host.m_Images.resize(imageCount);
		vkGetSwapchainImagesKHR(device, host.m_Swapchain, &imageCount, host.m_Images.data());
		host.m_ImageViews.assign(imageCount, VK_NULL_HANDLE);
		host.m_RenderFinishedSemaphores.assign(imageCount, VK_NULL_HANDLE);

		for (u32 i = 0; i < imageCount; ++i)
		{
			const VkImageViewCreateInfo viewInfo =
			{
				.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
				.image = host.m_Images[i],
				.viewType = VK_IMAGE_VIEW_TYPE_2D,
				.format = host.m_SwapchainFormat,
				.components =
				{
					VK_COMPONENT_SWIZZLE_IDENTITY,
					VK_COMPONENT_SWIZZLE_IDENTITY,
					VK_COMPONENT_SWIZZLE_IDENTITY,
					VK_COMPONENT_SWIZZLE_IDENTITY,
				},
				.subresourceRange =
				{
					.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
					.baseMipLevel = 0,
					.levelCount = 1,
					.baseArrayLayer = 0,
					.layerCount = 1,
				},
			};

			const VkSemaphoreCreateInfo semInfo =
			{
				.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO,
			};

			if (vkCreateImageView(device, &viewInfo, allocator, &host.m_ImageViews[i]) != VK_SUCCESS ||
				vkCreateSemaphore(device, &semInfo, allocator, &host.m_RenderFinishedSemaphores[i]) != VK_SUCCESS)
			{
				return false;
			}
		}

		return true;
	}

	void UpdateImGuiSwapchainState(editor::VulkanUIHost& host, bool formatChanged)
	{
		if (!host.m_IsImGuiVulkanInitialized)
		{
			return;
		}

		if (formatChanged)
		{
			ImGui_ImplVulkan_PipelineInfo pipelineInfo = {};
			pipelineInfo.PipelineRenderingCreateInfo =
			{
				.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO_KHR,
				.colorAttachmentCount = 1,
				.pColorAttachmentFormats = &host.m_SwapchainFormat,
			};

			ImGui_ImplVulkan_CreateMainPipeline(&pipelineInfo);

			if (host.m_FormatChanged != nullptr)
			{
				host.m_FormatChanged(host.m_FormatChangedContext, host.m_SwapchainFormat);
			}
		}
	}

	VkSwapchainKHR CreateSwapchainHandle(
		editor::VulkanUIHost& host,
		const VkSurfaceCapabilitiesKHR& capabilities,
		VkSurfaceFormatKHR surfaceFormat,
		VkPresentModeKHR presentMode,
		VkExtent2D extent,
		u32 imageCount,
		VkImageUsageFlags usage
	)
	{
		const VkDevice device = host.m_Handles.m_Device;
		const VkSwapchainKHR oldSwapchain = host.m_Swapchain;
		DestroySwapchainViewsAndSemaphores(host);
		const VkSwapchainCreateInfoKHR createInfo =
		{
			.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR,
			.surface = host.m_Handles.m_Surface,
			.minImageCount = imageCount,
			.imageFormat = surfaceFormat.format,
			.imageColorSpace = surfaceFormat.colorSpace,
			.imageExtent = extent,
			.imageArrayLayers = 1,
			.imageUsage = usage,
			.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE,
			.preTransform = capabilities.currentTransform,
			.compositeAlpha = PickCompositeAlpha(capabilities),
			.presentMode = presentMode,
			.clipped = VK_TRUE,
			.oldSwapchain = oldSwapchain,
		};

		VkSwapchainKHR newSwapchain = VK_NULL_HANDLE;
		const VkResult result = vkCreateSwapchainKHR(device, &createInfo, host.m_Handles.m_AllocationCallbacks, &newSwapchain);

		if (oldSwapchain != VK_NULL_HANDLE)
		{
			vkDestroySwapchainKHR(device, oldSwapchain, host.m_Handles.m_AllocationCallbacks);
		}

		if (result != VK_SUCCESS || newSwapchain == VK_NULL_HANDLE)
		{
			CORE_LOG_ERROR("vulkan ui: vkCreateSwapchainKHR failed (%d)", static_cast<int>(result));

			return VK_NULL_HANDLE;
		}

		return newSwapchain;
	}

	bool CreateOrRecreateSwapchain(editor::VulkanUIHost& host)
	{
		int pixelWidth = 0;
		int pixelHeight = 0;

		if (!SDL_GetWindowSizeInPixels(host.m_Window, &pixelWidth, &pixelHeight) || pixelWidth <= 0 || pixelHeight <= 0)
		{
			return false;
		}

		const VkPhysicalDevice physicalDevice = host.m_Handles.m_PhysicalDevice;
		const VkSurfaceKHR surface = host.m_Handles.m_Surface;
		VkSurfaceCapabilitiesKHR capabilities = {};

		if (vkGetPhysicalDeviceSurfaceCapabilitiesKHR(physicalDevice, surface, &capabilities) != VK_SUCCESS)
		{
			return false;
		}

		const VkExtent2D extent = ResolveSwapchainExtent(capabilities, pixelWidth, pixelHeight);

		if (extent.width == 0 || extent.height == 0)
		{
			return false;
		}

		vkDeviceWaitIdle(host.m_Handles.m_Device);
		const VkSurfaceFormatKHR surfaceFormat = PickSurfaceFormat(physicalDevice, surface);
		const VkPresentModeKHR presentMode = PickPresentMode(physicalDevice, surface, host.m_DisableVSync);

		u32 imageCount = std::max(capabilities.minImageCount + 1u, 3u);

		if (capabilities.maxImageCount > 0 && imageCount > capabilities.maxImageCount)
		{
			imageCount = capabilities.maxImageCount;
		}

		VkImageUsageFlags usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;

		if ((capabilities.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_SRC_BIT) != 0)
		{
			usage |= VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
		}

		host.m_Swapchain = CreateSwapchainHandle(host, capabilities, surfaceFormat, presentMode, extent, imageCount, usage);

		if (host.m_Swapchain == VK_NULL_HANDLE)
		{
			return false;
		}

		const bool formatChanged = host.m_IsImGuiVulkanInitialized && host.m_SwapchainFormat != surfaceFormat.format;
		host.m_SwapchainFormat = surfaceFormat.format;
		host.m_SwapchainColorSpace = surfaceFormat.colorSpace;
		host.m_PresentMode = presentMode;
		host.m_Extent = extent;
		host.m_SwapchainUsage = usage;
		host.m_MinImageCount = imageCount;
		host.m_NeedsRecreate = false;
		host.m_HasAcquiredImage = false;
		host.m_AcquiredImageIndex = ~0u;

		if (!CreateSwapchainViewsAndSemaphores(host))
		{
			DestroySwapchain(host);

			return false;
		}

		UpdateImGuiSwapchainState(host, formatChanged);

		return true;
	}

	bool CreateFrameSlots(editor::VulkanUIHost& host)
	{
		const VkDevice device = host.m_Handles.m_Device;
		const VkAllocationCallbacks* allocator = host.m_Handles.m_AllocationCallbacks;

		for (editor::VulkanUIFrameSlot& slot : host.m_Frames)
		{
			const VkCommandPoolCreateInfo poolInfo =
			{
				.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
				.flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT,
				.queueFamilyIndex = host.m_Handles.m_GraphicsQueueFamily,
			};

			const VkSemaphoreCreateInfo semInfo =
			{
				.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO,
			};

			const VkFenceCreateInfo fenceInfo =
			{
				.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO,
				.flags = VK_FENCE_CREATE_SIGNALED_BIT,
			};

			if (vkCreateCommandPool(device, &poolInfo, allocator, &slot.m_CommandPool) != VK_SUCCESS)
			{
				return false;
			}

			const VkCommandBufferAllocateInfo allocInfo =
			{
				.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
				.commandPool = slot.m_CommandPool,
				.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
				.commandBufferCount = 1,
			};

			if (vkAllocateCommandBuffers(device, &allocInfo, &slot.m_CommandBuffer) != VK_SUCCESS ||
				vkCreateSemaphore(device, &semInfo, allocator, &slot.m_ImageAcquired) != VK_SUCCESS ||
				vkCreateFence(device, &fenceInfo, allocator, &slot.m_InFlight) != VK_SUCCESS)
			{
				return false;
			}
		}

		return true;
	}

	void DestroyFrameSlots(editor::VulkanUIHost& host)
	{
		const VkDevice device = host.m_Handles.m_Device;
		const VkAllocationCallbacks* allocator = host.m_Handles.m_AllocationCallbacks;

		for (editor::VulkanUIFrameSlot& slot : host.m_Frames)
		{
			if (slot.m_InFlight != VK_NULL_HANDLE)
			{
				vkDestroyFence(device, slot.m_InFlight, allocator);
			}

			if (slot.m_ImageAcquired != VK_NULL_HANDLE)
			{
				vkDestroySemaphore(device, slot.m_ImageAcquired, allocator);
			}

			if (slot.m_CommandPool != VK_NULL_HANDLE)
			{
				vkDestroyCommandPool(device, slot.m_CommandPool, allocator);
			}

			slot = editor::VulkanUIFrameSlot{};
		}
	}

	u32 FindHostVisibleMemoryType(VkPhysicalDevice physicalDevice, u32 typeFilter, VkMemoryPropertyFlags properties)
	{
		VkPhysicalDeviceMemoryProperties memoryProperties = {};
		vkGetPhysicalDeviceMemoryProperties(physicalDevice, &memoryProperties);

		for (u32 i = 0; i < memoryProperties.memoryTypeCount; ++i)
		{
			if ((typeFilter & (1u << i)) != 0 &&
				(memoryProperties.memoryTypes[i].propertyFlags & properties) == properties)
			{
				return i;
			}
		}

		return ~0u;
	}

	void TransitionSwapchainImage(
		VkCommandBuffer commandBuffer,
		VkImage image,
		VkImageLayout oldLayout,
		VkImageLayout newLayout,
		VkPipelineStageFlags2 srcStage,
		VkAccessFlags2 srcAccess,
		VkPipelineStageFlags2 dstStage,
		VkAccessFlags2 dstAccess
	)
	{
		const VkImageMemoryBarrier2 barrier =
		{
			.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
			.srcStageMask = srcStage,
			.srcAccessMask = srcAccess,
			.dstStageMask = dstStage,
			.dstAccessMask = dstAccess,
			.oldLayout = oldLayout,
			.newLayout = newLayout,
			.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
			.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
			.image = image,
			.subresourceRange =
			{
				.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
				.baseMipLevel = 0,
				.levelCount = 1,
				.baseArrayLayer = 0,
				.layerCount = 1,
			},
		};

		const VkDependencyInfo dependency =
		{
			.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
			.imageMemoryBarrierCount = 1,
			.pImageMemoryBarriers = &barrier,
		};

		vkCmdPipelineBarrier2(commandBuffer, &dependency);
	}

	bool RecordImGuiPass(
		editor::VulkanUIHost& host,
		const editor::VulkanUIFrameSlot& slot,
		u32 imageIndex,
		const float clearColor[4]
	)
	{
		if (vkResetCommandPool(host.m_Handles.m_Device, slot.m_CommandPool, 0) != VK_SUCCESS)
		{
			return false;
		}

		const VkCommandBufferBeginInfo beginInfo =
		{
			.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
			.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
		};

		if (vkBeginCommandBuffer(slot.m_CommandBuffer, &beginInfo) != VK_SUCCESS)
		{
			return false;
		}

		TransitionSwapchainImage
		(
			slot.m_CommandBuffer,
			host.m_Images[imageIndex],
			VK_IMAGE_LAYOUT_UNDEFINED,
			VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
			VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
			0,
			VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
			VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT
		);

		VkRenderingAttachmentInfo colorAttachment =
		{
			.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
			.imageView = host.m_ImageViews[imageIndex],
			.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
			.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR,
			.storeOp = VK_ATTACHMENT_STORE_OP_STORE,
		};

		colorAttachment.clearValue.color.float32[0] = clearColor[0];
		colorAttachment.clearValue.color.float32[1] = clearColor[1];
		colorAttachment.clearValue.color.float32[2] = clearColor[2];
		colorAttachment.clearValue.color.float32[3] = clearColor[3];

		const VkRenderingInfo renderingInfo =
		{
			.sType = VK_STRUCTURE_TYPE_RENDERING_INFO,
			.renderArea =
			{
			    { 0, 0 },
			    host.m_Extent,
			},
			.layerCount = 1,
			.colorAttachmentCount = 1,
			.pColorAttachments = &colorAttachment,
		};

		vkCmdBeginRendering(slot.m_CommandBuffer, &renderingInfo);
		editor::BeginVulkanCanvasFrame(host.m_Canvas, host.m_FrameSlot, host.m_SwapchainFormat);
		ImGui_ImplVulkan_RenderDrawData(ImGui::GetDrawData(), slot.m_CommandBuffer);
		editor::EndVulkanCanvasFrame(host.m_Canvas);
		vkCmdEndRendering(slot.m_CommandBuffer);

		TransitionSwapchainImage
		(
			slot.m_CommandBuffer,
			host.m_Images[imageIndex],
			VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
			VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
			VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
			VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
			VK_PIPELINE_STAGE_2_NONE,
			0
		);

		return vkEndCommandBuffer(slot.m_CommandBuffer) == VK_SUCCESS;
	}

	bool SubmitImGuiPass(const editor::VulkanUIHost& host, const editor::VulkanUIFrameSlot& slot, u32 imageIndex)
	{
		if (vkResetFences(host.m_Handles.m_Device, 1, &slot.m_InFlight) != VK_SUCCESS)
		{
			return false;
		}

		const VkSemaphoreSubmitInfo waitSemaphore =
		{
			.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO,
			.semaphore = slot.m_ImageAcquired,
			.stageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
		};

		const VkCommandBufferSubmitInfo commandSubmit =
		{
			.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO,
			.commandBuffer = slot.m_CommandBuffer,
		};

		const VkSemaphoreSubmitInfo signalSemaphore =
		{
			.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO,
			.semaphore = host.m_RenderFinishedSemaphores[imageIndex],
			// the present transition is the last write of the image and runs after the colour output stage: the signal must cover it
			.stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
		};

		const VkSubmitInfo2 submitInfo =
		{
			.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO_2,
			.waitSemaphoreInfoCount = 1,
			.pWaitSemaphoreInfos = &waitSemaphore,
			.commandBufferInfoCount = 1,
			.pCommandBufferInfos = &commandSubmit,
			.signalSemaphoreInfoCount = 1,
			.pSignalSemaphoreInfos = &signalSemaphore,
		};

		const VkResult result = vkQueueSubmit2(host.m_Handles.m_GraphicsQueue, 1, &submitInfo, slot.m_InFlight);

		if (result != VK_SUCCESS)
		{
			CORE_LOG_ERROR("vulkan ui: vkQueueSubmit2 failed (%d)", static_cast<int>(result));

			return false;
		}

		return true;
	}

	bool IsFourByteScreenshotFormat(VkFormat format, SDL_PixelFormat& outSdlFormat)
	{
		if (format == VK_FORMAT_B8G8R8A8_UNORM || format == VK_FORMAT_B8G8R8A8_SRGB)
		{
			outSdlFormat = SDL_PIXELFORMAT_BGRA32;

			return true;
		}

		if (format == VK_FORMAT_R8G8B8A8_UNORM || format == VK_FORMAT_R8G8B8A8_SRGB)
		{
			outSdlFormat = SDL_PIXELFORMAT_RGBA32;

			return true;
		}

		return false;
	}

	bool CopySwapchainImageToBuffer(
		const editor::VulkanUIHost& host,
		VkImage sourceImage,
		VkBuffer stagingBuffer,
		VkCommandPool copyPool
	)
	{
		const VkDevice device = host.m_Handles.m_Device;
		const VkCommandBufferAllocateInfo cmdAlloc =
		{
			.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
			.commandPool = copyPool,
			.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
			.commandBufferCount = 1,
		};

		VkCommandBuffer copyCmd = VK_NULL_HANDLE;
		const VkCommandBufferBeginInfo cmdBegin =
		{
			.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
			.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
		};

		if (vkAllocateCommandBuffers(device, &cmdAlloc, &copyCmd) != VK_SUCCESS ||
			vkBeginCommandBuffer(copyCmd, &cmdBegin) != VK_SUCCESS)
		{
			return false;
		}

		TransitionSwapchainImage
		(
			copyCmd,
			sourceImage,
			VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
			VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
			VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
			VK_ACCESS_2_MEMORY_WRITE_BIT,
			VK_PIPELINE_STAGE_2_COPY_BIT,
			VK_ACCESS_2_TRANSFER_READ_BIT
		);

		const VkBufferImageCopy region =
		{
			.imageSubresource =
			{
				.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
				.mipLevel = 0,
				.baseArrayLayer = 0,
				.layerCount = 1,
			},
			.imageExtent = { host.m_Extent.width, host.m_Extent.height, 1 },
		};

		vkCmdCopyImageToBuffer(copyCmd, sourceImage, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, stagingBuffer, 1, &region);

		TransitionSwapchainImage
		(
			copyCmd,
			sourceImage,
			VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
			VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
			VK_PIPELINE_STAGE_2_COPY_BIT,
			VK_ACCESS_2_TRANSFER_READ_BIT,
			VK_PIPELINE_STAGE_2_NONE,
			0
		);

		if (vkEndCommandBuffer(copyCmd) != VK_SUCCESS)
		{
			return false;
		}

		const VkCommandBufferSubmitInfo cmdSubmit =
		{
			.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO,
			.commandBuffer = copyCmd,
		};

		const VkSubmitInfo2 submit =
		{
			.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO_2,
			.commandBufferInfoCount = 1,
			.pCommandBufferInfos = &cmdSubmit,
		};

		if (vkQueueSubmit2(host.m_Handles.m_GraphicsQueue, 1, &submit, VK_NULL_HANDLE) != VK_SUCCESS)
		{
			return false;
		}

		vkDeviceWaitIdle(device);

		return true;
	}

	bool WriteMappedPixelsToPNG(const void* pixels, u32 width, u32 height, SDL_PixelFormat format, const char* path)
	{
		SDL_Surface* raw = SDL_CreateSurfaceFrom
		(
			static_cast<int>(width),
			static_cast<int>(height),
			format,
			const_cast<void*>(pixels),
			static_cast<int>(width * 4u)
		);

		if (raw == nullptr)
		{
			return false;
		}

		SDL_Surface* rgb = SDL_ConvertSurface(raw, SDL_PIXELFORMAT_RGB24);
		SDL_DestroySurface(raw);

		if (rgb == nullptr)
		{
			return false;
		}

		const bool saved = SDL_SavePNG(rgb, path);
		SDL_DestroySurface(rgb);

		return saved;
	}
} // namespace

namespace editor
{
	bool InitVulkanUIHost(editor::VulkanUIHost& host, SDL_Window* window, render::Device& device, bool disableVSync)
	{
		host = editor::VulkanUIHost{};
		host.m_Window = window;
		host.m_RenderDevice = &device;
		host.m_DisableVSync = disableVSync;

		if (window == nullptr || !render::GetVulkanPresentationHandles(device, host.m_Handles))
		{
			CORE_LOG_ERROR("vulkan ui: render device has no native Vulkan presentation surface");

			return false;
		}

		if (!CreateOrRecreateSwapchain(host) || !CreateFrameSlots(host) ||
			!ImGui_ImplVulkan_LoadFunctions(VK_API_VERSION_1_3, LoadVulkanFunction, host.m_Handles.m_Instance))
		{
			ShutdownVulkanUIHost(host);

			return false;
		}

		if (!ImGui_ImplSDL3_InitForVulkan(window))
		{
			CORE_LOG_ERROR("vulkan ui: ImGui_ImplSDL3_InitForVulkan failed: %s", SDL_GetError());
			ShutdownVulkanUIHost(host);

			return false;
		}

		host.m_IsImGuiSDLInitialized = true;

		ImGui_ImplVulkan_InitInfo initInfo = {};
		initInfo.ApiVersion = VK_API_VERSION_1_3;
		initInfo.Instance = host.m_Handles.m_Instance;
		initInfo.PhysicalDevice = host.m_Handles.m_PhysicalDevice;
		initInfo.Device = host.m_Handles.m_Device;
		initInfo.QueueFamily = host.m_Handles.m_GraphicsQueueFamily;
		initInfo.Queue = host.m_Handles.m_GraphicsQueue;
		initInfo.DescriptorPoolSize = IMGUI_DESCRIPTOR_POOL_SIZE;
		initInfo.MinImageCount = host.m_MinImageCount;
		initInfo.ImageCount = static_cast<u32>(host.m_Images.size());
		initInfo.PipelineCache = host.m_Handles.m_PipelineCache;
		initInfo.UseDynamicRendering = true;
		initInfo.PipelineInfoMain.MSAASamples = VK_SAMPLE_COUNT_1_BIT;
		initInfo.PipelineInfoMain.PipelineRenderingCreateInfo =
		{
			.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO_KHR,
			.colorAttachmentCount = 1,
			.pColorAttachmentFormats = &host.m_SwapchainFormat,
		};

		initInfo.Allocator = host.m_Handles.m_AllocationCallbacks;
		initInfo.CheckVkResultFn = CheckImGuiVulkanResult;

		if (!ImGui_ImplVulkan_Init(&initInfo))
		{
			CORE_LOG_ERROR("vulkan ui: ImGui_ImplVulkan_Init failed");
			ShutdownVulkanUIHost(host);

			return false;
		}

		host.m_IsImGuiVulkanInitialized = true;
		host.m_IsReady = true;
		MARK_UNUSED(editor::InitVulkanCanvas
		(
			host.m_Canvas,
			host.m_Handles.m_Instance,
			host.m_Handles.m_PhysicalDevice,
			host.m_Handles.m_Device,
			host.m_Handles.m_PipelineCache,
			host.m_Handles.m_AllocationCallbacks,
			host.m_SwapchainFormat
		));

		CORE_LOG_INFO
		(
			"vulkan ui: unified native Vulkan swapchain %ux%u (%u images, format %d, present mode %d)",
			host.m_Extent.width,
			host.m_Extent.height,
			static_cast<u32>(host.m_Images.size()),
			static_cast<int>(host.m_SwapchainFormat),
			static_cast<int>(host.m_PresentMode)
		);

		return true;
	}

	void ShutdownVulkanUIHost(editor::VulkanUIHost& host)
	{
		if (host.m_Handles.m_Device != VK_NULL_HANDLE)
		{
			vkDeviceWaitIdle(host.m_Handles.m_Device);
		}

		FlushRetiredDescriptors(host);
		editor::ShutdownVulkanCanvas(host.m_Canvas);

		if (host.m_IsImGuiVulkanInitialized)
		{
			ImGui_ImplVulkan_Shutdown();
			host.m_IsImGuiVulkanInitialized = false;
		}

		if (host.m_IsImGuiSDLInitialized)
		{
			ImGui_ImplSDL3_Shutdown();
			host.m_IsImGuiSDLInitialized = false;
		}

		if (host.m_Handles.m_Device != VK_NULL_HANDLE)
		{
			DestroyFrameSlots(host);
			DestroySwapchain(host);
		}

		host = editor::VulkanUIHost{};
	}

	ui::CanvasGPUHost GetVulkanCanvasOptions(editor::VulkanUIHost& host)
	{
		ui::CanvasGPUHost options;

		if (host.m_IsReady && host.m_Canvas.m_IsReady)
		{
			options.m_DrawCallback = editor::VulkanCanvasDrawCallback;
			options.m_Context = &host.m_Canvas;
		}

		return options;
	}

	void NewVulkanUIFrame(editor::VulkanUIHost& host)
	{
		if (!host.m_IsReady)
		{
			return;
		}

		FlushRetiredDescriptors(host);
		ImGui_ImplVulkan_NewFrame();
	}

	bool RenderVulkanUIFrame(editor::VulkanUIHost& host, const float clearColor[4])
	{
		host.m_HasAcquiredImage = false;

		if (!host.m_IsReady)
		{
			return false;
		}

		int pixelWidth = 0;
		int pixelHeight = 0;
		SDL_GetWindowSizeInPixels(host.m_Window, &pixelWidth, &pixelHeight);

		if (pixelWidth <= 0 || pixelHeight <= 0)
		{
			return false;
		}

		if (host.m_NeedsRecreate || host.m_Swapchain == VK_NULL_HANDLE || static_cast<u32>(pixelWidth) != host.m_Extent.width ||
			static_cast<u32>(pixelHeight) != host.m_Extent.height)
		{
			if (!CreateOrRecreateSwapchain(host))
			{
				return false;
			}
		}

		const VkDevice device = host.m_Handles.m_Device;
		editor::VulkanUIFrameSlot& slot = host.m_Frames[host.m_FrameSlot];

		if (vkWaitForFences(device, 1, &slot.m_InFlight, VK_TRUE, FENCE_TIMEOUT_NANOSECONDS) != VK_SUCCESS)
		{
			return false;
		}

		u32 imageIndex = 0;
		const VkResult acquireResult = vkAcquireNextImageKHR
		(
			device,
			host.m_Swapchain,
			FENCE_TIMEOUT_NANOSECONDS,
			slot.m_ImageAcquired,
			VK_NULL_HANDLE,
			&imageIndex
		);

		if (acquireResult == VK_ERROR_OUT_OF_DATE_KHR)
		{
			host.m_NeedsRecreate = true;

			return false;
		}

		if (acquireResult == VK_SUBOPTIMAL_KHR)
		{
			host.m_NeedsRecreate = true;
		}
		else if (acquireResult != VK_SUCCESS)
		{
			CORE_LOG_ERROR("vulkan ui: vkAcquireNextImageKHR failed (%d)", static_cast<int>(acquireResult));

			return false;
		}

		if (!RecordImGuiPass(host, slot, imageIndex, clearColor) ||
			!SubmitImGuiPass(host, slot, imageIndex))
		{
			host.m_NeedsRecreate = true;

			return false;
		}

		host.m_AcquiredImageIndex = imageIndex;
		host.m_HasAcquiredImage = true;

		return true;
	}

	void PresentVulkanUIFrame(editor::VulkanUIHost& host)
	{
		if (!host.m_IsReady || !host.m_HasAcquiredImage)
		{
			return;
		}

		const VkSemaphore waitSemaphore = host.m_RenderFinishedSemaphores[host.m_AcquiredImageIndex];
		const VkPresentInfoKHR presentInfo =
		{
			.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR,
			.waitSemaphoreCount = 1,
			.pWaitSemaphores = &waitSemaphore,
			.swapchainCount = 1,
			.pSwapchains = &host.m_Swapchain,
			.pImageIndices = &host.m_AcquiredImageIndex,
		};

		const VkResult presentResult = vkQueuePresentKHR(host.m_Handles.m_GraphicsQueue, &presentInfo);

		if (presentResult == VK_ERROR_OUT_OF_DATE_KHR || presentResult == VK_SUBOPTIMAL_KHR)
		{
			host.m_NeedsRecreate = true;
		}
		else if (presentResult != VK_SUCCESS)
		{
			CORE_LOG_ERROR("vulkan ui: vkQueuePresentKHR failed (%d)", static_cast<int>(presentResult));
		}

		host.m_HasAcquiredImage = false;
		host.m_FrameSlot = (host.m_FrameSlot + 1) % editor::VULKAN_UI_FRAMES_IN_FLIGHT;
	}

	bool SaveVulkanUIScreenshot(editor::VulkanUIHost& host, const char* path)
	{
		SDL_PixelFormat sdlFormat = SDL_PIXELFORMAT_UNKNOWN;

		if (!host.m_IsReady || !host.m_HasAcquiredImage || path == nullptr ||
			(host.m_SwapchainUsage & VK_IMAGE_USAGE_TRANSFER_SRC_BIT) == 0 ||
			!IsFourByteScreenshotFormat(host.m_SwapchainFormat, sdlFormat))
		{
			return false;
		}

		const VkDevice device = host.m_Handles.m_Device;
		const VkAllocationCallbacks* allocator = host.m_Handles.m_AllocationCallbacks;
		const VkDeviceSize byteSize = static_cast<VkDeviceSize>(host.m_Extent.width) * host.m_Extent.height * 4u;
		const VkImage sourceImage = host.m_Images[host.m_AcquiredImageIndex];

		vkDeviceWaitIdle(device);

		const VkBufferCreateInfo bufferInfo =
		{
			.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
			.size = byteSize,
			.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT,
			.sharingMode = VK_SHARING_MODE_EXCLUSIVE,
		};

		VkBuffer stagingBuffer = VK_NULL_HANDLE;
		VkDeviceMemory stagingMemory = VK_NULL_HANDLE;
		VkCommandPool copyPool = VK_NULL_HANDLE;
		bool saved = false;

		if (vkCreateBuffer(device, &bufferInfo, allocator, &stagingBuffer) == VK_SUCCESS)
		{
			VkMemoryRequirements memReq = {};
			vkGetBufferMemoryRequirements(device, stagingBuffer, &memReq);
			const u32 memoryType = FindHostVisibleMemoryType
			(
				host.m_Handles.m_PhysicalDevice,
				memReq.memoryTypeBits,
				VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT
			);

			const VkMemoryAllocateInfo allocInfo =
			{
				.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
				.allocationSize = memReq.size,
				.memoryTypeIndex = memoryType,
			};

			const VkCommandPoolCreateInfo poolInfo =
			{
				.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
				.flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT,
				.queueFamilyIndex = host.m_Handles.m_GraphicsQueueFamily,
			};

			const bool prepared = memoryType != ~0u &&
				vkAllocateMemory(device, &allocInfo, allocator, &stagingMemory) == VK_SUCCESS &&
				vkBindBufferMemory(device, stagingBuffer, stagingMemory, 0) == VK_SUCCESS &&
				vkCreateCommandPool(device, &poolInfo, allocator, &copyPool) == VK_SUCCESS &&
				CopySwapchainImageToBuffer(host, sourceImage, stagingBuffer, copyPool);

			void* mapped = nullptr;

			if (prepared &&
				vkMapMemory(device, stagingMemory, 0, byteSize, 0, &mapped) == VK_SUCCESS)
			{
				saved = WriteMappedPixelsToPNG(mapped, host.m_Extent.width, host.m_Extent.height, sdlFormat, path);

				vkUnmapMemory(device, stagingMemory);
			}
		}

		if (copyPool != VK_NULL_HANDLE)
		{
			vkDestroyCommandPool(device, copyPool, allocator);
		}

		if (stagingBuffer != VK_NULL_HANDLE)
		{
			vkDestroyBuffer(device, stagingBuffer, allocator);
		}

		if (stagingMemory != VK_NULL_HANDLE)
		{
			vkFreeMemory(device, stagingMemory, allocator);
		}

		return saved;
	}

	void MarkVulkanSwapchainDirty(editor::VulkanUIHost& host)
	{
		host.m_NeedsRecreate = true;
	}

	u64 SyncVulkanPanelTexture(
		editor::VulkanUIHost& host,
		editor::VulkanPanelTexture& slot,
		const render::Device& device,
		render::TextureHandle handle
	)
	{
		if (!host.m_IsReady)
		{
			return 0;
		}

		const VkImageView view = render::GetVulkanTextureView(device, handle);

		if (view == VK_NULL_HANDLE)
		{
			if (slot.m_DescriptorSet != VK_NULL_HANDLE)
			{
				host.m_RetiredDescriptors.push_back(slot.m_DescriptorSet);
			}

			slot = editor::VulkanPanelTexture{};

			return 0;
		}

		if (slot.m_Handle.m_Index == handle.m_Index && slot.m_Handle.m_Generation == handle.m_Generation &&
			slot.m_View == view && slot.m_DescriptorSet != VK_NULL_HANDLE)
		{
			return static_cast<u64>(reinterpret_cast<std::uintptr_t>(slot.m_DescriptorSet));
		}

		if (slot.m_DescriptorSet != VK_NULL_HANDLE)
		{
			// Defer removal until the next frame so the current frame's ImDrawData stays valid.
			host.m_RetiredDescriptors.push_back(slot.m_DescriptorSet);
		}

		const VkImageLayout layout = render::GetVulkanTextureLayout(device, handle);
		const VkImageLayout sampleLayout =
			layout == VK_IMAGE_LAYOUT_UNDEFINED
			? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL
			: layout;
		slot.m_DescriptorSet = ImGui_ImplVulkan_AddTexture(view, sampleLayout);
		slot.m_Handle = handle;
		slot.m_View = view;

		return static_cast<u64>(reinterpret_cast<std::uintptr_t>(slot.m_DescriptorSet));
	}

	void ReleaseVulkanPanelTexture(editor::VulkanUIHost& host, editor::VulkanPanelTexture& slot)
	{
		if (slot.m_DescriptorSet != VK_NULL_HANDLE && host.m_IsImGuiVulkanInitialized)
		{
			if (host.m_Handles.m_Device != VK_NULL_HANDLE)
			{
				vkDeviceWaitIdle(host.m_Handles.m_Device);
			}

			ImGui_ImplVulkan_RemoveTexture(slot.m_DescriptorSet);
		}

		slot = editor::VulkanPanelTexture{};
	}
} // namespace editor
