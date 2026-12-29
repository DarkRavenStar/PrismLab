// Source/Render/Shaders/PreRotation.hlsl
// Dear ImGui's own shaders with Vulkan pre-rotation.
//
// What it is:
//   - The originals are imgui_impl_vulkan.cpp, glsl_shader.vert and glsl_shader.frag.
//   - The native Vulkan editor passes this pipeline to ImGui_ImplVulkan_RenderDrawData on a turned display.
//     See Source/Editor/VulkanPreRotation.cpp.
//   - The vertex shader turns each position (PreRotation.hlsli). The fragment shader is the backend's, unchanged.
//
// The interface follows the backend's pipeline layout:
//   set 0 binding 0  sampled image (the draw command's texture)
//   set 1 binding 0  sampler (the backend's linear sampler)
//   push constants   scale (xy) then translate (zw) of the vertex stage, offset 0
//
// Inputs:
//   - Vertex input is ImDrawVert: position, uv, RGBA8 colour at locations 0, 1, 2.
//   - The turn is a specialisation constant, so each rotation is its own pipeline.
//     The driver folds the turn's branches away.
//
// shader: VSImGuiTurned vs vulkan1.3
// shader: PSImGuiTurned ps vulkan1.3

#include "PreRotation.hlsli"

struct ImGuiPushConstants
{
	float2 scale;
	float2 translate;
};

// editor::SurfaceRotation of the swapchain (VK_SPECIALIZATION constant 0, set by CreateVulkanPreRotation)
[[vk::constant_id(0)]] const uint SURFACE_QUARTER_TURNS = 0;

[[vk::push_constant]] ImGuiPushConstants g_Push;
[[vk::binding(0, 0)]] Texture2D g_Texture;
[[vk::binding(0, 1)]] SamplerState g_Sampler;

struct ImGuiVertexInput
{
	[[vk::location(0)]] float2 position : TEXCOORD0;
	[[vk::location(1)]] float2 uv : TEXCOORD1;
	[[vk::location(2)]] float4 color : TEXCOORD2;
};

struct ImGuiVertexOutput
{
	float4 clip : SV_Position;
	[[vk::location(0)]] float4 color : TEXCOORD0;
	[[vk::location(1)]] float2 uv : TEXCOORD1;
};

ImGuiVertexOutput VSImGuiTurned(ImGuiVertexInput input)
{
	ImGuiVertexOutput output;
	output.clip = ImGuiClipOfPosition(input.position, g_Push.scale, g_Push.translate, SURFACE_QUARTER_TURNS);
	output.color = input.color;
	output.uv = input.uv;

	return output;
}

float4 PSImGuiTurned(ImGuiVertexOutput input)
	: SV_Target
{
	return input.color * g_Texture.Sample(g_Sampler, input.uv);
}
