// Source/Render/Shaders/Cull.hlsl
// GPU frustum and Hi-Z occlusion culling and compaction (the GPU-driven capability tier), five small kernels over one resource set:
//   CSReset    zero the counters
//   CSCount    one thread per instance: visible? then count it in its mesh's bucket (atomic) and keep, per row, the position the
//              atomic returned
//   CSOffsets  one thread: prefix sum over the buckets, write one indexed indirect draw per non-empty mesh slot (compacted),
//              zero-instance draws after them, and the draw count (read by vkCmdDrawIndexedIndirectCount)
//   CSScatter  one thread per instance: has a position? then write its row at bucket offset + position (no second test)
//   CSHistory  one thread per instance: remember for the next frame whether it passed frustum and occlusion tests, and count them
// "Visible" depends on the mode (g_CullParameters.mode):
//   0  frustum only: the pass bit in the mask and a sphere against six planes (the same test as render::CullInstances)
//   1  occlusion phase 1: frustum, and the instance was drawn last frame (g_History != 0): drawn without an occlusion test
//   2  occlusion phase 2: frustum, was NOT drawn in phase 1 (g_History == 0), and not hidden by the depth pyramid built from the
//      depth phase 1 drew (the Hi-Z test, a copy of Occlusion.cpp). Phase 1 and 2 together draw every instance that is in the
//      frustum and not hidden by geometry of this very frame, so the result is conservative whatever the camera did.
// The order of rows inside a bucket is not deterministic (atomics); the SET of rows per mesh is.
// CullParameters is mirrored by GpuCullParameters in GpuCuller.h (the one definition, with size and offset checks).
// Resource slots follow SDL GPU's compute convention: sampled textures t0.. space0 then read-only storage buffers (the numbering
// continues: the pyramid atlas is t0, the buffers t1, t2), read-write storage u0.. space1, uniform buffers b0.. space2.
//
// shader: CSReset cs
// shader: CSCount cs
// shader: CSOffsets cs
// shader: CSScatter cs
// shader: CSHistory cs

// CullRecord (m_Sphere: world-space centre and radius; m_Mesh: mesh pool slot; m_PassMask: pass mask, 0 = free row), MeshRecord
// and DrawIndexedArguments (VkDrawIndexedIndirectCommand, SDL_GPUIndexedIndirectDrawCommand) come from the C++ structs
// (SceneTables.h, Device.h): metagen writes them to GpuStructs.hlsli.
#include "GpuStructs.hlsli"

struct CullParameters
{
    float4 planes[6];
    float4 viewProjectionRows[4];  // row-major view-projection
    uint instanceCount;
    uint meshSlotCount;
    uint passBit;
    uint mode;
    uint depthWidth;   // depth buffer size in pixels
    uint depthHeight;
    uint levelCount;   // pyramid levels in use
    float depthBias;   // OcclusionSettings::m_DepthBias
};

static const uint MODE_FRUSTUM = 0;
static const uint MODE_PHASE_1 = 1;
static const uint MODE_PHASE_2 = 2;
static const uint HIZ_BASE_SHIFT = 1;
static const int HIZ_MAX_SAMPLES_PER_AXIS = 4;  // Occlusion.h: a sphere needing more texels per axis counts as visible
// The state buffer: one count and one offset per mesh slot, then the extra words (GpuCuller.h holds the same numbers).
static const uint STATE_WORDS_PER_SLOT = 2;
static const uint STATE_EXTRA_WORDS = 4;
static const uint STATE_TOTAL = 0;  // the extra words, counted from the end of the offsets
static const uint STATE_FRUSTUM_COUNT = 1;
static const uint STATE_NOT_OCCLUDED_COUNT = 2;
static const uint STATE_DRAW_COUNT = 3;
static const uint NOT_IN_BUCKET = 0xffffffffu;  // g_BucketPositions of a row the phase does not draw

