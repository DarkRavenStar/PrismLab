// Source/Editor/VulkanUIHost.h
// The editor's native Vulkan 1.3 swapchain and ImGui_ImplVulkan host. It uses the VkInstance, VkPhysicalDevice, VkDevice,
// VkSurfaceKHR, graphics queue and VkPipelineCache of EditorGPU's native Vulkan render::Device, so 3D panel targets are drawn
// without SDL_Renderer and without a GPU->CPU readback.

#pragma once

#include <string>
#include <vector>

#include "Core/BasicTypes.h"
#include "Editor/FrameCapturePixels.h"
#include "Editor/VulkanCanvas.h"
#include "Editor/VulkanPreRotation.h"
#include "Render/Device.h"
#include "Render/Vulkan/VulkanPresentation.h"

struct SDL_Surface;
struct SDL_Window;

namespace editor
{
	inline constexpr u32 VULKAN_UI_FRAMES_IN_FLIGHT = 2;
	static_assert
	(
		VULKAN_UI_FRAMES_IN_FLIGHT == ui::CANVAS_GPU_FRAME_SLOTS,
		"the canvas tables keep one pending list per frame slot"
	);

	// One frame the frame sequence is to hold: the files <prefix>NNNNNN.png for NNNNNN = first number .. first number + copy
	// count - 1 (the numbers are the SDL path's, FrameSequence.h).
	struct VulkanFrameCaptureRequest
	{
		std::string m_Prefix;
		u32 m_FirstNumber = 0;
		u32 m_CopyCount = 0;
	};

	// The read-back buffer of one frame slot: host-visible, mapped for as long as it exists. The copy command sits in the
	// slot's own command buffer, so the slot's fence says when the pixels are in it; nothing waits for the device.
	struct VulkanFrameReadback
	{
		VkBuffer m_Buffer = VK_NULL_HANDLE;
		VkDeviceMemory m_Memory = VK_NULL_HANDLE;
		const u8* m_Mapped = nullptr;
		VkDeviceSize m_Capacity = 0;
		// A copy was submitted with the slot's fence and has not been read yet.
		bool m_IsPending = false;
		VulkanFrameCaptureRequest m_Request;
		// What the copy is, kept from the frame it was recorded in (the swapchain can change before it is read).
		PixelSize m_SwapchainSize;
		CapturedByteOrder m_ByteOrder = CapturedByteOrder::BGRA;
		SurfaceRotation m_Rotation = SurfaceRotation::NONE;
	};

	// A read-back frame as an upright RGBA picture, ready for the frame sequence writer (QueueSequenceSurface takes it).
	struct VulkanCapturedPicture
	{
		SDL_Surface* m_Pixels = nullptr; // owned by whoever takes it
		VulkanFrameCaptureRequest m_Request;
	};

	struct VulkanUIFrameSlot
	{
		VkCommandPool m_CommandPool = VK_NULL_HANDLE;
		VkCommandBuffer m_CommandBuffer = VK_NULL_HANDLE;
		VkSemaphore m_ImageAcquired = VK_NULL_HANDLE;
		VkFence m_InFlight = VK_NULL_HANDLE;
		VulkanFrameReadback m_Readback;
		// The external frame number (render::BeginVulkanExternalFrame) of the pass in flight from this slot; 0 = none.
		u64 m_ExternalFrame = 0;
	};

	// Cached ImGui descriptor set for one 3D panel's render::TextureHandle (re-registered only on handle/view change).
	struct VulkanPanelTexture
	{
		render::TextureHandle m_Handle;
		VkImageView m_View = VK_NULL_HANDLE;
		VkDescriptorSet m_DescriptorSet = VK_NULL_HANDLE;
	};

