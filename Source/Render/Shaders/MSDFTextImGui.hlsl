// Source/Render/Shaders/MSDFTextImGui.hlsl
// The MSDF text shader for the Dear ImGui Vulkan backend (Source/Editor/MSDFTextVulkan.cpp). It replaces the backend's pipeline between
// two draw callbacks, so its interface follows the backend's pipeline layout (imgui_impl_vulkan.cpp):
//   set 0 binding 0  sampled image (the atlas; the backend binds it for the draw command after the begin callback)
//   set 1 binding 0  sampler (the backend's linear sampler)
//   set 2 binding 0  uniform buffer, ui::TextUniforms (ours; the layout adds it after the backend's two sets)
//   push constants   scale (xy) then translate (zw) of the vertex stage, offset 0
// Vertex input is ImDrawVert (position, uv, RGBA8 colour at locations 0, 1, 2). The fragment code is ShadeText of MSDFTextShading.hlsli.
//
// shader: VSMsdfTextImGui vs
// shader: PSMsdfTextImGui ps

#include "MSDFTextConstants.hlsli"

struct ImGuiPushConstants
{
	float2 scale;
	float2 translate;
};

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

ImGuiVertexOutput VSMsdfTextImGui(ImGuiVertexInput input)
{
	ImGuiVertexOutput output;
	output.clip = float4(input.position * g_Push.scale + g_Push.translate, 0.0, 1.0);
	output.color = input.color;
	output.uv = input.uv;

	return output;
}

float4 PSMsdfTextImGui(ImGuiVertexOutput input)
	: SV_Target
{
	return ShadeText(input.uv, input.color);
}