// Every pyramid level in one texture (Occlusion.h HizAtlasLayout), read with a nearest, clamping sampler.
[[vk::combinedImageSampler]] Texture2D<float> g_HizAtlas : register(t0, space0);
[[vk::combinedImageSampler]] SamplerState g_HizSampler : register(s0, space0);

[[vk::binding(1, 0)]] StructuredBuffer<CullRecord> g_CullRecords : register(t1, space0);
[[vk::binding(2, 0)]] StructuredBuffer<MeshRecord> g_MeshRecords : register(t2, space0);
// State layout: counts[meshSlotCount], offsets[meshSlotCount], total, frustum count, not-occluded count, draw count (the count
// buffer of the indirect-count draw).
[[vk::binding(0, 1)]] RWStructuredBuffer<uint> g_State : register(u0, space1);
[[vk::binding(1, 1)]] RWStructuredBuffer<uint> g_VisibleRows : register(u1, space1);
[[vk::binding(2, 1)]] RWStructuredBuffer<DrawIndexedArguments> g_DrawArguments : register(u2, space1);
[[vk::binding(3, 1)]] RWStructuredBuffer<uint> g_History : register(u3, space1);  // per instance row: 1 = drawn / visible last frame
// Per instance row, written by CSCount and read by CSScatter of the same phase: the row's position inside its mesh's bucket.
[[vk::binding(4, 1)]] RWStructuredBuffer<uint> g_BucketPositions : register(u4, space1);
[[vk::binding(0, 2)]] ConstantBuffer<CullParameters> g_CullParameters : register(b0, space2);

// Where the extra word `word` (STATE_TOTAL ...) is in the state buffer.
uint StateExtraWord(uint word)
{
    return g_CullParameters.meshSlotCount * STATE_WORDS_PER_SLOT + word;
}

bool IsInFrustum(CullRecord record)
{
    if ((record.m_PassMask & g_CullParameters.passBit) == 0)
    {
        return false;
    }
    bool inside = true;
    for (uint p = 0; p < 6; ++p)
    {
        const float4 plane = g_CullParameters.planes[p];
        inside = inside && (dot(plane.xyz, record.m_Sphere.xyz) + plane.w + record.m_Sphere.w >= 0.0);
    }
    return inside;
}

// Texels per side of `level` for a depth buffer `fullSize` pixels wide or high (Occlusion.cpp HizLevelExtent).
uint HizLevelExtent(uint fullSize, uint level)
{
    const uint shift = level + HIZ_BASE_SHIFT;
    return max(1u, (fullSize + (1u << shift) - 1) >> shift);
}

// Where one level of the pyramid sits in the atlas, and the atlas size (Occlusion.cpp MakeHizAtlasLayout).
struct HizAtlasPlace
{
    uint2 origin;
    uint2 extent;
    float2 inverseAtlasSize;
};

HizAtlasPlace HizAtlasLevel(uint level)
{
    const uint depthWidth = g_CullParameters.depthWidth;
    const uint depthHeight = g_CullParameters.depthHeight;
    const uint columnX = HizLevelExtent(depthWidth, 0);
    uint columnHeight = 0;
    uint columnWidth = 0;
    HizAtlasPlace place;
    place.origin = uint2(0, 0);
    for (uint k = 1; k < g_CullParameters.levelCount; ++k)
    {
        if (k == level)
        {
            place.origin = uint2(columnX, columnHeight);
        }
        columnHeight += HizLevelExtent(depthHeight, k);
        columnWidth = max(columnWidth, HizLevelExtent(depthWidth, k));
    }
    place.extent = uint2(HizLevelExtent(depthWidth, level), HizLevelExtent(depthHeight, level));
    place.inverseAtlasSize = 1.0 / float2(columnX + columnWidth, max(HizLevelExtent(depthHeight, 0), columnHeight));
    return place;
}

