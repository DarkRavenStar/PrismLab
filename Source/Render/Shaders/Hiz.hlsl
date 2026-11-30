// Source/Render/Shaders/Hiz.hlsl
// One level of the Hi-Z depth pyramid (maths and layout: Occlusion.h): every destination texel takes the FARTHEST value of a 2 x 2
// block of the source, the block clamped to the source size. The source is the depth buffer (level 0) or the level below.
// The value goes twice: into the level's own texture (the next level gathers from it) and into the pyramid atlas at the level's
// origin (Occlusion.h HizAtlasLayout), which the occlusion test reads as one texture.
// SDL compute convention: sampled texture + sampler t0 / s0 space0 (combined image sampler in SPIR-V), read-write storage
// textures u0, u1 space1, uniforms b0 space2.
//
// shader: CSBuildLevel cs

struct LevelParameters
{
    uint sourceWidth;
    uint sourceHeight;
    uint destinationWidth;
    uint destinationHeight;
    uint atlasOriginX;  // where the destination level starts in the atlas
    uint atlasOriginY;
    uint padding0;
    uint padding1;
};

[[vk::combinedImageSampler]] Texture2D<float> g_Source : register(t0, space0);
[[vk::combinedImageSampler]] SamplerState g_SourceSampler : register(s0, space0);
[[vk::image_format("r32f")]] [[vk::binding(0, 1)]] RWTexture2D<float> g_Destination : register(u0, space1);
[[vk::image_format("r32f")]] [[vk::binding(1, 1)]] RWTexture2D<float> g_Atlas : register(u1, space1);
[[vk::binding(0, 2)]] ConstantBuffer<LevelParameters> g_Level : register(b0, space2);

[numthreads(8, 8, 1)]
void CSBuildLevel(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= g_Level.destinationWidth || id.y >= g_Level.destinationHeight)
    {
        return;
    }
    const float2 sourceSize = float2(g_Level.sourceWidth, g_Level.sourceHeight);
    // One gather returns the four texels around a point; the point is the corner the block's four texels share, half a texel from
    // each of their centres. At the right and bottom edge of an odd size the block reaches one texel past the source, and the
    // source's sampler clamps to the edge (depth and compute-written textures get a nearest, clamping sampler), so the edge texel
    // is returned again, as the min() of BuildHizPyramid does.
    const float2 uv = (float2(id.xy * 2) + 1.0) / sourceSize;
    const float4 block = g_Source.GatherRed(g_SourceSampler, uv);
    const float farthest = max(max(block.x, block.y), max(block.z, block.w));
    g_Destination[id.xy] = farthest;
    g_Atlas[id.xy + uint2(g_Level.atlasOriginX, g_Level.atlasOriginY)] = farthest;
}
