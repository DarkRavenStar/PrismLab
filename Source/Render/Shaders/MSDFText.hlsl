// Source/Render/Shaders/MSDFText.hlsl
// Text from a multi-channel signed distance field atlas (Source/UI/MSDFText.h). One textured quad per glyph.
//
// How it works:
//   - The edge is a smooth step exactly one screen pixel wide (screenPxRange from fwidth of the uv).
//   - So glyphs stay sharp at any zoom with the same atlas.
//   - The median of the three channels keeps corners sharp.
//   - Weight, outline and shadow are offsets of the same distance.
//   - ShadeMSDFPixel in Source/UI/MSDFText.cpp is this code in C++ (the GPU golden test compares them).
//   - Output is straight alpha: the pipeline blends with source alpha / one minus source alpha.
//
// Resource slots follow SDL GPU:
//   - Vertex uniforms b0 space1.
//   - Fragment texture + sampler t0 / s0 space2.
//   - Fragment uniforms b0 space3.
//
// Two fragment entry points share the code:
//   - PSMSDFText is for the renderer's own pipeline (vertex shader VSMSDFText).
//   - PSMSDFTextSDL is for SDL's GPU renderer (SDL_GPURenderState, used by the editor).
//   - There SDL's vertex shader feeds colour (location 0) and uv (location 1).
//   - There the draw texture is the atlas at sampler 0, and the uniform buffer at slot 0 is ui::TextUniforms.
//
// shader: VSMSDFText vs
// shader: PSMSDFText ps
// shader: PSMSDFTextSDL ps

struct ViewConstants
{
	float4 viewport; // x width, y height in pixels
};

#include "MSDFTextConstants.hlsli"

[[vk::binding(0, 1)]] ConstantBuffer<ViewConstants> g_View : register(b0, space1);
[[vk::binding(0, 3)]] ConstantBuffer<TextConstants> g_Text : register(b0, space3);
[[vk::combinedImageSampler]] Texture2D g_Atlas : register(t0, space2);
[[vk::combinedImageSampler]] SamplerState g_AtlasSampler : register(s0, space2);
#include "MSDFTextShading.hlsli"

struct VertexInput
{
	float2 position : TEXCOORD0; // pixels, y down
	float2 uv : TEXCOORD1;
	// four bytes read as 0 to 1; red is the low byte of ui::TextVertex::m_Color (Dear ImGui order)
	float4 color : TEXCOORD2;
};

struct VertexOutput
{
	float4 clip : SV_Position;
	float2 uv : TEXCOORD0;
	float4 color : TEXCOORD1;
};

VertexOutput VSMSDFText(VertexInput input)
{
	VertexOutput output;
	output.clip =
		float4(input.position.x / g_View.viewport.x * 2.0 - 1.0, 1.0 - input.position.y / g_View.viewport.y * 2.0, 0.0, 1.0);

	output.uv = input.uv;
	output.color = input.color;

	return output;
}

float4 PSMSDFText(VertexOutput input)
	: SV_Target
{
	return ShadeText(input.uv, input.color);
}

// SDL's own shaders (built with SDL_shadercross) pass colour and uv between stages as locations 0 and 1; in DXIL those are TEXCOORD0 and
// TEXCOORD1 (not COLOR0), and the semantics must match its vertex shader's outputs or the pipeline cannot be created.
struct SDLFragmentInput
{
	float4 color : TEXCOORD0;
	float2 uv : TEXCOORD1;
};

float4 PSMSDFTextSDL(SDLFragmentInput input)
	: SV_Target
{
	return ShadeText(input.uv, input.color);
}