// Farthest depth stored in texel (x, y) of the level at `place` (x, y clamped to the level).
float HizTexel(HizAtlasPlace place, uint x, uint y)
{
    const uint2 texel = place.origin + min(uint2(x, y), place.extent - 1);
    return g_HizAtlas.SampleLevel(g_HizSampler, (float2(texel) + 0.5) * place.inverseAtlasSize, 0);
}

// The Hi-Z test of Occlusion.cpp (ProjectSphere, SelectHizLevel, HizFarthestDepth, IsSphereOccluded).
bool IsOccluded(float4 sphere)
{
    if (g_CullParameters.levelCount == 0)
    {
        return false;  // no pyramid: nothing can hide the sphere, and the bound level slots hold nothing that was ever written
    }
    float2 minPixel = float2(1e30, 1e30);
    float2 maxPixel = float2(-1e30, -1e30);
    float nearest = 1e30;
    const float2 depthSize = float2(g_CullParameters.depthWidth, g_CullParameters.depthHeight);
    for (uint corner = 0; corner < 8; ++corner)
    {
        const float4 position = float4(sphere.x + ((corner & 1) != 0 ? sphere.w : -sphere.w),
                                       sphere.y + ((corner & 2) != 0 ? sphere.w : -sphere.w),
                                       sphere.z + ((corner & 4) != 0 ? sphere.w : -sphere.w),
                                       1.0);
        const float4 clip = float4(dot(g_CullParameters.viewProjectionRows[0], position),
                                   dot(g_CullParameters.viewProjectionRows[1], position),
                                   dot(g_CullParameters.viewProjectionRows[2], position),
                                   dot(g_CullParameters.viewProjectionRows[3], position));
        if (clip.w <= 1e-6)
        {
            return false;  // reaches the camera plane: cannot be tested, counts as visible
        }
        const float inverseW = 1.0 / clip.w;
        const float2 pixel = float2((clip.x * inverseW * 0.5 + 0.5) * depthSize.x, (0.5 - clip.y * inverseW * 0.5) * depthSize.y);
        minPixel = min(minPixel, pixel);
        maxPixel = max(maxPixel, pixel);
        nearest = min(nearest, clip.z * inverseW);
    }
    nearest = max(nearest, 0.0);
    const int2 lastPixel = int2(g_CullParameters.depthWidth, g_CullParameters.depthHeight) - 1;
    const int2 minTexel = clamp(int2(floor(minPixel)), int2(0, 0), lastPixel);
    const int2 maxTexel = clamp(int2(floor(maxPixel)), int2(0, 0), lastPixel);
    uint level = 0;
    while (level + 1 < g_CullParameters.levelCount)
    {
        const uint shift = level + HIZ_BASE_SHIFT;
        const int2 span = (maxTexel >> shift) - (minTexel >> shift);
        if (span.x <= 1 && span.y <= 1)
        {
            break;
        }
        ++level;
    }
    const uint shift = level + HIZ_BASE_SHIFT;
    const int2 texels = (maxTexel >> shift) - (minTexel >> shift) + 1;
    if (texels.x > HIZ_MAX_SAMPLES_PER_AXIS || texels.y > HIZ_MAX_SAMPLES_PER_AXIS)
    {
        return false;  // the pyramid was cut short (fewer levels): bounded work, counted as visible
    }
    const HizAtlasPlace place = HizAtlasLevel(level);
    float farthest = 0.0;
    for (int y = minTexel.y >> shift; y <= (maxTexel.y >> shift); ++y)
    {
        for (int x = minTexel.x >> shift; x <= (maxTexel.x >> shift); ++x)
        {
            farthest = max(farthest, HizTexel(place, uint(x), uint(y)));
        }
    }
    return nearest > farthest + g_CullParameters.depthBias;
}

