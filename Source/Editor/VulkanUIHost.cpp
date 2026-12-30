// Source/Editor/VulkanUIHost.cpp
// The editor's native Vulkan 1.3 swapchain and ImGui_ImplVulkan host. See VulkanUIHost.h.

#include "Editor/VulkanUIHost.h"

#include <algorithm>
#include <cstdint>
#include <utility>

#include "SDL3/SDL.h"
#include "imgui.h"

#include "imgui_impl_sdl3.h"
#include "imgui_impl_vulkan.h"

#include "Core/Log.h"
#include "Editor/RetiredDescriptorAge.h"
#include "Editor/Screenshot.h"
#include "Editor/VulkanDeviceLoss.h"

namespace
{

	constexpr u32 IMGUI_DESCRIPTOR_POOL_SIZE = 64;
	constexpr u64 FENCE_TIMEOUT_NANOSECONDS = ~0ull;

	static_assert(editor::VULKAN_RESULT_SUCCESS == VK_SUCCESS);
	static_assert(editor::VULKAN_RESULT_DEVICE_LOST == VK_ERROR_DEVICE_LOST);

	i32 CallWaitForFence(void* device, const void* fence)
	{
		return vkWaitForFences
		(
			static_cast<VkDevice>(device),
			1,
			static_cast<const VkFence*>(fence),
			VK_TRUE,
			FENCE_TIMEOUT_NANOSECONDS
		);
	}

	i32 CallWaitForDeviceIdle(void* device)
	{
		return vkDeviceWaitIdle(static_cast<VkDevice>(device));
	}

	// The waits of the host: the real Vulkan calls (tests give the rules in VulkanDeviceLoss.h their own row).
	constexpr editor::VulkanWaitCalls REAL_WAIT_CALLS =
	{
		.m_WaitForFence = CallWaitForFence,
		.m_WaitForDeviceIdle = CallWaitForDeviceIdle,
	};

	// Waits for the device to go idle before sets, frames or a swapchain are freed. True when that is safe now: the device went
	// idle, or it is lost. A wait that failed for another reason (out of memory) leaves the GPU possibly still reading.
	bool WaitForHostIdleBeforeFreeing(editor::VulkanUIHost& host)
	{
		return editor::WaitForIdleBeforeFreeing(REAL_WAIT_CALLS, host.m_Handles.m_Device, host.m_IsDeviceLost);
	}

	PFN_vkVoidFunction LoadVulkanFunction(const char* functionName, void* userData)
	{
		return vkGetInstanceProcAddr(static_cast<VkInstance>(userData), functionName);
	}

	// ImGui's texture id for a descriptor set. A non-dispatchable Vulkan handle is a pointer on 64-bit targets and a plain
	// u64 on 32-bit ones (armv7), where reinterpret_cast to an integer is ill-formed; two overloads, so only the one that
	// matches the target is instantiated.
	template <typename Object>
	u64 DescriptorHandleToTextureID(Object* handle)
	{
		return static_cast<u64>(reinterpret_cast<std::uintptr_t>(handle));
	}

	// Used where a descriptor set handle is a plain integer (32-bit targets); unused where it is a pointer.
	[[maybe_unused]] u64 DescriptorHandleToTextureID(u64 handle)
	{
		return handle;
	}

	void CheckImGuiVulkanResult(VkResult result)
	{
		if (result != VK_SUCCESS)
		{
			CORE_LOG_ERROR("vulkan ui: ImGui_ImplVulkan error %d", static_cast<int>(result));
		}
	}

	// The first of `formats` that has format `target` and the sRGB nonlinear colour space, or nullptr.
	const VkSurfaceFormatKHR* FindSurfaceFormat(const std::vector<VkSurfaceFormatKHR>& formats, VkFormat target)
	{
		for (const VkSurfaceFormatKHR& candidate : formats)
		{
			const bool isMatch = candidate.format == target && candidate.colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;

			if (isMatch)
			{
				return &candidate;
			}
		}

		return nullptr;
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
			const VkSurfaceFormatKHR* const found = FindSurfaceFormat(formats, target);

			if (found != nullptr)
			{
				return *found;
			}
		}

		return formats.empty()
			? VkSurfaceFormatKHR{ .format = VK_FORMAT_B8G8R8A8_UNORM, .colorSpace = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR }
			: formats[0];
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
			.width = std::clamp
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

	// Every UI pass has finished (the caller waited for the device to be idle): textures destroyed meanwhile can go now.
	void FinishAllExternalFrames(editor::VulkanUIHost& host)
	{
		if (host.m_RenderDevice != nullptr)
		{
			render::FinishVulkanExternalFrame(*host.m_RenderDevice, render::EVERY_EXTERNAL_FRAME_FINISHED);
		}
	}

	// Frees the retired panel descriptor sets that no queued frame can read any more.
	//
	// Which frames can read a retired set:
	//   - A set is retired while the UI of the frame is built, when m_SubmitCount frames have been submitted.
	//   - Those frames may read it.
	//   - So may the frame being built (its draw data can still hold the old texture id).
	//   - That frame is submit number m_SubmitCount + 1 at the latest.
	//
	// After that frame:
	//   - Later frames draw the replacement.
	//
	// Why the set is then unused:
	//   - Every submit signals its frame slot's fence.
	//   - A fence signal covers the earlier submissions of the same queue.
	//   - RenderVulkanUIFrame waits for the slot's fence before it reuses the slot.
	//   - The slot is reused after at most VULKAN_UI_FRAMES_IN_FLIGHT submits.
	//     The slot only advances after a submit, in PresentVulkanUIFrame.
	//
	// Result:
	//   - So once m_SubmitCount has grown by more than VULKAN_UI_FRAMES_IN_FLIGHT since the retire, the set is unused.
	//   - By then submit number (retire count + 1) has finished.
	//   - Until then the set is kept.
	//
	// `isFullFlush` waits for the device and frees everything (shutdown, or too many sets waiting).
	void FlushRetiredDescriptors(editor::VulkanUIHost& host, bool isFullFlush)
	{
		const bool isRetiredEmpty = host.m_RetiredDescriptors.empty();

		if (isRetiredEmpty || !host.m_IsImGuiVulkanInitialized)
		{
			host.m_RetiredDescriptors.clear();

			return;
		}

		const bool hasDevice = host.m_Handles.m_Device != VK_NULL_HANDLE;
		const auto waitForIdle = [&host]()
		{
			return WaitForHostIdleBeforeFreeing(host);
		};

		const auto removeRetiredTexture = [](const editor::VulkanRetiredDescriptor& retired)
		{
			if (retired.m_Set != VK_NULL_HANDLE)
			{
				ImGui_ImplVulkan_RemoveTexture(retired.m_Set);
			}
		};

		// a failed idle wait keeps every set: the GPU may still read them
		const bool isFreedAfterWait = editor::FlushRetiredDescriptorSets
		(
			host.m_RetiredDescriptors,
			host.m_SubmitCount,
			editor::VULKAN_UI_FRAMES_IN_FLIGHT,
			isFullFlush,
			hasDevice,
			waitForIdle,
			removeRetiredTexture
		);

		// the views the descriptors pointed at (queued for destruction when the picture was replaced) go once the device is idle
		if (isFreedAfterWait)
		{
			FinishAllExternalFrames(host);
		}
	}

