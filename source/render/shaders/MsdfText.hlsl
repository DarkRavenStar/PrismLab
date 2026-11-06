// source/render/shaders/MsdfText.hlsl
// Text from a multi-channel signed distance field atlas (engine/ui/include/ui/MsdfText.h). One textured quad per glyph.
// The edge is a smooth step exactly one screen pixel wide (screenPxRange from fwidth of the uv), so glyphs stay sharp at any zoom
// with the same atlas; the median of the three channels keeps corners sharp. Weight, outline and shadow are offsets of the same
// distance. ShadeMsdfPixel in engine/ui/src/MsdfText.cpp is this code in C++ (the GPU golden test compares them).
// Output is straight alpha: the pipeline blends with source alpha / one minus source alpha.
// Resource slots follow SDL GPU: vertex uniforms b0 space1, fragment texture + sampler t0 / s0 space2, fragment uniforms b0 space3.
//
// Two fragment entry points share the code: PSMsdfText for the renderer's own pipeline (vertex shader VSMsdfText) and PSMsdfTextSdl for
// SDL's GPU renderer (SDL_GPURenderState, used by the editor): SDL's vertex shader feeds colour (location 0) and uv (location 1), its draw texture is
// the atlas at sampler 0, and the uniform buffer at slot 0 is ui::TextUniforms.
//
// shader: VSMsdfText vs
// shader: PSMsdfText ps
// shader: PSMsdfTextSdl ps

struct ViewConstants
{
    float4 viewport;  // x width, y height in pixels
};

// Mirrors ui::TextUniforms (five rows of 16 bytes).
struct TextConstants
{
    float4 field;  // x field range in atlas texels, y atlas width, z atlas height, w em to field units
    float4 style;  // x weight, y outline width, z shadow softness (field units)
    float4 shadow;  // xy shadow offset in uv units
    float4 outlineColor;
    float4 shadowColor;
};

[[vk::binding(0, 1)]] ConstantBuffer<ViewConstants> g_View : register(b0, space1);
[[vk::binding(0, 3)]] ConstantBuffer<TextConstants> g_Text : register(b0, space3);
[[vk::combinedImageSampler]] Texture2D g_Atlas : register(t0, space2);
[[vk::combinedImageSampler]] SamplerState g_AtlasSampler : register(s0, space2);

struct VertexInput
{
    float2 position : TEXCOORD0;  // pixels, y down
    float2 uv : TEXCOORD1;
    uint color : TEXCOORD2;  // ABGR, red in the low byte (Dear ImGui order)
};

struct VertexOutput
{
    float4 clip : SV_Position;
    float2 uv : TEXCOORD0;
    float4 color : TEXCOORD1;
};

VertexOutput VSMsdfText(VertexInput input)
{
    VertexOutput output;
    output.clip = float4(input.position.x / g_View.viewport.x * 2.0 - 1.0, 1.0 - input.position.y / g_View.viewport.y * 2.0, 0.0, 1.0);
    output.uv = input.uv;
    output.color = float4(
        float(input.color & 255u),
        float((input.color >> 8u) & 255u),
        float((input.color >> 16u) & 255u),
        float((input.color >> 24u) & 255u)) / 255.0;
    return output;
}

float Median(float3 v)
{
    return max(min(v.r, v.g), min(max(v.r, v.g), v.b));
}

// 0 outside, 1 inside, a ramp of total width 2 * halfWidth (field units) centred on the edge.
float EdgeCoverage(float signedDistance, float halfWidth)
{
    return saturate(signedDistance / (2.0 * halfWidth) + 0.5);
}

float4 ShadeText(float2 uv, float4 color)
{
    // Screen pixels the field range spans: never below 1, or the edge would be wider than a pixel (msdfgen README).
    const float2 unitRange = g_Text.field.x / g_Text.field.yz;
    const float2 screenTexSize = 1.0 / fwidth(uv);
    const float screenPxRange = max(0.5 * dot(unitRange, screenTexSize), 1.0);
    const float antiAliasHalfWidth = 0.5 / screenPxRange;

    const float distance = Median(g_Atlas.Sample(g_AtlasSampler, uv).rgb) - 0.5 + g_Text.style.x;
    // Fill over outline over shadow, premultiplied, back to straight alpha at the end.
    const float fillAlpha = EdgeCoverage(distance, antiAliasHalfWidth) * color.a;
    float3 premultiplied = color.rgb * fillAlpha;
    float alpha = fillAlpha;
    const float outlineAlpha = EdgeCoverage(distance + g_Text.style.y, antiAliasHalfWidth) * g_Text.outlineColor.a;
    premultiplied += g_Text.outlineColor.rgb * outlineAlpha * (1.0 - alpha);
    alpha += outlineAlpha * (1.0 - alpha);
    if (g_Text.shadowColor.a > 0.0)
    {
        const float shadowDistance = Median(g_Atlas.Sample(g_AtlasSampler, uv - g_Text.shadow.xy).rgb) - 0.5 + g_Text.style.x;
        const float shadowHalfWidth = max(g_Text.style.z, max(antiAliasHalfWidth, 1.0e-6));
        const float shadowAlpha = EdgeCoverage(shadowDistance + g_Text.style.y, shadowHalfWidth) * g_Text.shadowColor.a;
        premultiplied += g_Text.shadowColor.rgb * shadowAlpha * (1.0 - alpha);
        alpha += shadowAlpha * (1.0 - alpha);
    }
    const float inverseAlpha = alpha > 1.0e-6 ? 1.0 / alpha : 0.0;
    return float4(premultiplied * inverseAlpha, alpha);
}

float4 PSMsdfText(VertexOutput input) : SV_Target
{
    return ShadeText(input.uv, input.color);
}

// SDL's own shaders (built with SDL_shadercross) pass colour and uv between stages as locations 0 and 1; in DXIL those are TEXCOORD0 and
// TEXCOORD1 (not COLOR0), and the semantics must match its vertex shader's outputs or the pipeline cannot be created.
struct SdlFragmentInput
{
    float4 color : TEXCOORD0;
    float2 uv : TEXCOORD1;
};

float4 PSMsdfTextSdl(SdlFragmentInput input) : SV_Target
{
    return ShadeText(input.uv, input.color);
}
