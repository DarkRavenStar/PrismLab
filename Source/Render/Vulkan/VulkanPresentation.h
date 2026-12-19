// Source/Render/Vulkan/VulkanPresentation.h
// Narrow interop between the native Vulkan render::Device and the editor's swapchain / ImGui_ImplVulkan host.
// Keeps Device.h Vulkan-header-free while letting the host share the same VkInstance, VkPhysicalDevice, VkDevice,
// VkSurfaceKHR, graphics VkQueue, VkPipelineCache, and zero-readback panel VkImageViews.

#pragma once

#include "Render/Device.h"
#include "Render/Vulkan/VulkanLoader.h"

namespace render
{
	struct VulkanPresentationHandles
	{
		VkInstance m_Instance = VK_NULL_HANDLE;
		VkPhysicalDevice m_PhysicalDevice = VK_NULL_HANDLE;
		VkDevice m_Device = VK_NULL_HANDLE;
		VkSurfaceKHR m_Surface = VK_NULL_HANDLE;
		VkQueue m_GraphicsQueue = VK_NULL_HANDLE;
		u32 m_GraphicsQueueFamily = 0;
		VkPipelineCache m_PipelineCache = VK_NULL_HANDLE;
		const VkAllocationCallbacks* m_AllocationCallbacks = nullptr;
		u32 m_ApiVersion = 0;
	};

	// Fills `handles` when `device` is on the native Vulkan backend with a live VkSurfaceKHR; false otherwise.
	bool FindVulkanPresentationHandles(const Device& device, VulkanPresentationHandles& handles);

	// Android destroys a window's native surface on every app switch and screen lock, which leaves the VkSurfaceKHR lost.
	// Destroys the device's presentation surface; every swapchain made from it must be destroyed first.
	void ReleaseVulkanPresentationSurface(Device& device);

	// Makes the presentation surface again from `window`'s current native window and checks that the graphics queue can
	// present to it. False while the platform has no native window yet (the app is coming back from the background).
	bool RecreateVulkanPresentationSurface(Device& device, SDL_Window* window);

	// The sampled VkImageView of `handle` (native Vulkan only); VK_NULL_HANDLE when invalid or on SDL GPU.
	VkImageView GetVulkanTextureView(const Device& device, TextureHandle handle);

	// The currently tracked VkImageLayout of `handle` (native Vulkan only); VK_IMAGE_LAYOUT_UNDEFINED otherwise.
	VkImageLayout GetVulkanTextureLayout(const Device& device, TextureHandle handle);

	// Waits for all work on the native Vulkan device to finish (used on rare swapchain/panel resize and shutdown).
	void WaitVulkanDeviceIdle(Device& device);

	// True once a queue submit, a wait or a present of this device returned VK_ERROR_DEVICE_LOST (or a wait failed): no frame
	// can be recorded on it again. The owner destroys the device and creates a new one (the editor's recovery).
	bool IsVulkanDeviceLost(const Device& device);

	// Marks the device lost as a real loss would, without touching the GPU (the debug switch that tests the recovery:
	// `--inject-device-loss N` of the editor). The next BeginFrame refuses, as it does after a real loss.
	void InjectVulkanDeviceLoss(Device& device);
} // namespace render
