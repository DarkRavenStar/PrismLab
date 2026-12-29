// Source/Editor/VulkanDeviceLoss.h
// What the Vulkan UI host does with the result of a wait on the GPU.
//
// Results:
//   - A lost device is noted so the editor host recreates it.
//   - After any other failure the wait only returns false.
//
// Testing:
//   - The waits are a row of function pointers (VulkanWaitCalls).
//   - So a test can return VK_ERROR_DEVICE_LOST from a fence wait or from an idle wait.
//
// Where:
//   - Host-free: no Vulkan, no SDL.
//   - Used by VulkanUIHost.cpp and EditorHostDevice.cpp.
//   - Tests: Tests/VulkanDeviceLossTests.cpp.

#pragma once

#include <string_view>

#include "Core/BasicTypes.h"

namespace editor
{
	// The VkResult values the rules below compare with; VulkanUIHost.cpp asserts that they match the Vulkan header.
	inline constexpr i32 VULKAN_RESULT_SUCCESS = 0;
	inline constexpr i32 VULKAN_RESULT_DEVICE_LOST = -4;

	// The calls that wait for the GPU. The Vulkan handles travel as plain pointers: `device` is the VkDevice, `fence` the
	// address of the VkFence. Both return the VkResult value.
	struct VulkanWaitCalls
	{
		// vkWaitForFences on one fence, with no timeout
		i32 (*m_WaitForFence)(void* device, const void* fence) = nullptr;
		// vkDeviceWaitIdle
		i32 (*m_WaitForDeviceIdle)(void* device) = nullptr;
	};

	// Waits for one fence. True when the wait succeeded. A lost device sets `isDeviceLost` (it is never cleared here).
	[[nodiscard]] inline bool WaitForFenceNotingLoss(
		const VulkanWaitCalls& calls,
		void* device,
		const void* fence,
		bool& isDeviceLost
	)
	{
		const i32 result = calls.m_WaitForFence(device, fence);

		if (result == VULKAN_RESULT_DEVICE_LOST)
		{
			isDeviceLost = true;
		}

		return result == VULKAN_RESULT_SUCCESS;
	}

	// Waits for the device to go idle. True when it did. A lost device sets `isDeviceLost`. False without a loss means the wait
	// itself failed (out of memory): the GPU may still read what was submitted, so the caller must not free it.
	[[nodiscard]] inline bool WaitForDeviceIdleNotingLoss(const VulkanWaitCalls& calls, void* device, bool& isDeviceLost)
	{
		const i32 result = calls.m_WaitForDeviceIdle(device);

		if (result == VULKAN_RESULT_DEVICE_LOST)
		{
			isDeviceLost = true;
		}

		return result == VULKAN_RESULT_SUCCESS;
	}

	// Whether the idle wait leaves it safe to free what the GPU read: it went idle, or the device is lost (a lost device runs
	// nothing, and its objects may be destroyed).
	[[nodiscard]] inline bool IsSafeToFreeAfterIdleWait(bool isIdle, bool isDeviceLost)
	{
		return isIdle || isDeviceLost;
	}

	// Waits for the device to go idle before something the GPU may read is freed. True when freeing is safe now: the device
	// went idle, or it is lost. A loss is noted in `isDeviceLost`.
	[[nodiscard]] inline bool WaitForIdleBeforeFreeing(const VulkanWaitCalls& calls, void* device, bool& isDeviceLost)
	{
		const bool isIdle = WaitForDeviceIdleNotingLoss(calls, device, isDeviceLost);

		return IsSafeToFreeAfterIdleWait(isIdle, isDeviceLost);
	}

	// Whether the UI frame that was just submitted is presented: the host is ready, a swapchain image was acquired for it and
	// the device is not lost (presenting on a lost device only fails again; the editor host recovers first).
	[[nodiscard]] inline bool CanPresentUIFrame(bool isReady, bool hasAcquiredImage, bool isDeviceLost)
	{
		const bool isFrameSubmitted = isReady && hasAcquiredImage;

		return isFrameSubmitted && !isDeviceLost;
	}

	// Whether the editor host must tear down and recreate the Vulkan side: the UI host or the render device saw a loss.
	[[nodiscard]] inline bool IsRecoveryNeeded(bool isUiHostLost, bool isRenderDeviceLost)
	{
		return isUiHostLost || isRenderDeviceLost;
	}

	// Whether that recreation waits for the window: the surface of a minimized window has no size (Windows), so no swapchain
	// can be made for it. Tried then, every attempt fails and the editor quits.
	[[nodiscard]] inline bool IsRecoveryWaitingForWindow(bool isRecoveryNeeded, bool isWindowMinimized)
	{
		return isRecoveryNeeded && isWindowMinimized;
	}

	// Whether a run that ends with an error says so in a message box: only a run with a person in front of its window. A
	// program started by a double click has no console, so without one nothing tells why the window is gone. A smoke,
	// screenshot, recording, self test or demo run must not wait for a click. `videoDriver` is SDL's current one, null when
	// SDL has no video system.
	[[nodiscard]] inline bool ShouldShowFailureBox(bool isHeadless, bool isScripted, const char* videoDriver)
	{
		const std::string_view driver = videoDriver != nullptr ? videoDriver : "";
		const bool isWindowless = driver == "dummy" || driver == "offscreen";

		return !isHeadless && !isScripted && !isWindowless;
	}

	// What the box of a run that lost its device says: the way to the unsaved work is named only when a recovery of it was
	// written (a run with no unsaved changes, or one whose write failed, has none to offer).
	[[nodiscard]] inline const char* DeviceLostMessage(bool isRecoveryWritten)
	{
		return isRecoveryWritten
			?
			"The graphics device was lost and could not be made again. Close this, then start PrismLab to get unsaved work back."
			:
			"The graphics device was lost and could not be made again.";
	}

	// Whether the start of native Vulkan waits for the window, for the same reason: minimized while the editor starts, it would
	// cost the run its renderer. A hidden window (a headless run) is never minimized by a person, and a request to quit is
	// answered at once.
	[[nodiscard]] inline bool IsStartWaitingForWindow(bool isHeadless, bool isWindowMinimized, bool isQuitPending)
	{
		const bool canWait = !isHeadless && !isQuitPending;

		return canWait && isWindowMinimized;
	}
} // namespace editor
