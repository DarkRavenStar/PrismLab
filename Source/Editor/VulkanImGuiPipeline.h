// Source/Editor/VulkanImGuiPipeline.h
// Pipelines that stand in for the Dear ImGui Vulkan backend's own (imgui_impl_vulkan.cpp) inside its render pass: the MSDF text
// pipeline (MSDFTextVulkan.cpp) and the turned UI pipeline of Vulkan pre-rotation (VulkanPreRotation.cpp).
//
// They share the backend's fixed-function state (ImDrawVert triangles, dynamic viewport and scissor, no culling or depth,
// straight-alpha blending) and the start of its pipeline layout: set 0 a sampled image, set 1 a sampler, 16 bytes of vertex
// push constants. Pipeline layouts built from these are compatible with the backend's for sets 0 and 1, so the sets the
// backend binds stay valid when one of these pipelines is bound in its place.

#pragma once

#include "Editor/PreRotation.h"
#include "Render/Vulkan/VulkanPresentation.h"

namespace editor
{
	inline constexpr u32 IMGUI_VULKAN_SET_IMAGE = 0;
	inline constexpr u32 IMGUI_VULKAN_SET_SAMPLER = 1;
	inline constexpr u32 IMGUI_VULKAN_BACKEND_SET_COUNT = 2;
	// scale (xy) and translate (zw) of the backend's vertex push constants
	inline constexpr u32 IMGUI_VULKAN_PUSH_CONSTANT_BYTES = sizeof(float) * 4;

	// One binding of one descriptor of `type`, fragment stage: the definition of the backend's set layouts. Null on failure.
	VkDescriptorSetLayout CreateImGuiSetLayout(const render::VulkanPresentationHandles& handles, VkDescriptorType type);

	// The SPIR-V blob `<shaderName>.<entry>.spv` of the default shader folder as a module; null (and the reason logged)
	// when the blob is missing or cannot be made into a module.
	VkShaderModule LoadEditorShaderModule
	(
		const render::VulkanPresentationHandles& handles,
		const char* shaderName,
		const char* entry
	);

	// A pipeline with the backend's fixed-function state for one colour attachment of `colorFormat`. Specialisation
	// constant 0 of both stages is the quarter turns of `rotation` (PreRotation.hlsli); shaders that do not declare it
	// ignore it. Null on failure.
	VkPipeline CreateImGuiStylePipeline
	(
		const render::VulkanPresentationHandles& handles,
		VkPipelineLayout layout,
		VkFormat colorFormat,
		VkShaderModule vertex,
		const char* vertexEntry,
		VkShaderModule fragment,
		const char* fragmentEntry,
		SurfaceRotation rotation
	);
} // namespace editor
