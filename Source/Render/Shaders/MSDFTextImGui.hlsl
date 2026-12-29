// Source/Render/Shaders/MSDFTextImGui.hlsl
// The MSDF text shader for the Dear ImGui Vulkan backend (Source/Editor/MSDFTextVulkan.cpp).
//
// Interface:
//   - It replaces the backend's pipeline between two draw callbacks.
//   - So it follows the backend's pipeline layout (imgui_impl_vulkan.cpp):
//   set 0 binding 0  sampled image (the atlas; the backend binds it for the draw command after the begin callback)
//   set 1 binding 0  sampler (the backend's linear sampler)
//   set 2 binding 0  uniform buffer, ui::TextUniforms (ours; the layout adds it after the backend's two sets)
//   push constants   scale (xy) then translate (zw) of the vertex stage, offset 0
//
// Stages:
//   - Vertex input is ImDrawVert (position, uv, RGBA8 colour at locations 0, 1, 2).
//   - The fragment code is ShadeText of MSDFTextShading.hlsli.
//
// Turned display:
//   - The vertex shader turns each position like the backend's own draws (PreRotation.hlsl, PreRotation.hlsli).
//   - The turn is a specialisation constant, one pipeline per rotation (MSDFTextVulkan.cpp).
//
// shader: VSMSDFTextImGui vs vulkan1.3
// shader: PSMSDFTextImGui ps vulkan1.3

#include "MSDFTextConstants.hlsli"
#include "PreRotation.hlsli"

struct ImGuiPushConstants
{
	float2 scale;
	float2 translate;
};

// editor::SurfaceRotation of the swapchain (VK_SPECIALIZATION constant 0, set by MSDFTextVulkan.cpp)
[[vk::constant_id(0)]] const uint SURFACE_QUARTER_TURNS = 0;

[[vk::push_constant]] ImGuiPushConstants g_Push;
[[vk::binding(0, 0)]] Texture2D g_Atlas;
[[vk::binding(0, 1)]] SamplerState g_AtlasSampler;
[[vk::binding(0, 2)]] ConstantBuffer<TextConstants> g_Text;
#include "MSDFTextShading.hlsli"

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

ImGuiVertexOutput VSMSDFTextImGui(ImGuiVertexInput input)
{
	ImGuiVertexOutput output;
	output.clip = ImGuiClipOfPosition(input.position, g_Push.scale, g_Push.translate, SURFACE_QUARTER_TURNS);
	output.color = input.color;
	output.uv = input.uv;

	return output;
}

float4 PSMSDFTextImGui(ImGuiVertexOutput input)
	: SV_Target
{
	return ShadeText(input.uv, input.color);
}
