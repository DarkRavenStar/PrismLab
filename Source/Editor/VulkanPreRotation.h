// Source/Editor/VulkanPreRotation.h
// Vulkan pre-rotation of the native Vulkan editor (the maths and its sources: PreRotation.h).
//
// When the surface reports a quarter turn (an Android phone in landscape):
//   - The UI keeps its upright layout and draws straight into the swapchain image.
//   - The preTransform of that image is the surface's currentTransform (ChooseVulkanPreTransform).
//   - A mirrored transform is left to the compositor.
//
// What is turned:
//   - The vertex shaders turn every position (Source/Render/Shaders/PreRotation.hlsli).
//     ImGui's draws go through the turned pipeline made here (PreRotation.hlsl).
//     The MSDF text and the canvas go through their own pipelines.
//   - The scissor rectangles are turned on the CPU (TurnImGuiDrawDataForSwapchain), so the GPU clips in swapchain pixels.
//
// Cost and ownership:
//   - No extra pass or picture image is needed, which is what Android's guide recommends.
//   - With no turn (desktop) nothing here is created and ImGui draws with the backend's own pipeline.
//   - Owned by VulkanUIHost (VulkanUIHost.cpp), rebuilt with the swapchain after the device is idle.

#pragma once

#include <vector>

#include "Editor/PreRotation.h"
#include "Editor/VulkanImGuiPipeline.h"
#include "Render/Vulkan/VulkanPresentation.h"

struct ImDrawData;

namespace editor
{
	struct VulkanPreRotation
	{
		SurfaceRotation m_Rotation = SurfaceRotation::NONE;
		VkFormat m_Format = VK_FORMAT_UNDEFINED;
		// The backend's first two set layouts and push range (VulkanImGuiPipeline.h), so its bound sets stay valid.
		VkDescriptorSetLayout m_SetLayouts[IMGUI_VULKAN_BACKEND_SET_COUNT] = {};
		VkPipelineLayout m_PipelineLayout = VK_NULL_HANDLE;
		// ImGui's shaders with the turn (PreRotation.hlsl), passed to ImGui_ImplVulkan_RenderDrawData.
		VkPipeline m_ImGuiPipeline = VK_NULL_HANDLE;
		// The upright clip rectangles of the frame being recorded, put back after it (RestoreImGuiDrawData).
		std::vector<PlaneRect> m_UprightClipRects;
		core::Vec2 m_UprightDisplaySize;
	};

	// The swapchain's preTransform and the UI's turn for `capabilities` (ChoosePreTransform of PreRotation.h); a surface whose
	// transform cannot be matched is logged.
	PreTransformChoice ChooseVulkanPreTransform(const VkSurfaceCapabilitiesKHR& capabilities);

	// The first memory type in `typeBits` with every flag of `properties`; ~0u when there is none.
	u32 FindVulkanMemoryType(VkPhysicalDevice physicalDevice, u32 typeBits, VkMemoryPropertyFlags properties);

	// One whole-image colour barrier (single mip, single layer).
	void TransitionVulkanColorImage
	(
		VkCommandBuffer commandBuffer,
		VkImage image,
		VkImageLayout oldLayout,
		VkImageLayout newLayout,
		VkPipelineStageFlags2 srcStage,
		VkAccessFlags2 srcAccess,
		VkPipelineStageFlags2 dstStage,
		VkAccessFlags2 dstAccess
	);

	// Creates the turned ImGui pipeline for a swapchain of `format` turned by `rotation`. Expects `preRotation` destroyed
	// (DestroyVulkanPreRotation). False, with everything released and the reason logged, when a Vulkan object or the shader blob
	// is missing.
	bool CreateVulkanPreRotation
	(
		VulkanPreRotation& preRotation,
		const render::VulkanPresentationHandles& handles,
		SurfaceRotation rotation,
		VkFormat format
	);

	// Releases every object; the device must be idle. Safe on an empty or half-created `preRotation`.
	void DestroyVulkanPreRotation(VulkanPreRotation& preRotation, const render::VulkanPresentationHandles& handles);

	// Before ImGui_ImplVulkan_RenderDrawData on a turned display: every clip rectangle becomes its swapchain rectangle and
	// DisplaySize the swapchain image's size in points, so the backend's viewport, scissors and push constants are the swapchain's
	// (the shaders turn the upright positions). Expects a single-viewport draw (DisplayPos 0, 0).
	void TurnImGuiDrawDataForSwapchain(ImDrawData& drawData, VulkanPreRotation& preRotation);

	// After the draw is recorded: puts the upright clip rectangles and DisplaySize back, so the draw data reads as ImGui built it.
	void RestoreImGuiDrawData(ImDrawData& drawData, const VulkanPreRotation& preRotation);
} // namespace editor
