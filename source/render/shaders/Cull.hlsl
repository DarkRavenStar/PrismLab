// source/render/shaders/Cull.hlsl
// GPU frustum culling and compaction (the GPU-driven capability tier), four small kernels over one resource set:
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
    uint passMask;      // pass mask (0 = free row)
    uint2 padding;
};

struct MeshRecord
{
    uint indexCount;
    uint firstIndex;
    int baseVertex;
    uint valid;
};

struct DrawIndexedArguments  // SDL_GPUIndexedIndirectDrawCommand
{
    uint indexCount;
    uint instanceCount;
    uint firstIndex;
    int baseVertex;
    uint firstInstance;
};

struct CullParameters
{
    float4 planes[6];
    uint instanceCount;
    uint meshSlotCount;
    uint passBit;
    uint pad;
};

[[vk::binding(0, 0)]] StructuredBuffer<CullRecord> g_CullRecords : register(t0, space0);
[[vk::binding(1, 0)]] StructuredBuffer<MeshRecord> g_MeshRecords : register(t1, space0);
// State layout: counts[meshSlotCount], cursors[meshSlotCount], offsets[meshSlotCount], total.
[[vk::binding(0, 1)]] RWStructuredBuffer<uint> g_State : register(u0, space1);
[[vk::binding(1, 1)]] RWStructuredBuffer<uint> g_VisibleRows : register(u1, space1);
[[vk::binding(2, 1)]] RWStructuredBuffer<DrawIndexedArguments> g_DrawArguments : register(u2, space1);
[[vk::binding(0, 2)]] ConstantBuffer<CullParameters> g_CullParameters : register(b0, space2);

bool IsVisible(CullRecord record)
{
    if ((record.passMask & g_CullParameters.passBit) == 0)
    {
        return false;
    }
    bool inside = true;
    for (uint p = 0; p < 6; ++p)
    {
        const float4 plane = g_CullParameters.planes[p];
        inside = inside && (dot(plane.xyz, record.sphere.xyz) + plane.w + record.sphere.w >= 0.0);
    }
    return inside;
}

[numthreads(64, 1, 1)]
void CSReset(uint3 id : SV_DispatchThreadID)
{
    if (id.x < g_CullParameters.meshSlotCount * 3 + 1)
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
    if (IsVisible(record))
    {
        uint previous;
        InterlockedAdd(g_State[record.mesh], 1, previous);
    }
}

[numthreads(1, 1, 1)]
void CSOffsets(uint3 id : SV_DispatchThreadID)
{
    const uint slots = g_CullParameters.meshSlotCount;
    uint running = 0;
    for (uint m = 0; m < slots; ++m)
    {
        const uint count = g_State[m];
        g_State[2 * slots + m] = running;
        const MeshRecord mesh = g_MeshRecords[m];
        DrawIndexedArguments args;
        args.indexCount = mesh.valid != 0 ? mesh.indexCount : 0;
        args.instanceCount = mesh.valid != 0 ? count : 0;
        args.firstIndex = mesh.firstIndex;
        args.baseVertex = mesh.baseVertex;
        args.firstInstance = running;
        g_DrawArguments[m] = args;
        running += count;
    }
    g_State[3 * slots] = running;
}

[numthreads(64, 1, 1)]
void CSScatter(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= g_CullParameters.instanceCount)
    {
        return;
    }
    const CullRecord record = g_CullRecords[id.x];
    if (IsVisible(record))
    {
        uint position;
        InterlockedAdd(g_State[g_CullParameters.meshSlotCount + record.mesh], 1, position);
        g_VisibleRows[g_State[2 * g_CullParameters.meshSlotCount + record.mesh] + position] = id.x;
    }
}
