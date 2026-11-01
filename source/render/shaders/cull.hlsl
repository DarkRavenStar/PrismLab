// source/render/shaders/cull.hlsl
// GPU frustum culling and compaction (stage R3, the GPU-driven capability tier), four small kernels over one resource set:
//   CSReset    zero the counters
//   CSCount    one thread per instance: visible? then count it in its mesh's bucket (atomic)
//   CSOffsets  one thread: prefix sum over the buckets, write one indexed indirect draw per mesh slot
//   CSScatter  one thread per instance: visible? then write its row at bucket offset + running position (atomic)
// Visibility is the same test as the CPU path (render::CullInstances): pass bit in the mask and a sphere against six planes.
// The order of rows inside a bucket is not deterministic (atomics); the SET of rows per mesh is.
// Resource slots follow SDL GPU's compute convention: read-only storage t0.. space0 (set 0), read-write storage u0.. space1
// (set 1), uniform buffers b0.. space2 (set 2).
//
// shader: CSReset cs
// shader: CSCount cs
// shader: CSOffsets cs
// shader: CSScatter cs

struct CullRecord
{
    float4 sphere;  // world-space centre, radius
    uint mesh;      // mesh pool slot
    uint mask;      // pass mask (0 = free row)
    uint2 pad;
};

struct MeshInfo
{
    uint indexCount;
    uint firstIndex;
    int vertexOffset;
    uint valid;
};

struct DrawArgs  // SDL_GPUIndexedIndirectDrawCommand
{
    uint indexCount;
    uint instanceCount;
    uint firstIndex;
    int vertexOffset;
    uint firstInstance;
};

struct CullParams
{
    float4 planes[6];
    uint instanceCount;
    uint meshSlots;
    uint passBit;
    uint pad;
};

[[vk::binding(0, 0)]] StructuredBuffer<CullRecord> g_Records : register(t0, space0);
[[vk::binding(1, 0)]] StructuredBuffer<MeshInfo> g_Meshes : register(t1, space0);
// State layout: counts[meshSlots], cursors[meshSlots], offsets[meshSlots], total.
[[vk::binding(0, 1)]] RWStructuredBuffer<uint> g_State : register(u0, space1);
[[vk::binding(1, 1)]] RWStructuredBuffer<uint> g_Visible : register(u1, space1);
[[vk::binding(2, 1)]] RWStructuredBuffer<DrawArgs> g_Args : register(u2, space1);
[[vk::binding(0, 2)]] ConstantBuffer<CullParams> g_Params : register(b0, space2);

bool IsVisible(CullRecord record)
{
    if ((record.mask & g_Params.passBit) == 0)
    {
        return false;
    }
    bool inside = true;
    for (uint p = 0; p < 6; ++p)
    {
        const float4 plane = g_Params.planes[p];
        inside = inside && (dot(plane.xyz, record.sphere.xyz) + plane.w + record.sphere.w >= 0.0);
    }
    return inside;
}

[numthreads(64, 1, 1)]
void CSReset(uint3 id : SV_DispatchThreadID)
{
    if (id.x < g_Params.meshSlots * 3 + 1)
    {
        g_State[id.x] = 0;
    }
}

[numthreads(64, 1, 1)]
void CSCount(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= g_Params.instanceCount)
    {
        return;
    }
    const CullRecord record = g_Records[id.x];
    if (IsVisible(record))
    {
        uint previous;
        InterlockedAdd(g_State[record.mesh], 1, previous);
    }
}

[numthreads(1, 1, 1)]
void CSOffsets(uint3 id : SV_DispatchThreadID)
{
    const uint slots = g_Params.meshSlots;
    uint running = 0;
    for (uint m = 0; m < slots; ++m)
    {
        const uint count = g_State[m];
        g_State[2 * slots + m] = running;
        const MeshInfo mesh = g_Meshes[m];
        DrawArgs args;
        args.indexCount = mesh.valid != 0 ? mesh.indexCount : 0;
        args.instanceCount = mesh.valid != 0 ? count : 0;
        args.firstIndex = mesh.firstIndex;
        args.vertexOffset = mesh.vertexOffset;
        args.firstInstance = running;
        g_Args[m] = args;
        running += count;
    }
    g_State[3 * slots] = running;
}

[numthreads(64, 1, 1)]
void CSScatter(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= g_Params.instanceCount)
    {
        return;
    }
    const CullRecord record = g_Records[id.x];
    if (IsVisible(record))
    {
        uint position;
        InterlockedAdd(g_State[g_Params.meshSlots + record.mesh], 1, position);
        g_Visible[g_State[2 * g_Params.meshSlots + record.mesh] + position] = id.x;
    }
}