bool IsVisible(CullRecord record, uint row)
{
    if (!IsInFrustum(record))
    {
        return false;
    }
    if (g_CullParameters.mode == MODE_PHASE_1)
    {
        return g_History[row] != 0;
    }
    if (g_CullParameters.mode == MODE_PHASE_2)
    {
        return g_History[row] == 0 && !IsOccluded(record.m_Sphere);
    }
    return true;
}

[numthreads(64, 1, 1)]
void CSReset(uint3 id : SV_DispatchThreadID)
{
    if (id.x < StateExtraWord(STATE_EXTRA_WORDS))
    {
        g_State[id.x] = 0;
    }
}

[numthreads(64, 1, 1)]
void CSCount(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= g_CullParameters.instanceCount)
    {
        return;
    }
    const CullRecord record = g_CullRecords[id.x];
    uint position = NOT_IN_BUCKET;
    if (IsVisible(record, id.x))
    {
        InterlockedAdd(g_State[record.m_Mesh], 1, position);
    }
    // Written for every row, so nothing of an earlier phase or frame is left for CSScatter.
    g_BucketPositions[id.x] = position;
}

[numthreads(1, 1, 1)]
void CSOffsets(uint3 id : SV_DispatchThreadID)
{
    const uint slots = g_CullParameters.meshSlotCount;
    uint running = 0;
    uint drawCount = 0;
    for (uint m = 0; m < slots; ++m)
    {
        const uint count = g_State[m];
        g_State[slots + m] = running;
        const MeshRecord mesh = g_MeshRecords[m];
        if (mesh.m_IsValid != 0 && count > 0)
        {
            DrawIndexedArguments args;
            args.m_IndexCount = mesh.m_IndexCount;
            args.m_InstanceCount = count;
            args.m_FirstIndex = mesh.m_FirstIndex;
            args.m_VertexOffset = mesh.m_BaseVertex;
            args.m_FirstInstance = running;
            g_DrawArguments[drawCount] = args;
            drawCount += 1;
        }
        running += count;
    }
    // Without a count buffer every slot is drawn: the tail draws nothing.
    for (uint d = drawCount; d < slots; ++d)
    {
        DrawIndexedArguments empty;
        empty.m_IndexCount = 0;
        empty.m_InstanceCount = 0;
        empty.m_FirstIndex = 0;
        empty.m_VertexOffset = 0;
        empty.m_FirstInstance = 0;
        g_DrawArguments[d] = empty;
    }
    g_State[StateExtraWord(STATE_TOTAL)] = running;
    g_State[StateExtraWord(STATE_DRAW_COUNT)] = drawCount;
}

// Places the rows CSCount counted. The visibility test is not repeated, so the placed rows are exactly the counted ones.
[numthreads(64, 1, 1)]
void CSScatter(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= g_CullParameters.instanceCount)
    {
        return;
    }
    const uint position = g_BucketPositions[id.x];
    if (position != NOT_IN_BUCKET)
    {
        const uint mesh = g_CullRecords[id.x].m_Mesh;
        g_VisibleRows[g_State[g_CullParameters.meshSlotCount + mesh] + position] = id.x;
    }
}

// Runs after phase 2 with the final pyramid, over every row: history = in the frustum and not hidden. The state words
// STATE_FRUSTUM_COUNT and STATE_NOT_OCCLUDED_COUNT count the frustum-visible and the not-hidden rows (their difference is the
// occluded count of the statistics).
[numthreads(64, 1, 1)]
void CSHistory(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= g_CullParameters.instanceCount)
    {
        return;
    }
    const CullRecord record = g_CullRecords[id.x];
    uint remembered = 0;
    if (IsInFrustum(record))
    {
        uint previous;
        InterlockedAdd(g_State[StateExtraWord(STATE_FRUSTUM_COUNT)], 1, previous);
        if (!IsOccluded(record.m_Sphere))
        {
            remembered = 1;
            InterlockedAdd(g_State[StateExtraWord(STATE_NOT_OCCLUDED_COUNT)], 1, previous);
        }
    }
    g_History[id.x] = remembered;
}