	void DestroySemaphores(editor::VulkanUIHost& host, std::vector<VkSemaphore>& semaphores)
	{
		for (VkSemaphore semaphore : semaphores)
		{
			if (semaphore != VK_NULL_HANDLE)
			{
				vkDestroySemaphore(host.m_Handles.m_Device, semaphore, host.m_Handles.m_AllocationCallbacks);
			}
		}

		semaphores.clear();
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

		DestroySemaphores(host, host.m_RetiredSemaphores);
		host.m_RetiredSemaphores.swap(host.m_RenderFinishedSemaphores);
	}

	void DestroySwapchain(editor::VulkanUIHost& host)
	{
		DestroySwapchainViewsAndSemaphores(host);
		DestroySemaphores(host, host.m_RetiredSemaphores);
		editor::DestroyVulkanPreRotation(host.m_PreRotation, host.m_Handles);

		if (host.m_Swapchain != VK_NULL_HANDLE)
		{
			vkDestroySwapchainKHR(host.m_Handles.m_Device, host.m_Swapchain, host.m_Handles.m_AllocationCallbacks);

			host.m_Swapchain = VK_NULL_HANDLE;
		}

		host.m_Extent = {};
		host.m_DisplayExtent = {};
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
					.r = VK_COMPONENT_SWIZZLE_IDENTITY,
					.g = VK_COMPONENT_SWIZZLE_IDENTITY,
					.b = VK_COMPONENT_SWIZZLE_IDENTITY,
					.a = VK_COMPONENT_SWIZZLE_IDENTITY,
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

			const VkResult viewResult = vkCreateImageView(device, &viewInfo, allocator, &host.m_ImageViews[i]);

			if (viewResult != VK_SUCCESS)
			{
				return false;
			}

			VkSemaphore& finishedSemaphore = host.m_RenderFinishedSemaphores[i];
			const VkResult semaphoreResult = vkCreateSemaphore(device, &semInfo, allocator, &finishedSemaphore);

			if (semaphoreResult != VK_SUCCESS)
			{
				return false;
			}
		}

