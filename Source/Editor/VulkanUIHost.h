// Source/Editor/VulkanUIHost.h
// Unified native Vulkan 1.3 swapchain + ImGui_ImplVulkan host for the editor.
// Shares the same VkInstance, VkPhysicalDevice, VkDevice, VkSurfaceKHR, graphics queue and VkPipelineCache as
// EditorGPU's native Vulkan render::Device, eliminating SDL_Renderer and GPU->CPU readback for 3D panel targets.

#pragma once

#include <vector>

#include "Core/BasicTypes.h"
#include "Editor/VulkanCanvas.h"
#include "Editor/VulkanPreRotation.h"
#include "Render/Device.h"
#include "Render/Vulkan/VulkanPresentation.h"

struct SDL_Window;

namespace editor
{
	inline constexpr u32 VULKAN_UI_FRAMES_IN_FLIGHT = 2;
	static_assert(
		VULKAN_UI_FRAMES_IN_FLIGHT == ui::CANVAS_GPU_FRAME_SLOTS,
		"the canvas tables keep one pending list per frame slot"
	);

	struct VulkanUIFrameSlot
	{
		VkCommandPool m_CommandPool = VK_NULL_HANDLE;
		VkCommandBuffer m_CommandBuffer = VK_NULL_HANDLE;
		VkSemaphore m_ImageAcquired = VK_NULL_HANDLE;
		VkFence m_InFlight = VK_NULL_HANDLE;
	};

	// Cached ImGui descriptor set for one 3D panel's render::TextureHandle (re-registered only on handle/view change).
	struct VulkanPanelTexture
	{
		render::TextureHandle m_Handle;
		VkImageView m_View = VK_NULL_HANDLE;
		VkDescriptorSet m_DescriptorSet = VK_NULL_HANDLE;
	};

	// Called when the swapchain's colour format or turn changed, before the next UI frame is recorded: whoever owns a
	// pipeline that draws inside the ImGui pass (the MSDF text) rebuilds it for `format` and `rotation`.
	using VulkanSwapchainChangedFunction = void (*)(void* context, VkFormat format, SurfaceRotation rotation);

	struct VulkanUIHost
	{
		SDL_Window* m_Window = nullptr;
		render::Device* m_RenderDevice = nullptr;
		render::VulkanPresentationHandles m_Handles;
		VkSwapchainKHR m_Swapchain = VK_NULL_HANDLE;
		VkFormat m_SwapchainFormat = VK_FORMAT_UNDEFINED;
		VkColorSpaceKHR m_SwapchainColorSpace = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
		VkPresentModeKHR m_PresentMode = VK_PRESENT_MODE_FIFO_KHR;
		// The swapchain image size, in the display's native orientation (portrait on a phone).
		VkExtent2D m_Extent = {};
		// The size the UI is laid out at: the window's pixels (landscape on a phone in landscape). Equal to m_Extent when unturned.
		VkExtent2D m_DisplayExtent = {};
		// The turn and the turned ImGui pipeline; the pipeline exists only when the surface reports a quarter turn
		// (VulkanPreRotation.h).
		VulkanPreRotation m_PreRotation;
		VkImageUsageFlags m_SwapchainUsage = 0;
		u32 m_MinImageCount = 2;
		std::vector<VkImage> m_Images;
		std::vector<VkImageView> m_ImageViews;
		// Per-swapchain-image render-finished semaphores (Khronos swapchain_semaphore_reuse guidance).
		std::vector<VkSemaphore> m_RenderFinishedSemaphores;
		// Descriptors retired during panel resize/recreate; freed after the current UI submission completes.
		std::vector<VkDescriptorSet> m_RetiredDescriptors;
		// The GPU-driven canvas pass that runs inside the ImGui pass (VulkanCanvas.h)
		VulkanCanvasRenderer m_Canvas;
		VulkanUIFrameSlot m_Frames[VULKAN_UI_FRAMES_IN_FLIGHT];
		u32 m_FrameSlot = 0;
		u32 m_AcquiredImageIndex = ~0u;
		bool m_HasAcquiredImage = false;
		bool m_NeedsRecreate = false;
		bool m_DisableVSync = false;
		bool m_IsImGuiVulkanInitialized = false;
		bool m_IsImGuiSDLInitialized = false;
		bool m_IsReady = false;
		VulkanSwapchainChangedFunction m_SwapchainChanged = nullptr;
		void* m_SwapchainChangedContext = nullptr;
	};

	// Initializes the swapchain, frame synchronization objects, ImGui_ImplSDL3 (Vulkan) and ImGui_ImplVulkan.
	// Expects an active ImGui context and a native Vulkan `device` created with `m_PresentationWindow == window`.
	bool InitVulkanUIHost(VulkanUIHost& host, SDL_Window* window, render::Device& device, bool disableVSync);

	// Waits for device idle, shuts down ImGui_ImplVulkan / ImGui_ImplSDL3 and destroys swapchain/sync objects.
	// Call ReleaseVulkanPanelTexture on every panel texture BEFORE this, and DestroyEditorGPU AFTER this.
	void ShutdownVulkanUIHost(VulkanUIHost& host);

	// Starts the Vulkan backend frame and releases retired descriptors; does nothing until the host is ready.
	void NewVulkanUIFrame(VulkanUIHost& host);

	// How a canvas draws through the GPU-driven pass; an empty set of options (callback null) when the pass could not be created.
	ui::CanvasGPUHost GetVulkanCanvasOptions(VulkanUIHost& host);

	// Acquires a swapchain image, records dynamic rendering + ImGui_ImplVulkan_RenderDrawData and submits.
	// Returns false when the frame was skipped (minimized window or OUT_OF_DATE); PresentVulkanUIFrame is then a no-op.
	bool RenderVulkanUIFrame(VulkanUIHost& host, const float clearColor[4]);

	// Presents the swapchain image rendered by the last RenderVulkanUIFrame.
	void PresentVulkanUIFrame(VulkanUIHost& host);

	// Saves the last rendered UI to `path` as an RGB PNG, upright as the user sees it: the swapchain image (requires TRANSFER_SRC
	// swapchain usage), turned back on the CPU on a turned display.
	bool SaveVulkanUIScreenshot(VulkanUIHost& host, const char* path);

	// Requests swapchain recreation on a subsequent render.
	void MarkVulkanSwapchainDirty(VulkanUIHost& host);

	// Android destroys the window's native surface when the app goes to the background (app switch, screen lock). Destroys
	// the swapchain and the presentation surface; the next RenderVulkanUIFrame makes both again once the platform has a
	// native window. Safe to call when they are already gone.
	void ReleaseVulkanUISurface(VulkanUIHost& host);

	// Returns an ImTextureID (VkDescriptorSet cast to u64) for `handle`, caching until handle/view changes.
	u64 SyncVulkanPanelTexture
	(
		VulkanUIHost& host,
		VulkanPanelTexture& slot,
		const render::Device& device,
		render::TextureHandle handle
	);

	// Waits for GPU idle and removes `slot`'s cached ImGui descriptor set.
	void ReleaseVulkanPanelTexture(VulkanUIHost& host, VulkanPanelTexture& slot);
} // namespace editor