	// A descriptor set a panel texture gave up. It is freed once every submission that could still read it has finished,
	// which is known from the number of UI submissions made when it was retired (see FlushRetiredDescriptors).
	struct VulkanRetiredDescriptor
	{
		VkDescriptorSet m_Set = VK_NULL_HANDLE;
		u64 m_SubmitCountWhenRetired = 0;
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
		// The size the UI is laid out at: the window's pixels (landscape on a phone in landscape). Equal to m_Extent
		// when unturned.
		VkExtent2D m_DisplayExtent = {};
		// The turn and the turned ImGui pipeline; the pipeline exists only when the surface reports a quarter turn
		// (VulkanPreRotation.h).
		VulkanPreRotation m_PreRotation;
		// What ImGui's pipeline and the ones of m_SwapchainChanged were last made for; kept while there is no swapchain.
		VkFormat m_PipelineFormat = VK_FORMAT_UNDEFINED;
		SurfaceRotation m_PipelineRotation = SurfaceRotation::NONE;
		VkImageUsageFlags m_SwapchainUsage = 0;
		u32 m_MinImageCount = 2;
		std::vector<VkImage> m_Images;
		std::vector<VkImageView> m_ImageViews;
		// Per-swapchain-image render-finished semaphores (Khronos swapchain_semaphore_reuse guidance).
		std::vector<VkSemaphore> m_RenderFinishedSemaphores;
		// The previous swapchain's semaphores: a present may still wait on them after vkDeviceWaitIdle, so they are destroyed
		// one recreation later (no VK_EXT_swapchain_maintenance1 fence).
		std::vector<VkSemaphore> m_RetiredSemaphores;
		// Descriptors retired during panel resize/recreate; freed after the UI submissions that may read them completed.
		std::vector<VulkanRetiredDescriptor> m_RetiredDescriptors;
		// UI frames submitted to the queue so far (a frame that failed before its submit is not counted).
		u64 m_SubmitCount = 0;
		// The GPU-driven canvas pass that runs inside the ImGui pass (VulkanCanvas.h)
		VulkanCanvasRenderer m_Canvas;
		VulkanUIFrameSlot m_Frames[VULKAN_UI_FRAMES_IN_FLIGHT];
		u32 m_FrameSlot = 0;
		u32 m_AcquiredImageIndex = ~0u;
		bool m_HasAcquiredImage = false;
		// How long the last RenderVulkanUIFrame waited: for the GPU to finish an earlier frame and for the display to give an
		// image back. No work of the CPU (CPUWorkMilliseconds).
		f32 m_WaitMilliseconds = 0.0f;
		bool m_NeedsRecreate = false;
		// acquire, submit or present reported VK_ERROR_DEVICE_LOST: no frame can be drawn on this host again; the editor host tears
		// it down and makes it again (RecoverNativeVulkan), and it quits with an error only when that fails
		bool m_IsDeviceLost = false;
		bool m_DisableVSync = false;
		bool m_IsImGuiVulkanInitialized = false;
		bool m_IsImGuiSDLInitialized = false;
		bool m_IsReady = false;
		// Frame capture (RequestVulkanUIFrameCapture): the request the next frame records, whether the last frame recorded
		// one, and the pictures read back so far.
		bool m_HasCaptureRequest = false;
		bool m_WasCaptureRecorded = false;
		bool m_HasCaptureFailed = false; // a read-back picture could not be made (sticky)
		VulkanFrameCaptureRequest m_CaptureRequest;
		std::vector<VulkanCapturedPicture> m_CapturedPictures;
		VulkanSwapchainChangedFunction m_SwapchainChanged = nullptr;
		void* m_SwapchainChangedContext = nullptr;
	};

	// Initializes the swapchain, frame synchronization objects, ImGui_ImplSDL3 (Vulkan) and ImGui_ImplVulkan.
	// Expects an active ImGui context and a native Vulkan `device` created with `m_PresentationWindow == window`.
	bool InitializeVulkanUIHost(VulkanUIHost& host, SDL_Window* window, render::Device& device, bool disableVSync);

