// Source/Render/Shaders/Hiz.hlsl
// One level of the Hi-Z depth pyramid (maths and layout: Occlusion.h): every destination texel takes the FARTHEST value of a 2 x 2
// block of the source, the block clamped to the source size. The source is the depth buffer (level 0) or the level below.
// SDL compute convention: sampled texture + sampler t0 / s0 space0 (combined image sampler in SPIR-V), read-write storage
// texture u0 space1, uniforms b0 space2.
//
// shader: CSBuildLevel cs

struct LevelParameters
{
    uint sourceWidth;
    uint sourceHeight;
    uint destinationWidth;
    uint destinationHeight;
};

[[vk::combinedImageSampler]] Texture2D<float> g_Source : register(t0, space0);
[[vk::combinedImageSampler]] SamplerState g_SourceSampler : register(s0, space0);
[[vk::image_format("r32f")]] [[vk::binding(0, 1)]] RWTexture2D<float> g_Destination : register(u0, space1);
[[vk::binding(0, 2)]] ConstantBuffer<LevelParameters> g_Level : register(b0, space2);

[numthreads(8, 8, 1)]
void CSBuildLevel(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= g_Level.destinationWidth || id.y >= g_Level.destinationHeight)
    {
        return;
    }
    const float2 sourceSize = float2(g_Level.sourceWidth, g_Level.sourceHeight);
    const uint2 lastTexel = uint2(g_Level.sourceWidth - 1, g_Level.sourceHeight - 1);
    float farthest = 0.0;
    for (uint dy = 0; dy < 2; ++dy)
    {
        for (uint dx = 0; dx < 2; ++dx)
        {
            const uint2 texel = min(id.xy * 2 + uint2(dx, dy), lastTexel);
            const float2 uv = (float2(texel) + 0.5) / sourceSize;  // texel centre: the nearest sampler returns exactly this texel
            farthest = max(farthest, g_Source.SampleLevel(g_SourceSampler, uv, 0));
        }
    }
    g_Destination[id.xy] = farthest;
}