		return true;
	}

	// Rebuilds the pipelines that draw into the swapchain when they were made for another format or turn. They are compared with
	// what they were last made for, not with the previous swapchain: there may have been none in between (background, a lost
	// surface, a failed creation).
	void UpdateImGuiSwapchainState(editor::VulkanUIHost& host)
	{
		const bool formatChanged = host.m_PipelineFormat != host.m_SwapchainFormat;
		const bool rotationChanged = host.m_PipelineRotation != host.m_PreRotation.m_Rotation;
		host.m_PipelineFormat = host.m_SwapchainFormat;
		host.m_PipelineRotation = host.m_PreRotation.m_Rotation;

		// the first swapchain: the pipelines are made for it afterwards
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
		}

		if ((formatChanged || rotationChanged) && host.m_SwapchainChanged != nullptr)
		{
			host.m_SwapchainChanged(host.m_SwapchainChangedContext, host.m_SwapchainFormat, host.m_PreRotation.m_Rotation);
		}
	}

	VkSwapchainKHR CreateSwapchainHandle
	(
		editor::VulkanUIHost& host,
		const VkSurfaceCapabilitiesKHR& capabilities,
		VkSurfaceFormatKHR surfaceFormat,
		VkPresentModeKHR presentMode,
		VkExtent2D extent,
		u32 imageCount,
		VkImageUsageFlags usage,
		VkSurfaceTransformFlagBitsKHR preTransform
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
			.preTransform = preTransform,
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

	// The two sizes of a swapchain: the UI's (the window's pixels) and the image's (the display's native orientation).
	struct SwapchainExtents
	{
		VkExtent2D m_Display = {};
		VkExtent2D m_Swapchain = {};
	};

	editor::PixelSize PixelSizeOf(VkExtent2D extent)
	{
		return
		{
			.m_Width = extent.width,
			.m_Height = extent.height,
		};
	}

	VkExtent2D ExtentOf(editor::PixelSize size)
	{
		return { .width = size.m_Width, .height = size.m_Height };
	}

	// A phone in landscape reports a quarter turn: the UI keeps the window's size and the swapchain image takes the native
	// (turned) size, clamped to the surface's image extent range (TurnedSwapchainSizes of PreRotation.h).
	SwapchainExtents ResolveSwapchainExtents
	(
		const VkSurfaceCapabilitiesKHR& capabilities,
		int pixelWidth,
		int pixelHeight,
		editor::SurfaceRotation rotation
	)
	{
		if (!editor::NeedsPreRotation(rotation))
		{
			const VkExtent2D extent = ResolveSwapchainExtent(capabilities, pixelWidth, pixelHeight);

			return
			{
				.m_Display = extent,
				.m_Swapchain = extent,
			};
		}

		const editor::PixelSize window =
		{
			.m_Width = static_cast<u32>(pixelWidth),
			.m_Height = static_cast<u32>(pixelHeight),
		};

		const editor::TurnedSizes sizes = editor::TurnedSwapchainSizes
		(
			window,
			PixelSizeOf(capabilities.minImageExtent),
			PixelSizeOf(capabilities.maxImageExtent),
			rotation
		);

		return
		{
			.m_Display = ExtentOf(sizes.m_Display),
			.m_Swapchain = ExtentOf(sizes.m_Swapchain),
		};
	}

	// The swapchain image views and semaphores, then the turned ImGui pipeline when the surface is turned.
	bool CreateImageResources
	(
		editor::VulkanUIHost& host,
		editor::SurfaceRotation rotation,
		const VkSurfaceCapabilitiesKHR& capabilities
	)
	{
		if (!CreateSwapchainViewsAndSemaphores(host))
		{
			return false;
		}

		if (editor::NeedsPreRotation(rotation))
		{
			const bool isTurnedUICreated =
				editor::CreateVulkanPreRotation(host.m_PreRotation, host.m_Handles, rotation, host.m_SwapchainFormat);

			if (!isTurnedUICreated)
			{
				return false;
			}
		}

		const VkExtent2D image = host.m_Extent;
		const VkExtent2D ui = host.m_DisplayExtent;
		const VkExtent2D surface = capabilities.currentExtent;
		const u32 degrees = static_cast<u32>(rotation) * editor::DEGREES_PER_QUARTER_TURN;
		CORE_LOG_INFO("vulkan ui: swapchain image %ux%u, turned %u degrees", image.width, image.height, degrees);
		CORE_LOG_INFO("vulkan ui: UI %ux%u, surface currentExtent %ux%u", ui.width, ui.height, surface.width, surface.height);

		return true;
	}

	// The surface after ReleaseVulkanUISurface: made again from the window's current native window; false while there
	// is none.
	bool RecreateSurface(editor::VulkanUIHost& host)
	{
		if (host.m_RenderDevice == nullptr)
		{
			return false;
		}

		if (!render::RecreateVulkanPresentationSurface(*host.m_RenderDevice, host.m_Window))
		{
			return false;
		}

		render::VulkanPresentationHandles handles;

		if (!render::FindVulkanPresentationHandles(*host.m_RenderDevice, handles))
		{
			return false;
		}

		host.m_Handles.m_Surface = handles.m_Surface;
		host.m_NeedsRecreate = true;
		CORE_LOG_INFO("vulkan ui: presentation surface made again");

		return true;
	}

	bool CreateOrRecreateSwapchain(editor::VulkanUIHost& host)
	{
		int pixelWidth = 0;
		int pixelHeight = 0;

		const bool isSizeRead = SDL_GetWindowSizeInPixels(host.m_Window, &pixelWidth, &pixelHeight);

		if (!isSizeRead || pixelWidth <= 0 || pixelHeight <= 0)
		{
			return false;
		}

		const VkPhysicalDevice physicalDevice = host.m_Handles.m_PhysicalDevice;
		const VkSurfaceKHR surface = host.m_Handles.m_Surface;
		VkSurfaceCapabilitiesKHR capabilities = {};

		const VkResult capabilitiesResult = vkGetPhysicalDeviceSurfaceCapabilitiesKHR(physicalDevice, surface, &capabilities);

		if (capabilitiesResult == VK_ERROR_SURFACE_LOST_KHR)
		{
			editor::ReleaseVulkanUISurface(host);

			return false;
		}

		if (capabilitiesResult != VK_SUCCESS)
		{
			return false;
		}

		const editor::PreTransformChoice preTransform = editor::ChooseVulkanPreTransform(capabilities);
		const editor::SurfaceRotation rotation = preTransform.m_Rotation;
		const SwapchainExtents extents = ResolveSwapchainExtents(capabilities, pixelWidth, pixelHeight, rotation);
		const VkExtent2D extent = extents.m_Swapchain;

		if (extent.width == 0 || extent.height == 0)
		{
			return false;
		}

		if (!WaitForHostIdleBeforeFreeing(host))
		{
			return false;
		}

		editor::DestroyVulkanPreRotation(host.m_PreRotation, host.m_Handles);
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

		const VkSurfaceTransformFlagBitsKHR transform = static_cast<VkSurfaceTransformFlagBitsKHR>(preTransform.m_Transform);
		host.m_Swapchain =
			CreateSwapchainHandle(host, capabilities, surfaceFormat, presentMode, extent, imageCount, usage, transform);

		if (host.m_Swapchain == VK_NULL_HANDLE)
		{
			return false;
		}

		host.m_SwapchainFormat = surfaceFormat.format;
		host.m_SwapchainColorSpace = surfaceFormat.colorSpace;
		host.m_PresentMode = presentMode;
		host.m_Extent = extent;
		host.m_DisplayExtent = extents.m_Display;
		host.m_SwapchainUsage = usage;
		host.m_MinImageCount = imageCount;
		host.m_NeedsRecreate = false;
		host.m_HasAcquiredImage = false;
		host.m_AcquiredImageIndex = ~0u;

		if (!CreateImageResources(host, rotation, capabilities))
		{
			DestroySwapchain(host);

			return false;
		}

		UpdateImGuiSwapchainState(host);

		return true;
	}

	// ---- Frame capture: the read-back buffer of a slot ------------------------------------------------------------------

	// Memory for a read-back buffer, best first: cached (the CPU reads it fast), then any coherent host memory. Both are
	// coherent, so the read after the fence needs no invalidate.
	constexpr VkMemoryPropertyFlags READBACK_MEMORY_PREFERRED =
		VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;

	constexpr VkMemoryPropertyFlags READBACK_MEMORY_REQUIRED =
		VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;

	// Frees the buffer and empties `readback`. The GPU must be done with the buffer (the slot's fence has signalled, or the
	// device is idle).
	void DestroyReadbackBuffer(const editor::VulkanUIHost& host, editor::VulkanFrameReadback& readback)
	{
		const VkDevice device = host.m_Handles.m_Device;
		const VkAllocationCallbacks* allocator = host.m_Handles.m_AllocationCallbacks;

		if (readback.m_Mapped != nullptr)
		{
			vkUnmapMemory(device, readback.m_Memory);
		}

		if (readback.m_Buffer != VK_NULL_HANDLE)
		{
			vkDestroyBuffer(device, readback.m_Buffer, allocator);
		}

		if (readback.m_Memory != VK_NULL_HANDLE)
		{
			vkFreeMemory(device, readback.m_Memory, allocator);
		}

		readback = editor::VulkanFrameReadback{};
	}

	// Allocates the memory of `info`, binds it to the buffer of `readback` and maps it into `mapped`; false when a step fails.
	bool AllocateMappedReadbackMemory
	(
		VkDevice device,
		const VkAllocationCallbacks* allocator,
		const VkMemoryAllocateInfo& info,
		editor::VulkanFrameReadback& readback,
		void*& mapped
	)
	{
		if (info.memoryTypeIndex == ~0u)
		{
			return false;
		}

		const VkResult allocated = vkAllocateMemory(device, &info, allocator, &readback.m_Memory);

		if (allocated != VK_SUCCESS)
		{
			return false;
		}

		const VkResult bound = vkBindBufferMemory(device, readback.m_Buffer, readback.m_Memory, 0);

		if (bound != VK_SUCCESS)
		{
			return false;
		}

		const VkResult isMapped = vkMapMemory(device, readback.m_Memory, 0, VK_WHOLE_SIZE, 0, &mapped);

		return isMapped == VK_SUCCESS;
	}

	// Makes sure `readback` holds a mapped buffer of at least `byteSize` bytes, making it again when it is smaller. The GPU
	// must be done with the old buffer (the caller has waited for the slot's fence).
	bool EnsureReadbackBuffer(const editor::VulkanUIHost& host, editor::VulkanFrameReadback& readback, VkDeviceSize byteSize)
	{
		if (readback.m_Buffer != VK_NULL_HANDLE && readback.m_Capacity >= byteSize)
		{
			return true;
		}

		DestroyReadbackBuffer(host, readback);
		const VkDevice device = host.m_Handles.m_Device;
		const VkAllocationCallbacks* allocator = host.m_Handles.m_AllocationCallbacks;

		const VkBufferCreateInfo bufferInfo =
		{
			.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
			.size = byteSize,
			.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT,
			.sharingMode = VK_SHARING_MODE_EXCLUSIVE,
		};

		if (vkCreateBuffer(device, &bufferInfo, allocator, &readback.m_Buffer) != VK_SUCCESS)
		{
			DestroyReadbackBuffer(host, readback);

			return false;
		}

		VkMemoryRequirements memReq = {};
		vkGetBufferMemoryRequirements(device, readback.m_Buffer, &memReq);
		u32 memoryType =
			editor::FindVulkanMemoryType(host.m_Handles.m_PhysicalDevice, memReq.memoryTypeBits, READBACK_MEMORY_PREFERRED);

		if (memoryType == ~0u)
		{
			memoryType =
				editor::FindVulkanMemoryType(host.m_Handles.m_PhysicalDevice, memReq.memoryTypeBits, READBACK_MEMORY_REQUIRED);
		}

		const VkMemoryAllocateInfo allocInfo =
		{
			.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
			.allocationSize = memReq.size,
			.memoryTypeIndex = memoryType,
		};

		void* mapped = nullptr;

		const bool isReady = AllocateMappedReadbackMemory(device, allocator, allocInfo, readback, mapped);

		if (!isReady)
		{
			DestroyReadbackBuffer(host, readback);

			return false;
		}

		readback.m_Mapped = static_cast<const u8*>(mapped);
		readback.m_Capacity = byteSize;

		return true;
	}

	// The byte order of a swapchain format the capture can copy (four bytes a pixel, red and blue in a fixed place).
	bool CapturedByteOrderOfFormat(VkFormat format, editor::CapturedByteOrder& order)
	{
		if (format == VK_FORMAT_B8G8R8A8_UNORM || format == VK_FORMAT_B8G8R8A8_SRGB)
		{
			order = editor::CapturedByteOrder::BGRA;

			return true;
		}

		if (format == VK_FORMAT_R8G8B8A8_UNORM || format == VK_FORMAT_R8G8B8A8_SRGB)
		{
			order = editor::CapturedByteOrder::RGBA;

			return true;
		}

		return false;
	}

	// The upright RGBA picture of a copy that is in `readback` (SDL_PIXELFORMAT_RGBA32 is R, G, B, A in memory on every
	// platform); null when the surface cannot be made.
	SDL_Surface* MakeCapturedSurface(const editor::VulkanFrameReadback& readback)
	{
		const editor::PixelSize display = editor::SwapchainSizeOfDisplay(readback.m_SwapchainSize, readback.m_Rotation);
		SDL_Surface* surface =
			SDL_CreateSurface(static_cast<int>(display.m_Width), static_cast<int>(display.m_Height), SDL_PIXELFORMAT_RGBA32);

		if (surface == nullptr)
		{
			return nullptr;
		}

		editor::ConvertCapturedPixels
		(
			readback.m_Mapped,
			readback.m_SwapchainSize,
			readback.m_ByteOrder,
			readback.m_Rotation,
			static_cast<u8*>(surface->pixels),
			static_cast<u32>(surface->pitch)
		);

		return surface;
	}

	// Takes the copy a finished slot holds (its fence has signalled) as a picture for the frame sequence.
	void ReadSlotCapture(editor::VulkanUIHost& host, editor::VulkanUIFrameSlot& slot)
	{
		editor::VulkanFrameReadback& readback = slot.m_Readback;

		if (!readback.m_IsPending)
		{
			return;
		}

		readback.m_IsPending = false;
		SDL_Surface* surface = MakeCapturedSurface(readback);

		if (surface == nullptr)
		{
			CORE_LOG_ERROR("vulkan ui: frame capture surface failed: %s", SDL_GetError());
			host.m_HasCaptureFailed = true;

			return;
		}

		host.m_CapturedPictures.push_back({ .m_Pixels = surface, .m_Request = std::move(readback.m_Request) });
	}

	// The state of a swapchain image around a copy: where it comes from and where it goes afterwards.
	struct ImageCopyState
	{
		VkImageLayout m_Layout;
		VkPipelineStageFlags2 m_Stage;
		VkAccessFlags2 m_Access;
	};

	// Records the copy of swapchain image `image` (`extent` pixels, in `before`) into `buffer` and puts the image in `after`.
	// The buffer's writes are made available to the host, which reads them once the submission's fence has signalled. Used by
	// the screenshot (device idle) and by the frame capture (in the frame's own command buffer).
	void RecordImageToBufferCopy
	(
		VkCommandBuffer commandBuffer,
		VkImage image,
		VkExtent2D extent,
		VkBuffer buffer,
		const ImageCopyState& before,
		const ImageCopyState& after
	)
	{
		editor::TransitionVulkanColorImage
		(
			commandBuffer,
			image,
			before.m_Layout,
			VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
			before.m_Stage,
			before.m_Access,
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
			.imageExtent =
			{
				.width = extent.width,
				.height = extent.height,
				.depth = 1,
			},
		};

		vkCmdCopyImageToBuffer(commandBuffer, image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, buffer, 1, &region);

		const VkBufferMemoryBarrier2 toHost =
		{
			.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2,
			.srcStageMask = VK_PIPELINE_STAGE_2_COPY_BIT,
			.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT,
			.dstStageMask = VK_PIPELINE_STAGE_2_HOST_BIT,
			.dstAccessMask = VK_ACCESS_2_HOST_READ_BIT,
			.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
			.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
			.buffer = buffer,
			.offset = 0,
			.size = VK_WHOLE_SIZE,
		};

		const VkDependencyInfo dependency =
		{
			.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
			.bufferMemoryBarrierCount = 1,
			.pBufferMemoryBarriers = &toHost,
		};

		vkCmdPipelineBarrier2(commandBuffer, &dependency);

		editor::TransitionVulkanColorImage
		(
			commandBuffer,
			image,
			VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
			after.m_Layout,
			VK_PIPELINE_STAGE_2_COPY_BIT,
			VK_ACCESS_2_TRANSFER_READ_BIT,
			after.m_Stage,
			after.m_Access
		);
	}

	// The swapchain image as the frame's last pass leaves it, and as the present wants it.
	constexpr ImageCopyState AFTER_DRAWING =
	{
		.m_Layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
		.m_Stage = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
		.m_Access = VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
	};

	constexpr ImageCopyState READY_TO_PRESENT =
	{
		.m_Layout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
		.m_Stage = VK_PIPELINE_STAGE_2_NONE,
		.m_Access = 0,
	};

	// A presented image at rest (a screenshot's copy runs after everything the image went through).
	constexpr ImageCopyState AT_REST_PRESENTED =
	{
		.m_Layout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
		.m_Stage = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
		.m_Access = VK_ACCESS_2_MEMORY_WRITE_BIT,
	};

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

			const VkResult bufferResult = vkAllocateCommandBuffers(device, &allocInfo, &slot.m_CommandBuffer);

			if (bufferResult != VK_SUCCESS)
			{
				return false;
			}

			const VkResult semaphoreResult = vkCreateSemaphore(device, &semInfo, allocator, &slot.m_ImageAcquired);

			if (semaphoreResult != VK_SUCCESS)
			{
				return false;
			}

			const VkResult fenceResult = vkCreateFence(device, &fenceInfo, allocator, &slot.m_InFlight);

			if (fenceResult != VK_SUCCESS)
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
			DestroyReadbackBuffer(host, slot.m_Readback);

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

	// Gets `slot`'s read-back buffer ready for the frame about to be recorded and notes what the copy will be. The slot's
	// fence has signalled and its last copy is read, so the buffer is free (and is made again when the swapchain grew). False,
	// logged, when the buffer cannot be had: the request is dropped.
	bool PrepareCapture(editor::VulkanUIHost& host, editor::VulkanUIFrameSlot& slot)
	{
		editor::VulkanFrameReadback& readback = slot.m_Readback;
		const VkExtent2D extent = host.m_Extent;
		const VkDeviceSize byteSize =
			static_cast<VkDeviceSize>(extent.width) * extent.height * editor::CAPTURED_BYTES_PER_PIXEL;

		editor::CapturedByteOrder order = editor::CapturedByteOrder::BGRA;

		const bool isFormatKnown = CapturedByteOrderOfFormat(host.m_SwapchainFormat, order);
		bool isBufferReady = false;

		if (isFormatKnown)
		{
			isBufferReady = EnsureReadbackBuffer(host, readback, byteSize);
		}

		if (!isBufferReady)
		{
			const unsigned long long byteCount = byteSize;
			CORE_LOG_ERROR("vulkan ui: the frame capture buffer of %llu bytes cannot be made", byteCount);
			host.m_HasCaptureFailed = true;
			host.m_HasCaptureRequest = false;

			return false;
		}

		readback.m_SwapchainSize = { .m_Width = extent.width, .m_Height = extent.height };
		readback.m_ByteOrder = order;
		readback.m_Rotation = host.m_PreRotation.m_Rotation;

		return true;
	}

	// The end of the frame's command buffer: the image goes to the present transition, copied into `captureBuffer` first when
	// there is one (after the draw, before the transition).
	void RecordFrameEnd
	(
		const editor::VulkanUIHost& host,
		const editor::VulkanUIFrameSlot& slot,
		u32 imageIndex,
		VkBuffer captureBuffer
	)
	{
		if (captureBuffer != VK_NULL_HANDLE)
		{
			// the frame is copied after it is drawn and before it goes to the present transition
			RecordImageToBufferCopy
			(
				slot.m_CommandBuffer,
				host.m_Images[imageIndex],
				host.m_Extent,
				captureBuffer,
				AFTER_DRAWING,
				READY_TO_PRESENT
			);
		}
		else
		{
			editor::TransitionVulkanColorImage
			(
				slot.m_CommandBuffer,
				host.m_Images[imageIndex],
				AFTER_DRAWING.m_Layout,
				READY_TO_PRESENT.m_Layout,
				AFTER_DRAWING.m_Stage,
				AFTER_DRAWING.m_Access,
				READY_TO_PRESENT.m_Stage,
				READY_TO_PRESENT.m_Access
			);
		}
	}

	// After a frame failed between the acquire and a finished submit: nothing of the slot is on the GPU, but its fence may
	// have been reset (it would never signal) and its semaphore may be signalled (acquiring with it again is invalid). Both
	// are made again, the fence signalled, so the next frame neither hangs on the fence nor reuses the semaphore.
	void RenewSlotSynchronization(const editor::VulkanUIHost& host, editor::VulkanUIFrameSlot& slot)
	{
		const VkDevice device = host.m_Handles.m_Device;
		const VkAllocationCallbacks* allocator = host.m_Handles.m_AllocationCallbacks;
		const VkSemaphoreCreateInfo semaphoreInfo = { .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };
		const VkFenceCreateInfo fenceInfo =
		{
			.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO,
			.flags = VK_FENCE_CREATE_SIGNALED_BIT,
		};

		vkDestroySemaphore(device, slot.m_ImageAcquired, allocator);
		vkDestroyFence(device, slot.m_InFlight, allocator);
		slot.m_ImageAcquired = VK_NULL_HANDLE;
		slot.m_InFlight = VK_NULL_HANDLE;
		const VkResult semaphoreResult = vkCreateSemaphore(device, &semaphoreInfo, allocator, &slot.m_ImageAcquired);
		const VkResult fenceResult = vkCreateFence(device, &fenceInfo, allocator, &slot.m_InFlight);

		if (semaphoreResult != VK_SUCCESS || fenceResult != VK_SUCCESS)
		{
			CORE_LOG_ERROR("vulkan ui: the frame slot's synchronization objects cannot be made again");
		}
	}

	// Acquires the next swapchain image for `slot` (signalling its semaphore). False when there is none to draw into: the
	// swapchain is out of date, the surface or the device is lost, or the call failed.
	bool AcquireSwapchainImage(editor::VulkanUIHost& host, const editor::VulkanUIFrameSlot& slot, u32& imageIndex)
	{
		const VkResult acquireResult = vkAcquireNextImageKHR
		(
			host.m_Handles.m_Device,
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

		if (acquireResult == VK_ERROR_DEVICE_LOST)
		{
			// One error, then the editor host sees m_IsDeviceLost and recreates the device; no log line per frame.
			CORE_LOG_ERROR("vulkan ui: the device was lost (VK_ERROR_DEVICE_LOST)");
			host.m_IsDeviceLost = true;

			return false;
		}

		if (acquireResult == VK_ERROR_SURFACE_LOST_KHR)
		{
			editor::ReleaseVulkanUISurface(host);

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

		return true;
	}

	// The slot's copy was submitted with the frame: it is read when the slot's fence is next waited.
	void NoteCaptureSubmitted(editor::VulkanUIHost& host, editor::VulkanUIFrameSlot& slot)
	{
		editor::VulkanFrameReadback& readback = slot.m_Readback;
		readback.m_IsPending = true;
		readback.m_Request = std::move(host.m_CaptureRequest);
		host.m_CaptureRequest = editor::VulkanFrameCaptureRequest{};
		host.m_HasCaptureRequest = false;
		host.m_WasCaptureRecorded = true;
	}

	bool RecordImGuiPass
	(
		editor::VulkanUIHost& host,
		const editor::VulkanUIFrameSlot& slot,
		u32 imageIndex,
		const float clearColor[4],
		VkBuffer captureBuffer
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

		editor::TransitionVulkanColorImage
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

		f32* const clearComponents = colorAttachment.clearValue.color.float32;
		clearComponents[0] = clearColor[0];
		clearComponents[1] = clearColor[1];
		clearComponents[2] = clearColor[2];
		clearComponents[3] = clearColor[3];

		const VkRenderingInfo renderingInfo =
		{
			.sType = VK_STRUCTURE_TYPE_RENDERING_INFO,
			.renderArea =
			{
				.offset = { .x = 0, .y = 0 },
				.extent = host.m_Extent,
			},
			.layerCount = 1,
			.colorAttachmentCount = 1,
			.pColorAttachments = &colorAttachment,
		};

		// On a turned display the UI keeps its upright layout: its scissors are turned here and its vertex shaders turn the
		// positions (VulkanPreRotation.h), so it draws straight into the swapchain image.
		editor::VulkanPreRotation& preRotation = host.m_PreRotation;
		const bool isTurned = editor::NeedsPreRotation(preRotation.m_Rotation);
		ImDrawData& drawData = *ImGui::GetDrawData();

		if (isTurned)
		{
			editor::TurnImGuiDrawDataForSwapchain(drawData, preRotation);
		}

		vkCmdBeginRendering(slot.m_CommandBuffer, &renderingInfo);
		editor::BeginVulkanCanvasFrame(host.m_Canvas, host.m_FrameSlot, host.m_SwapchainFormat, preRotation.m_Rotation);
		ImGui_ImplVulkan_RenderDrawData(&drawData, slot.m_CommandBuffer, preRotation.m_ImGuiPipeline);
		editor::EndVulkanCanvasFrame(host.m_Canvas);
		vkCmdEndRendering(slot.m_CommandBuffer);

		if (isTurned)
		{
			editor::RestoreImGuiDrawData(drawData, preRotation);
		}

		RecordFrameEnd(host, slot, imageIndex, captureBuffer);

		return vkEndCommandBuffer(slot.m_CommandBuffer) == VK_SUCCESS;
	}

	bool SubmitImGuiPass(editor::VulkanUIHost& host, const editor::VulkanUIFrameSlot& slot, u32 imageIndex)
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
			// the present transition is the last write of the image and runs after the colour output stage: the signal
			// must cover it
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
			host.m_IsDeviceLost = host.m_IsDeviceLost || result == VK_ERROR_DEVICE_LOST;

			return false;
		}

		return true;
	}

	// Copies swapchain image `sourceImage` (`extent` pixels, resting in PRESENT_SRC) into `stagingBuffer` and puts it back,
	// with the device idle afterwards (a screenshot is one picture, not a stream).
	bool CopyColorImageToBuffer
	(
		editor::VulkanUIHost& host,
		VkImage sourceImage,
		VkExtent2D extent,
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

		const VkResult allocateResult = vkAllocateCommandBuffers(device, &cmdAlloc, &copyCmd);

		if (allocateResult != VK_SUCCESS)
		{
			return false;
		}

		const VkResult beginResult = vkBeginCommandBuffer(copyCmd, &cmdBegin);

		if (beginResult != VK_SUCCESS)
		{
			return false;
		}

		RecordImageToBufferCopy(copyCmd, sourceImage, extent, stagingBuffer, AT_REST_PRESENTED, READY_TO_PRESENT);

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

		// A failed wait (a lost device) leaves the buffer unwritten: the caller must not save it as a picture.
		return editor::WaitForDeviceIdleNotingLoss(REAL_WAIT_CALLS, host.m_Handles.m_Device, host.m_IsDeviceLost);
	}

	// Waits for the fence of a frame slot. False when the wait failed; a lost device is recorded on the host, so the editor
	// host recreates it and does not skip every frame from here on.
	bool WaitForFrameSlot(editor::VulkanUIHost& host, const editor::VulkanUIFrameSlot& slot)
	{
		return editor::WaitForFenceNotingLoss(REAL_WAIT_CALLS, host.m_Handles.m_Device, &slot.m_InFlight, host.m_IsDeviceLost);
	}

	f32 MillisecondsSince(u64 startNanoseconds)
	{
		return static_cast<f32>(SDL_GetTicksNS() - startNanoseconds) / static_cast<f32>(SDL_NS_PER_MS);
	}

	// The copy in `readback` as an upright RGB PNG, through the same conversion as the frame sequence's pictures.
	bool SaveCapturedPNG(const editor::VulkanFrameReadback& readback, const char* path)
	{
		SDL_Surface* rgba = MakeCapturedSurface(readback);

		if (rgba == nullptr)
		{
			return false;
		}

		SDL_Surface* rgb = SDL_ConvertSurface(rgba, SDL_PIXELFORMAT_RGB24);
		SDL_DestroySurface(rgba);

		if (rgb == nullptr)
		{
			return false;
		}

		const bool saved = editor::SavePNGFile(rgb, path);
		SDL_DestroySurface(rgb);

		return saved;
	}

	// The settings Dear ImGui's Vulkan backend starts with; the format pointer names the host's swapchain format.
	ImGui_ImplVulkan_InitInfo MakeImGuiVulkanInitInfo(editor::VulkanUIHost& host)
	{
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

		return initInfo;
	}

	// Makes the surface again after a loss and the swapchain again when it is stale or the window changed size.
	bool EnsureSwapchainForFrame(editor::VulkanUIHost& host, bool isResized)
	{
		if (host.m_Handles.m_Surface == VK_NULL_HANDLE)
		{
			// released when the app went to the background, or lost: made again once the platform has a window
			const bool hasSurface = RecreateSurface(host);

			if (!hasSurface)
			{
				return false;
			}
		}

		if (host.m_NeedsRecreate || host.m_Swapchain == VK_NULL_HANDLE || isResized)
		{
			if (!CreateOrRecreateSwapchain(host))
			{
				return false;
			}
		}

		return true;
	}

	// Takes in what the slot's earlier frame left once its fence has signalled.
	void FinishSlotEarlierFrame(editor::VulkanUIHost& host, editor::VulkanUIFrameSlot& slot)
	{
		// the fence has signalled: the copy this slot made two frames ago is in its buffer
		ReadSlotCapture(host, slot);

		// and so has the pass: the textures it sampled may be destroyed now (a panel picture that was resized meanwhile)
		if (slot.m_ExternalFrame != 0 && host.m_RenderDevice != nullptr)
		{
			render::FinishVulkanExternalFrame(*host.m_RenderDevice, slot.m_ExternalFrame);
		}

		slot.m_ExternalFrame = 0;
	}
} // namespace

