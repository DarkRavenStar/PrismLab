// source/render/cull.h
// CPU frame preparation (DOD version): frustum cull over the SoA bounds, 64-bit sort keys, a stable radix sort and the
// delta-encoded draw stream. The same DrawItem / sort / stream functions serve the entity store version (instances_entities.h), so the
// two implementations differ only in how the visible items are found.
#pragma once

#include <vector>

#include <core/types.h>

#include "scene.h"
#include "vecmath.h"

namespace render
{
// ------------------------------------------------------------------------------------------------ view
struct CullView
{
    Frustum m_Frustum;
    Vec3 m_CameraPosition;
    f32 m_FarDistance = 1000.0f;  // depth bits of the sort key quantize distance / m_FarDistance
    PassKind m_Pass = PassKind::FORWARD;
};

CullView MakeCullView(const Mat4& viewProj, Vec3 cameraPosition, f32 farDistance, PassKind pass);

// ------------------------------------------------------------------------------------------------ sort key
// 64-bit key, most significant first: pass | pipeline | mesh | material | depth (front to back).
constexpr u32 KEY_BITS_PASS = 4;
constexpr u32 KEY_BITS_PIPELINE = 8;
constexpr u32 KEY_BITS_MESH = 12;
constexpr u32 KEY_BITS_MATERIAL = 16;
constexpr u32 KEY_BITS_DEPTH = 24;
static_assert(KEY_BITS_PASS + KEY_BITS_PIPELINE + KEY_BITS_MESH + KEY_BITS_MATERIAL + KEY_BITS_DEPTH == 64);
constexpr u32 KEY_SHIFT_DEPTH = 0;
constexpr u32 KEY_SHIFT_MATERIAL = KEY_BITS_DEPTH;
constexpr u32 KEY_SHIFT_MESH = KEY_SHIFT_MATERIAL + KEY_BITS_MATERIAL;
constexpr u32 KEY_SHIFT_PIPELINE = KEY_SHIFT_MESH + KEY_BITS_MESH;
constexpr u32 KEY_SHIFT_PASS = KEY_SHIFT_PIPELINE + KEY_BITS_PIPELINE;
// A draw group is every item with the same pipeline and mesh: the key bits above the material.
constexpr u32 KEY_SHIFT_GROUP = KEY_SHIFT_MESH;

struct SortKeyParts
{
    u32 m_Pass = 0;
    u32 m_Pipeline = 0;
    u32 m_Mesh = 0;
    u32 m_Material = 0;
    f32 m_Depth01 = 0.0f;  // 0 = at the camera, 1 = at the far distance
};

u64 MakeSortKey(const SortKeyParts& parts);
inline u64 SortKeyGroup(u64 key)
{
    return key >> KEY_SHIFT_GROUP;
}
inline u32 SortKeyPipeline(u64 key)
{
    return static_cast<u32>(key >> KEY_SHIFT_PIPELINE) & ((1u << KEY_BITS_PIPELINE) - 1u);
}
inline u32 SortKeyMesh(u64 key)
{
    return static_cast<u32>(key >> KEY_SHIFT_MESH) & ((1u << KEY_BITS_MESH) - 1u);
}

struct DrawItem
{
    u64 m_Key = 0;
    u32 m_Instance = 0;  // instance table row
};

// ------------------------------------------------------------------------------------------------ draw stream
// One 32-bit word per command: op in the top byte, argument in the low 24 bits. The state commands are emitted only when
// the state changes from the previous draw; DRAW carries the instance count only, because the first instance is the running
// total of the previous draws (delta encoding).
enum class DrawOp : u8
{
    SET_PIPELINE = 1,
    SET_MESH = 2,
    DRAW = 3,
};

constexpr u32 STREAM_ARG_BITS = 24;
constexpr u32 STREAM_ARG_MASK = (1u << STREAM_ARG_BITS) - 1u;

inline u32 EncodeStreamWord(DrawOp op, u32 arg)
{
    return (static_cast<u32>(op) << STREAM_ARG_BITS) | (arg & STREAM_ARG_MASK);
}

struct DrawStream
{
    std::vector<u32> m_Words;
    std::vector<u32>
        m_InstanceRows;  // instance table row of each drawn instance, in draw order (the GPU per-draw index list)
    u32 m_DrawCount = 0;
    u32 m_PipelineChanges = 0;
    u32 m_MeshChanges = 0;
};

// Receives the decoded commands: SetPipeline(id), SetMesh(id), Draw(firstInstance, instanceCount).
template <typename Sink>
void ExecuteDrawStream(const DrawStream& stream, Sink& sink)
{
    u32 firstInstance = 0;
    for (const u32 word : stream.m_Words)
    {
        const u32 arg = word & STREAM_ARG_MASK;
        switch (static_cast<DrawOp>(word >> STREAM_ARG_BITS))
        {
            case DrawOp::SET_PIPELINE:
                sink.SetPipeline(arg);
                break;
            case DrawOp::SET_MESH:
                sink.SetMesh(arg);
                break;
            case DrawOp::DRAW:
                sink.Draw(firstInstance, arg);
                firstInstance += arg;
                break;
        }
    }
}

// ------------------------------------------------------------------------------------------------ steps
// Row indices of the instances that draw in the view's pass and are inside the frustum, in row order.
void CullInstances(const InstanceTable& table, const CullView& view, std::vector<u32>& visibleRows);

// One DrawItem per visible row, with its sort key.
void BuildDrawItems
(
    const InstanceTable& table,
    const MaterialTable& materials,
    const CullView& view,
    const std::vector<u32>& visibleRows,
    std::vector<DrawItem>& items
);

// Stable LSD radix sort by key (ties keep their input order, so the result is deterministic).
void SortDrawItems(std::vector<DrawItem>& items, std::vector<DrawItem>& scratch);

void BuildDrawStream(const std::vector<DrawItem>& sortedItems, DrawStream& stream);

// ------------------------------------------------------------------------------------------------ whole step + stats
struct FrameStats
{
    u32 m_InstancesTotal = 0;
    u32 m_InstancesVisible = 0;
    u32 m_DrawCalls = 0;
    u32 m_PipelineChanges = 0;
    u32 m_MeshChanges = 0;
    u32 m_StreamWords = 0;
    u32 m_DirtyRowsUploaded = 0;
    u32 m_BytesUploaded = 0;
    u64 m_TrianglesSubmitted = 0;
    f32 m_CullMs = 0.0f;
    f32 m_SortMs = 0.0f;  // key build + radix sort
    f32 m_StreamMs = 0.0f;
    f32 m_CpuMs = 0.0f;  // cull + sort + stream (what the benchmark reports)
    f32 m_UploadMs = 0.0f;
    f32 m_GpuMs = 0.0f;  // 0 when not measured
    u32 m_RenderPasses = 0;  // after the frame graph merged passes
    u64 m_AttachmentBytes = 0;  // attachment loads + stores the frame graph planned
};

struct FrameScratch
{
    std::vector<u32> m_VisibleRows;
    std::vector<DrawItem> m_Items;
    std::vector<DrawItem> m_Sorted;
};

// cull -> keys -> sort -> stream, filling the CPU part of `stats`.
void PrepareDrawStream
(
    const InstanceTable& table,
    const MaterialTable& materials,
    const CullView& view,
    FrameScratch& scratch,
    DrawStream& stream,
    FrameStats& stats
);

// Triangles the stream submits (needs the mesh table for the index counts).
u64 CountStreamTriangles(const DrawStream& stream, const MeshTable& meshes);

// Seconds from a monotonic clock, for the CPU timings above.
f64 NowSeconds();
}  // namespace render