	// Waits for device idle, shuts down ImGui_ImplVulkan / ImGui_ImplSDL3 and destroys swapchain/sync objects.
	// Call ReleaseVulkanPanelTexture on every panel texture BEFORE this, and DestroyEditorGPU AFTER this.
	void ShutdownVulkanUIHost(VulkanUIHost& host);

	// Starts the Vulkan backend frame and releases retired descriptors; does nothing until the host is ready.
	void NewVulkanUIFrame(VulkanUIHost& host);

	// How a canvas draws through the GPU-driven pass; an empty set of options (callback null) when the pass could not
	// be created.
	ui::CanvasGPUHost GetVulkanCanvasOptions(VulkanUIHost& host);

	// Acquires a swapchain image, records dynamic rendering + ImGui_ImplVulkan_RenderDrawData and submits.
	// Returns false when the frame was skipped (minimized window or OUT_OF_DATE); PresentVulkanUIFrame is then a no-op.
	bool RenderVulkanUIFrame(VulkanUIHost& host, const float clearColor[4]);

	// The CPU work of a frame that took `frameMilliseconds`, `waitMilliseconds` of them spent waiting. The two are read from
	// different clocks, so a frame of nothing but waiting is 0, never less.
	[[nodiscard]] constexpr f32 CPUWorkMilliseconds(f32 frameMilliseconds, f32 waitMilliseconds)
	{
		return frameMilliseconds > waitMilliseconds ? frameMilliseconds - waitMilliseconds : 0.0f;
	}

	// Presents the swapchain image rendered by the last RenderVulkanUIFrame.
	void PresentVulkanUIFrame(VulkanUIHost& host);

	// Saves the last rendered UI to `path` as an RGB PNG, upright as the user sees it: the swapchain image (requires
	// TRANSFER_SRC swapchain usage), turned back on the CPU on a turned display.
	bool SaveVulkanUIScreenshot(VulkanUIHost& host, const char* path);

	// True when the swapchain can be copied to the CPU: it has TRANSFER_SRC usage (the surface may not offer it) and a
	// four-byte RGBA or BGRA format. Known after InitializeVulkanUIHost.
	bool CanCaptureVulkanUIFrames(const VulkanUIHost& host);

	// Asks for the next RenderVulkanUIFrame to be copied into its frame slot's read-back buffer.
	//
	// How it works:
	//   - The copy is in the same command buffer that draws the frame: after the draw, before the present transition.
	//   - Call it before RenderVulkanUIFrame. One request at a time.
	//   - False, with the reason logged, when frames cannot be captured or a request is still waiting.
	//
	// When the picture is read:
	//   - When the slot's fence has signalled: at the slot's next use (two frames later at the latest).
	//   - Or at FlushVulkanUICaptures.
	//   - The device is never waited for.
	bool RequestVulkanUIFrameCapture(VulkanUIHost& host, const VulkanFrameCaptureRequest& request);

	// After RenderVulkanUIFrame: true when the frame took the request. A frame that was skipped (a minimised window, an out of
	// date swapchain) did not: the request is dropped and the caller gives its file numbers back.
	bool EndVulkanUIFrameCapture(VulkanUIHost& host);

	// Moves the pictures read back so far to `pictures` (appended, oldest first). Every picture of a run arrives in order of
	// its request.
	void TakeVulkanUICapturedPictures(VulkanUIHost& host, std::vector<VulkanCapturedPicture>& pictures);

	// True when a picture could not be made from a copy; the run's frame sequence is incomplete.
	bool HasVulkanUICaptureFailed(const VulkanUIHost& host);

	// Waits on the fences of the slots that still hold a copy (not for the device) and reads them; call before the frame
	// sequence writer finishes, then TakeVulkanUICapturedPictures.
	void FlushVulkanUICaptures(VulkanUIHost& host);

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
		render::Device& device,
		render::TextureHandle handle
	);

	// Waits for GPU idle and removes `slot`'s cached ImGui descriptor set.
	void ReleaseVulkanPanelTexture(VulkanUIHost& host, VulkanPanelTexture& slot);
} // namespace editor