namespace editor
{
	bool InitializeVulkanUIHost(editor::VulkanUIHost& host, SDL_Window* window, render::Device& device, bool disableVSync)
	{
		host = editor::VulkanUIHost{};
		host.m_Window = window;
		host.m_RenderDevice = &device;
		host.m_DisableVSync = disableVSync;

		bool hasPresentationHandles = false;

		if (window != nullptr)
		{
			hasPresentationHandles = render::FindVulkanPresentationHandles(device, host.m_Handles);
		}

		if (!hasPresentationHandles)
		{
			CORE_LOG_ERROR("vulkan ui: render device has no native Vulkan presentation surface");

			return false;
		}

		bool isStarted = CreateOrRecreateSwapchain(host);

		if (isStarted)
		{
			isStarted = CreateFrameSlots(host);
		}

		if (isStarted)
		{
			isStarted = ImGui_ImplVulkan_LoadFunctions(VK_API_VERSION_1_3, LoadVulkanFunction, host.m_Handles.m_Instance);
		}

		if (!isStarted)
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

		ImGui_ImplVulkan_InitInfo initInfo = MakeImGuiVulkanInitInfo(host);

		if (!ImGui_ImplVulkan_Init(&initInfo))
		{
			CORE_LOG_ERROR("vulkan ui: ImGui_ImplVulkan_Init failed");
			ShutdownVulkanUIHost(host);

			return false;
		}

		host.m_IsImGuiVulkanInitialized = true;
		host.m_IsReady = true;
		// Logs its own warning on failure; when m_Canvas is not ready, the canvas falls back to CPU tessellation.
		MARK_UNUSED(editor::InitializeVulkanCanvas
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

		FlushRetiredDescriptors(host, true);
		FinishAllExternalFrames(host);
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

		// pictures nobody took
		for (const editor::VulkanCapturedPicture& picture : host.m_CapturedPictures)
		{
			SDL_DestroySurface(picture.m_Pixels);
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

		FlushRetiredDescriptors(host, false);
		ImGui_ImplVulkan_NewFrame();
	}

	bool RenderVulkanUIFrame(editor::VulkanUIHost& host, const float clearColor[4])
	{
		host.m_HasAcquiredImage = false;
		host.m_WasCaptureRecorded = false;
		host.m_WaitMilliseconds = 0.0f;

		if (!host.m_IsReady || host.m_IsDeviceLost)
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

		// the window size is compared with the size the UI draws at: on a turned display the swapchain image has it
		// sideways
		const bool isResized = static_cast<u32>(pixelWidth) != host.m_DisplayExtent.width ||
			static_cast<u32>(pixelHeight) != host.m_DisplayExtent.height;

		if (!EnsureSwapchainForFrame(host, isResized))
		{
			return false;
		}

		editor::VulkanUIFrameSlot& slot = host.m_Frames[host.m_FrameSlot];
		const u64 slotWaitStart = SDL_GetTicksNS();
		const bool isSlotFree = WaitForFrameSlot(host, slot);
		host.m_WaitMilliseconds += MillisecondsSince(slotWaitStart);

		if (!isSlotFree)
		{
			return false;
		}

		FinishSlotEarlierFrame(host, slot);

		u32 imageIndex = 0;
		const u64 imageWaitStart = SDL_GetTicksNS();
		const bool hasImage = AcquireSwapchainImage(host, slot, imageIndex);
		host.m_WaitMilliseconds += MillisecondsSince(imageWaitStart);

		if (!hasImage)
		{
			return false;
		}

		bool isCapturing = false;

		if (host.m_HasCaptureRequest)
		{
			isCapturing = PrepareCapture(host, slot);
		}

		// This pass samples the panel pictures. The number is taken here, in submission order: what is destroyed from now on
		// waits for the next pass to be taken and finished (its draw data may name it), and for the ones in flight before it.
		// Finishing a number finishes every earlier one, which holds because the passes complete in the order they were submitted.
		const u64 externalFrame = host.m_RenderDevice != nullptr ? render::BeginVulkanExternalFrame(*host.m_RenderDevice) : 0;

		const VkBuffer captureBuffer = isCapturing ? slot.m_Readback.m_Buffer : VK_NULL_HANDLE;
		const bool isRecorded = RecordImGuiPass(host, slot, imageIndex, clearColor, captureBuffer);
		bool isSubmitted = false;

		if (isRecorded)
		{
			isSubmitted = SubmitImGuiPass(host, slot, imageIndex);
		}

		if (!isRecorded || !isSubmitted)
		{
			RenewSlotSynchronization(host, slot);
			host.m_NeedsRecreate = true;

			return false;
		}

		// counted only after the queue took the submit: FlushRetiredDescriptors relies on it
		++host.m_SubmitCount;

		if (isCapturing)
		{
			NoteCaptureSubmitted(host, slot);
		}

		host.m_AcquiredImageIndex = imageIndex;
		host.m_HasAcquiredImage = true;
		// submitted: the pass is in flight until this slot's fence has signalled
		slot.m_ExternalFrame = externalFrame;

		return true;
	}

	void PresentVulkanUIFrame(editor::VulkanUIHost& host)
	{
		const bool canPresent = editor::CanPresentUIFrame(host.m_IsReady, host.m_HasAcquiredImage, host.m_IsDeviceLost);

		if (!canPresent)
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

		host.m_HasAcquiredImage = false;
		host.m_FrameSlot = (host.m_FrameSlot + 1) % editor::VULKAN_UI_FRAMES_IN_FLIGHT;

		if (presentResult == VK_ERROR_OUT_OF_DATE_KHR || presentResult == VK_SUBOPTIMAL_KHR)
		{
			host.m_NeedsRecreate = true;
		}
		else if (presentResult == VK_ERROR_SURFACE_LOST_KHR)
		{
			editor::ReleaseVulkanUISurface(host);
		}
		else if (presentResult != VK_SUCCESS)
		{
			CORE_LOG_ERROR("vulkan ui: vkQueuePresentKHR failed (%d)", static_cast<int>(presentResult));
			host.m_IsDeviceLost = host.m_IsDeviceLost || presentResult == VK_ERROR_DEVICE_LOST;
		}
	}

	bool CanCaptureVulkanUIFrames(const editor::VulkanUIHost& host)
	{
		editor::CapturedByteOrder order = editor::CapturedByteOrder::BGRA;

		const bool hasTransferSource = (host.m_SwapchainUsage & VK_IMAGE_USAGE_TRANSFER_SRC_BIT) != 0;

		if (!hasTransferSource)
		{
			return false;
		}

		return CapturedByteOrderOfFormat(host.m_SwapchainFormat, order);
	}

	bool RequestVulkanUIFrameCapture(editor::VulkanUIHost& host, const editor::VulkanFrameCaptureRequest& request)
	{
		const bool isCapturable = editor::CanCaptureVulkanUIFrames(host);

		if (!host.m_IsReady || !isCapturable)
		{
			const u32 usage = static_cast<u32>(host.m_SwapchainUsage);
			const int format = static_cast<int>(host.m_SwapchainFormat);
			CORE_LOG_ERROR("vulkan ui: frames cannot be captured (usage 0x%x lacks TRANSFER_SRC, or format %d)", usage, format);

			return false;
		}

		if (host.m_HasCaptureRequest || request.m_CopyCount == 0)
		{
			return false;
		}

		host.m_CaptureRequest = request;
		host.m_HasCaptureRequest = true;

		return true;
	}

	bool EndVulkanUIFrameCapture(editor::VulkanUIHost& host)
	{
		// a request the frame did not take (the frame was skipped) is dropped
		host.m_HasCaptureRequest = false;
		host.m_CaptureRequest = editor::VulkanFrameCaptureRequest{};

		return host.m_WasCaptureRecorded;
	}

	void TakeVulkanUICapturedPictures(editor::VulkanUIHost& host, std::vector<editor::VulkanCapturedPicture>& pictures)
	{
		pictures.insert(pictures.end(), host.m_CapturedPictures.begin(), host.m_CapturedPictures.end());
		host.m_CapturedPictures.clear();
	}

	bool HasVulkanUICaptureFailed(const editor::VulkanUIHost& host)
	{
		return host.m_HasCaptureFailed;
	}

	void FlushVulkanUICaptures(editor::VulkanUIHost& host)
	{
		if (host.m_Handles.m_Device == VK_NULL_HANDLE)
		{
			return;
		}

		// oldest first: the slot to be used next was submitted longest ago
		for (u32 offset = 0; offset < editor::VULKAN_UI_FRAMES_IN_FLIGHT; ++offset)
		{
			editor::VulkanUIFrameSlot& slot = host.m_Frames[(host.m_FrameSlot + offset) % editor::VULKAN_UI_FRAMES_IN_FLIGHT];

			if (!slot.m_Readback.m_IsPending)
			{
				continue;
			}

			if (!WaitForFrameSlot(host, slot))
			{
				CORE_LOG_ERROR("vulkan ui: waiting for the last captured frame failed");
				host.m_HasCaptureFailed = true;
				slot.m_Readback.m_IsPending = false;

				continue;
			}

			ReadSlotCapture(host, slot);
		}
	}

	bool SaveVulkanUIScreenshot(editor::VulkanUIHost& host, const char* path)
	{
		const bool isCapturable = editor::CanCaptureVulkanUIFrames(host);

		if (!host.m_IsReady || !host.m_HasAcquiredImage || path == nullptr || !isCapturable)
		{
			return false;
		}

		const VkDevice device = host.m_Handles.m_Device;
		const VkAllocationCallbacks* allocator = host.m_Handles.m_AllocationCallbacks;
		const VkExtent2D extent = host.m_Extent;
		const VkDeviceSize byteSize =
			static_cast<VkDeviceSize>(extent.width) * extent.height * editor::CAPTURED_BYTES_PER_PIXEL;

		if (!WaitForHostIdleBeforeFreeing(host))
		{
			CORE_LOG_ERROR("vulkan ui: the device did not go idle, no screenshot is taken");

			return false;
		}

		editor::VulkanFrameReadback readback;
		VkCommandPool copyPool = VK_NULL_HANDLE;
		bool saved = false;

		const VkCommandPoolCreateInfo poolInfo =
		{
			.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
			.flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT,
			.queueFamilyIndex = host.m_Handles.m_GraphicsQueueFamily,
		};

		editor::CapturedByteOrder order = editor::CapturedByteOrder::BGRA;

		const bool isFormatKnown = CapturedByteOrderOfFormat(host.m_SwapchainFormat, order);
		bool isBufferReady = false;

		if (isFormatKnown)
		{
			isBufferReady = EnsureReadbackBuffer(host, readback, byteSize);
		}

		bool isPoolReady = false;

		if (isBufferReady)
		{
			isPoolReady = vkCreateCommandPool(device, &poolInfo, allocator, &copyPool) == VK_SUCCESS;
		}

		const VkImage image = host.m_Images[host.m_AcquiredImageIndex];
		bool isCopied = false;

		if (isPoolReady)
		{
			isCopied = CopyColorImageToBuffer(host, image, extent, readback.m_Buffer, copyPool);
		}

		if (isCopied)
		{
			readback.m_SwapchainSize = { .m_Width = extent.width, .m_Height = extent.height };
			readback.m_ByteOrder = order;
			readback.m_Rotation = host.m_PreRotation.m_Rotation;
			saved = SaveCapturedPNG(readback, path);
		}

		// After a wait that failed the copy may still run: then its commands and its buffer stay until the device goes.
		const bool isSafeToFree = isCopied || !isPoolReady || WaitForHostIdleBeforeFreeing(host);

		if (!isSafeToFree)
		{
			CORE_LOG_ERROR("vulkan ui: the device did not go idle after the copy, its buffer is kept");

			return false;
		}

		if (copyPool != VK_NULL_HANDLE)
		{
			vkDestroyCommandPool(device, copyPool, allocator);
		}

		DestroyReadbackBuffer(host, readback);

		return saved;
	}

	void MarkVulkanSwapchainDirty(editor::VulkanUIHost& host)
	{
		host.m_NeedsRecreate = true;
	}

	void ReleaseVulkanUISurface(editor::VulkanUIHost& host)
	{
		if (!host.m_IsReady || host.m_RenderDevice == nullptr)
		{
			return;
		}

		if (host.m_Swapchain == VK_NULL_HANDLE && host.m_Handles.m_Surface == VK_NULL_HANDLE)
		{
			return;
		}

		if (!WaitForHostIdleBeforeFreeing(host))
		{
			CORE_LOG_ERROR("vulkan ui: the device did not go idle, the swapchain and the surface stay");

			return;
		}

		FinishAllExternalFrames(host);
		DestroySwapchain(host);
		render::ReleaseVulkanPresentationSurface(*host.m_RenderDevice);
		host.m_Handles.m_Surface = VK_NULL_HANDLE;
		CORE_LOG_INFO("vulkan ui: swapchain and presentation surface released");
	}

	u64 SyncVulkanPanelTexture
	(
		editor::VulkanUIHost& host,
		editor::VulkanPanelTexture& slot,
		render::Device& device,
		render::TextureHandle handle
	)
	{
		if (!host.m_IsReady)
		{
			return 0;
		}

		VkImageView view = VK_NULL_HANDLE;
		const bool isSampleable = render::PrepareVulkanTextureForSampling(device, handle, view);

		if (!isSampleable)
		{
			if (slot.m_DescriptorSet != VK_NULL_HANDLE)
			{
				host.m_RetiredDescriptors.push_back
				(
					{
						.m_Set = slot.m_DescriptorSet,
						.m_SubmitCountWhenRetired = host.m_SubmitCount,
					}
				);
			}

			slot = editor::VulkanPanelTexture{};

			return 0;
		}

		if (slot.m_Handle.m_Index == handle.m_Index &&
			slot.m_Handle.m_Generation == handle.m_Generation &&
			slot.m_View == view &&
			slot.m_DescriptorSet != VK_NULL_HANDLE)
		{
			return DescriptorHandleToTextureID(slot.m_DescriptorSet);
		}

		if (slot.m_DescriptorSet != VK_NULL_HANDLE)
		{
			// Removal waits until the frames that can still read the set have finished (FlushRetiredDescriptors).
			host.m_RetiredDescriptors.push_back
			(
				{
					.m_Set = slot.m_DescriptorSet,
					.m_SubmitCountWhenRetired = host.m_SubmitCount,
				}
			);
		}

		slot.m_DescriptorSet = ImGui_ImplVulkan_AddTexture(view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
		slot.m_Handle = handle;
		slot.m_View = view;

		return DescriptorHandleToTextureID(slot.m_DescriptorSet);
	}

	void ReleaseVulkanPanelTexture(editor::VulkanUIHost& host, editor::VulkanPanelTexture& slot)
	{
		if (slot.m_DescriptorSet != VK_NULL_HANDLE && host.m_IsImGuiVulkanInitialized)
		{
			// A failed idle wait leaves the set alive (a leaked set) instead of freeing one the GPU may still read.
			bool isSafeToFree = host.m_Handles.m_Device == VK_NULL_HANDLE;

			if (!isSafeToFree)
			{
				isSafeToFree = WaitForHostIdleBeforeFreeing(host);
			}

			if (isSafeToFree)
			{
				ImGui_ImplVulkan_RemoveTexture(slot.m_DescriptorSet);
			}
		}

		slot = editor::VulkanPanelTexture{};
	}
} // namespace editor
