// Source/Editor/MSDFTextVulkan.h
// The native Vulkan half of the crisp canvas text (MSDFTextHost.h): the packed MSDF sheet as a VkImage / VkImageView registered with
// ImGui_ImplVulkan_AddTexture, a text uniform buffer and a graphics pipeline (Shaders/MSDFTextImGui.hlsl) that the draw callbacks
// switch to between two Dear ImGui draw commands and leave through DrawCallback_ResetRenderState.
//
// The pipeline layout starts with the same two descriptor set layouts and the same push constant range as ImGui's own layout (set 0
// sampled image, set 1 sampler, 16 bytes of vertex push constants), so the backend's binding of the atlas (set 0) for the draw command
// that follows the begin callback stays valid; set 2 is ours (ui::TextUniforms).

#pragma once

#include "Editor/PreRotation.h"
#include "Render/Vulkan/VulkanPresentation.h"
#include "UI/MSDFText.h"

struct ImDrawData;
struct ImGui_ImplVulkan_RenderState;

namespace editor
{
	inline constexpr u32 MSDF_VULKAN_SET_COUNT = 3; // image, sampler, text uniforms

	struct MSDFVulkanText
	{
		render::VulkanPresentationHandles m_Handles;
		VkFormat m_ColorFormat = VK_FORMAT_UNDEFINED;
		// the swapchain's turn the pipeline was built for (VulkanPreRotation.h)
		SurfaceRotation m_Rotation = SurfaceRotation::NONE;
		VkImage m_Image = VK_NULL_HANDLE;
		VkDeviceMemory m_ImageMemory = VK_NULL_HANDLE;
		VkImageView m_ImageView = VK_NULL_HANDLE;
		// the ImGui descriptor set (set 0, sampled image) of the atlas; owned by the ImGui backend's pool
		VkDescriptorSet m_AtlasDescriptor = VK_NULL_HANDLE;
		VkSampler m_Sampler = VK_NULL_HANDLE;
		VkBuffer m_UniformBuffer = VK_NULL_HANDLE;
		VkDeviceMemory m_UniformMemory = VK_NULL_HANDLE;
		VkDescriptorSetLayout m_SetLayouts[MSDF_VULKAN_SET_COUNT] = {};
		VkDescriptorPool m_DescriptorPool = VK_NULL_HANDLE;
		VkDescriptorSet m_SamplerSet = VK_NULL_HANDLE;
		VkDescriptorSet m_TextSet = VK_NULL_HANDLE;
		VkPipelineLayout m_PipelineLayout = VK_NULL_HANDLE;
		VkPipeline m_Pipeline = VK_NULL_HANDLE;
		bool m_IsReady = false;
	};

	// Uploads `sheet` (RGBA8) and builds everything above for a swapchain of `colorFormat` turned by `rotation`. Needs the ImGui
	// Vulkan backend initialised (the atlas is registered with it) and the compiled shaders. Idle GPU work on the queue is waited
	// for. False (nothing is left allocated, the reason is logged) on any failure.
	bool CreateMSDFVulkanText
	(
		MSDFVulkanText& text,
		const render::VulkanPresentationHandles& handles,
		VkFormat colorFormat,
		SurfaceRotation rotation,
		const ui::MSDFAtlas& sheet,
		const ui::TextStyle& style
	);

	// Waits for the device, removes the atlas from the ImGui backend (still alive) and destroys everything. Safe on a half-built or empty block.
	void DestroyMSDFVulkanText(MSDFVulkanText& text);

	// Builds the pipeline again for a new swapchain format or turn (waits for the device first, since the old pipeline may still
	// be in flight). A no-op when `colorFormat` and `rotation` are the current ones. False when the pipeline cannot be built: the
	// text is then not ready.
	bool RecreateMSDFVulkanPipeline(MSDFVulkanText& text, VkFormat colorFormat, SurfaceRotation rotation);

	// The begin callback body: binds the pipeline, the transform of `drawData` and the sampler and text uniform sets on the command buffer of `state`.
	void RecordMSDFVulkanBegin
	(
		const MSDFVulkanText& text,
		const ImGui_ImplVulkan_RenderState& state,
		const ImDrawData& drawData
	);
} // namespace editor
