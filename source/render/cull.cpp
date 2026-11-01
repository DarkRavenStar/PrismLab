// source/render/cull.cpp
// Frustum cull, sort keys, radix sort and draw-stream encoding.
//
// This is the DOD (data-oriented) path, the default of the renderer: one struct of arrays (InstanceTable, scene.h) walked by
// plain functions, no objects per instance. The entity store version of the same job is instances_entities.cpp; it shares everything from
// SortDrawItems down (sort keys, radix sort, draw stream) so only the cull and the gather differ. Why both exist: the DOD
// table is what the benchmarks (BENCHMARKS.md) show to be the cheaper to build and the simpler to hand to the GPU; the entity store
// version shows what the scheduler gives (parallel chunks, tags as filters) so the two can be read side by side.
// A frame runs these steps, in order, each in its own function so it can be timed (PROFILE_ZONE) and tested alone:
//   CullInstances -> BuildDrawItems -> SortDrawItems -> BuildDrawStream   (PrepareDrawStream chains them and fills FrameStats)
// The GPU-driven tier (gpu_cull.cpp, shaders/cull.hlsl) replaces the first three with compute kernels and gives the same set.
#include "cull.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <utility>

#include <profile/profile.h>

namespace render
{
f64 NowSeconds()
{
    using Clock = std::chrono::steady_clock;
    return std::chrono::duration<f64>(Clock::now().time_since_epoch()).count();
}

CullView MakeCullView(const Mat4& viewProj, Vec3 cameraPosition, f32 farDistance, PassKind pass)
{
    return { .m_Frustum = ExtractFrustum(viewProj),
             .m_CameraPosition = cameraPosition,
             .m_FarDistance = farDistance,
             .m_Pass = pass };
}

// What: packs pass | pipeline | mesh | material | depth into one 64-bit integer (field widths: KEY_BITS_* and KEY_SHIFT_* in cull.h).
// Why: sorting one integer with a radix sort is cheaper than a comparison sort with a multi-field comparator, and the order of
// the fields is the order of significance (high to low: pass, pipeline, mesh, material, depth), most expensive state change
// first, so a sorted list changes pipeline least often. Depth sits in the lowest bits, so inside one material the items come
// out near-to-far (early-z).
u64 MakeSortKey(const SortKeyParts& parts)
{
    constexpr u32 DEPTH_MAX = (1u << KEY_BITS_DEPTH) - 1u;
    const f32 depth = std::clamp(parts.m_Depth01, 0.0f, 1.0f);
    const u64 depthBits = static_cast<u64>(depth * static_cast<f32>(DEPTH_MAX));
    return (static_cast<u64>(parts.m_Pass) << KEY_SHIFT_PASS) |
           (static_cast<u64>(parts.m_Pipeline) << KEY_SHIFT_PIPELINE) |
           (static_cast<u64>(parts.m_Mesh) << KEY_SHIFT_MESH) |
           (static_cast<u64>(parts.m_Material) << KEY_SHIFT_MATERIAL) | (depthBits << KEY_SHIFT_DEPTH);
}

// What: writes the table rows whose bounding sphere is inside all six frustum planes and whose pass mask has this pass.
// Where: called once per pass by PrepareDrawStream; reads only the five arrays it needs (x, y, z, radius, mask), which is the
// point of the struct-of-arrays layout: the loop streams 20 bytes per row instead of dragging whole instances through cache.
// The result is in row order (stable), which the CPU/GPU equality test (gpu_cull_test.cpp) relies on.
// The entity store twin is EntityCull in instances_entities.cpp.
void CullInstances(const InstanceTable& table, const CullView& view, std::vector<u32>& visibleRows)
{
    PROFILE_ZONE("render::CullInstances");
    const u32 count = InstanceRowCount(table);
    visibleRows.resize(count);
    const u32 passBit = PassBit(view.m_Pass);
    const f32* planes = &view.m_Frustum.m_Planes[0][0];
    const f32* x = table.m_BoundsX.data();
    const f32* y = table.m_BoundsY.data();
    const f32* z = table.m_BoundsZ.data();
    const f32* radius = table.m_BoundsRadius.data();
    const u32* mask = table.m_PassMask.data();
    u32* out = visibleRows.data();
    u32 visible = 0;
    for (u32 i = 0; i < count; ++i)
    {
        // Branch-free: every plane test is accumulated, the row is written unconditionally and kept by advancing the cursor.
        bool inside = (mask[i] & passBit) != 0;
        for (u32 p = 0; p < 6; ++p)
        {
            const f32* plane = planes + p * 4;
            inside &= (plane[0] * x[i] + plane[1] * y[i] + plane[2] * z[i] + plane[3] + radius[i]) >= 0.0f;
        }
        out[visible] = i;
        visible += inside ? 1u : 0u;
    }
    visibleRows.resize(visible);
}

// What: one (sort key, row) pair per visible row. Why a separate step: the key needs the camera distance and the material's
// pipeline, which are not part of the cull test, and building it as its own loop keeps the cull loop branch-free and the keys
// contiguous for the radix sort. The distance is normalised by the far distance so it fits KEY_BITS_DEPTH bits.
void BuildDrawItems(
    const InstanceTable& table,
    const MaterialTable& materials,
    const CullView& view,
    const std::vector<u32>& visibleRows,
    std::vector<DrawItem>& items
)
{
    PROFILE_ZONE("render::BuildDrawItems");
    items.resize(visibleRows.size());
    const f32 inverseFar = 1.0f / view.m_FarDistance;
    const u32 pass = static_cast<u32>(view.m_Pass);
    for (size_t i = 0; i < visibleRows.size(); ++i)
    {
        const u32 row = visibleRows[i];
        const Vec3 delta = { table.m_BoundsX[row] - view.m_CameraPosition.m_X,
                             table.m_BoundsY[row] - view.m_CameraPosition.m_Y,
                             table.m_BoundsZ[row] - view.m_CameraPosition.m_Z };
        const u32 materialIndex = table.m_Material[row];
        items[i] = { .m_Key = MakeSortKey({ .m_Pass = pass,
                                            .m_Pipeline = materials.m_Pool.items[materialIndex].m_Pipeline,
                                            .m_Mesh = table.m_Mesh[row],
                                            .m_Material = materialIndex,
                                            .m_Depth01 = Length(delta) * inverseFar }),
                     .m_Instance = row };
    }
}

// What: a stable LSD radix sort of the 64-bit keys, 11 bits per pass (6 passes), all histograms built in one scan.
// Why not std::sort: O(n) with sequential writes, and stability keeps equal keys in row order, so the output is deterministic.
// A pass whose digit is the same for every key is skipped (typical for the high bits: one pass kind, a few pipelines).
// `scratch` is the ping-pong buffer, owned by the caller (FrameScratch) so a frame allocates nothing once warm.
void SortDrawItems(std::vector<DrawItem>& items, std::vector<DrawItem>& scratch)
{
    PROFILE_ZONE("render::SortDrawItems");
    constexpr u32 DIGIT_BITS = 11;
    constexpr u32 DIGIT_COUNT = 1u << DIGIT_BITS;
    constexpr u32 PASSES = (64 + DIGIT_BITS - 1) / DIGIT_BITS;
    const size_t n = items.size();
    if (n < 2)
    {
        return;
    }
    scratch.resize(n);
    // All histograms in one scan.
    static thread_local std::vector<u32> histogram;
    histogram.assign(static_cast<size_t>(PASSES) * DIGIT_COUNT, 0);
    for (const DrawItem& item : items)
    {
        for (u32 pass = 0; pass < PASSES; ++pass)
        {
            ++histogram[pass * DIGIT_COUNT + static_cast<u32>((item.m_Key >> (pass * DIGIT_BITS)) & (DIGIT_COUNT - 1))];
        }
    }
    std::vector<DrawItem>* from = &items;
    std::vector<DrawItem>* to = &scratch;
    for (u32 pass = 0; pass < PASSES; ++pass)
    {
        u32* counts = &histogram[pass * DIGIT_COUNT];
        const u32 firstDigit = static_cast<u32>(((*from)[0].m_Key >> (pass * DIGIT_BITS)) & (DIGIT_COUNT - 1));
        if (counts[firstDigit] == n)
        {
            continue;  // every key has the same digit here: the pass would not move anything
        }
        u32 sum = 0;
        for (u32 d = 0; d < DIGIT_COUNT; ++d)
        {
            const u32 c = counts[d];
            counts[d] = sum;
            sum += c;
        }
        for (const DrawItem& item : *from)
        {
            const u32 digit = static_cast<u32>((item.m_Key >> (pass * DIGIT_BITS)) & (DIGIT_COUNT - 1));
            (*to)[counts[digit]++] = item;
        }
        std::swap(from, to);
    }
    if (from != &items)
    {
        items.swap(scratch);
    }
}

// What: turns the sorted items into the draw stream: one 32-bit word per command (SET_PIPELINE, SET_MESH, DRAW run), with a
// state word emitted only when the pipeline or mesh actually changes, and runs of equal (pass, pipeline, mesh) merged into one
// instanced draw (SortKeyGroup drops the material and depth bits, so materials of one mesh share a draw). m_InstanceRows holds the rows in draw order; the renderer uploads them as the per-instance index buffer.
// Why a stream and not a list of draw structs: it is 4 bytes per command, replayable by any backend through
// ExecuteDrawStream (cull.h), and countable in tests without a GPU (CountStreamTriangles below).
void BuildDrawStream(const std::vector<DrawItem>& sortedItems, DrawStream& stream)
{
    PROFILE_ZONE("render::BuildDrawStream");
    stream.m_Words.clear();
    stream.m_InstanceRows.clear();
    stream.m_InstanceRows.reserve(sortedItems.size());
    stream.m_DrawCount = 0;
    stream.m_PipelineChanges = 0;
    stream.m_MeshChanges = 0;
    u32 pipeline = INVALID_ROW;
    u32 mesh = INVALID_ROW;
    u32 runCount = 0;
    u64 runGroup = 0;
    const auto flushRun = [&]()
    {
        if (runCount != 0)
        {
            stream.m_Words.push_back(EncodeStreamWord(DrawOp::DRAW, runCount));
            ++stream.m_DrawCount;
            runCount = 0;
        }
    };
    for (const DrawItem& item : sortedItems)
    {
        const u64 group = SortKeyGroup(item.m_Key);
        if (runCount != 0 && group != runGroup)
        {
            flushRun();
        }
        if (runCount == 0)
        {
            runGroup = group;
            const u32 itemPipeline = SortKeyPipeline(item.m_Key);
            const u32 itemMesh = SortKeyMesh(item.m_Key);
            if (itemPipeline != pipeline)
            {
                stream.m_Words.push_back(EncodeStreamWord(DrawOp::SET_PIPELINE, itemPipeline));
                pipeline = itemPipeline;
                ++stream.m_PipelineChanges;
            }
            if (itemMesh != mesh)
            {
                stream.m_Words.push_back(EncodeStreamWord(DrawOp::SET_MESH, itemMesh));
                mesh = itemMesh;
                ++stream.m_MeshChanges;
            }
        }
        ++runCount;
        stream.m_InstanceRows.push_back(item.m_Instance);
    }
    flushRun();
}

// What: the whole CPU-side frame preparation for one pass (cull, keys, sort, stream) plus the timings the stats panel shows.
// Where: the renderer's CPU path calls it (renderer.cpp, RenderScene); the benchmarks call it directly to time the DOD path
// against EntityRenderer's equivalent.
void PrepareDrawStream(
    const InstanceTable& table,
    const MaterialTable& materials,
    const CullView& view,
    FrameScratch& scratch,
    DrawStream& stream,
    FrameStats& stats
)
{
    PROFILE_ZONE("render::PrepareDrawStream");
    const f64 t0 = NowSeconds();
    CullInstances(table, view, scratch.m_VisibleRows);
    const f64 t1 = NowSeconds();
    BuildDrawItems(table, materials, view, scratch.m_VisibleRows, scratch.m_Items);
    SortDrawItems(scratch.m_Items, scratch.m_Sorted);
    const f64 t2 = NowSeconds();
    BuildDrawStream(scratch.m_Items, stream);
    const f64 t3 = NowSeconds();
    stats.m_InstancesTotal = LiveInstanceCount(table);
    stats.m_InstancesVisible = static_cast<u32>(scratch.m_VisibleRows.size());
    stats.m_DrawCalls = stream.m_DrawCount;
    stats.m_PipelineChanges = stream.m_PipelineChanges;
    stats.m_MeshChanges = stream.m_MeshChanges;
    stats.m_StreamWords = static_cast<u32>(stream.m_Words.size());
    stats.m_CullMs = static_cast<f32>((t1 - t0) * 1000.0);
    stats.m_SortMs = static_cast<f32>((t2 - t1) * 1000.0);
    stats.m_StreamMs = static_cast<f32>((t3 - t2) * 1000.0);
    stats.m_CpuMs = static_cast<f32>((t3 - t0) * 1000.0);
}

namespace
{
// A "backend" for ExecuteDrawStream that draws nothing and only adds up triangles: proves the stream is replayable without a
// GPU and gives the tests an independent triangle count to compare with the statistics.
struct TriangleCounter
{
    const MeshTable* m_Meshes = nullptr;
    u32 m_Mesh = 0;
    u64 m_Triangles = 0;

    void SetPipeline(u32)
    {
    }
    void SetMesh(u32 mesh)
    {
        m_Mesh = mesh;
    }
    void Draw(u32, u32 instanceCount)
    {
        m_Triangles += static_cast<u64>(m_Meshes->m_Pool.items[m_Mesh].m_IndexCount / 3) * instanceCount;
    }
};
}  // namespace

u64 CountStreamTriangles(const DrawStream& stream, const MeshTable& meshes)
{
    TriangleCounter counter{ .m_Meshes = &meshes };
    ExecuteDrawStream(stream, counter);
    return counter.m_Triangles;
}
}  // namespace render
