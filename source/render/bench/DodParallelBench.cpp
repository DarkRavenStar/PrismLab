// source/render/bench/DodParallelBench.cpp
// render_dod_parallel_bench: what a jobs::JobSystem ParallelFor gives the DOD frame preparation of the renderer.
//
// Usage: render_dod_parallel_bench [--repeat N] [--instances N]
// Best of N runs (default 5), 100k instances by default, the stress scene of BENCHMARKS.md (StressScene.h, camera at frame 0, forward pass).
// Paradigm: DOD. Free functions over the public tables of SceneTables.h and Cull.h; the only class used is jobs::JobSystem.
//
// Why this file exists: the library steps (CullInstances, BuildDrawItems, SortDrawItems, BuildDrawStream, AddInstance) are single-threaded
// (no thread or jobs symbol in Cull.cpp or SceneTables.cpp). This bench does not change them: it re-implements each step in this file with a
// ParallelFor, checks that the result is identical to the library's (same rows, same keys, same sorted order, same table columns), and
// times both. What each variant costs to parallelize:
//   cull        two phases: every chunk compacts its own visible rows (branch-free, into its own slice), then the chunk counts
//               are prefix-summed (serial, at most a few dozen numbers) and a second ParallelFor moves each slice to its final place,
//               so the output keeps the library's row order.
//   items       one independent key per visible row: a plain ParallelFor map.
//   sort        parallel LSD radix: per-chunk histograms (parallel), per-pass prefix over chunk x digit (serial: 2048 digits x chunks),
//               stable scatter per chunk (parallel). The serial prefix and the scatter's scattered writes are the limit.
//   stream      the run-length encoding is a serial scan over the sorted keys (17 microseconds at 100k): not parallelized, only
//               timed; a ParallelFor call alone costs about as much (see "empty ParallelFor" below).
//   table build the library's AddInstance loop (a push_back per column per row) against a resize + ParallelFor fill of the same rows.
// Run with nothing else running. Not a CTest test; build it in Release.
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#include <jobs/JobSystem.h>
#include <render/Cull.h>
#include <render/SceneTables.h>
#include <render/StressScene.h>

using namespace render;

namespace
{
constexpr u32 DEFAULT_INSTANCE_COUNT = 100000;
constexpr u32 DEFAULT_REPEAT = 5;
constexpr u32 WORKER_COUNTS[] = { 0, 2, 4, 8, 16 };
constexpr u32 CHUNKS_PER_THREAD = 4;  // flat loops: a few chunks per thread so one slow chunk does not stall the join
constexpr u32 MINIMUM_GRAIN = 2048;  // rows per chunk below which a job costs more than it saves
constexpr u32 MAX_CHUNKS = 256;
constexpr u32 COUNTER_STRIDE = 16;  // u32 per padded per-chunk counter (one 64-byte cache line)
// The radix sort uses one chunk per thread (the prefix cost grows with the chunk count) and at least this many items per chunk.
constexpr u32 SORT_MINIMUM_CHUNK_ITEMS = 2048;
constexpr u32 SORT_DIGIT_BITS = 11;
constexpr u32 SORT_DIGIT_COUNT = 1u << SORT_DIGIT_BITS;
constexpr u32 SORT_PASSES = (64 + SORT_DIGIT_BITS - 1) / SORT_DIGIT_BITS;
constexpr u32 SORT_MAX_CHUNKS = 64;
constexpr f32 STRESS_ASPECT = 960.0f / 540.0f;

using Clock = std::chrono::steady_clock;

f64 MillisecondsSince(Clock::time_point start)
{
    return std::chrono::duration<f64, std::milli>(Clock::now() - start).count();
}

u32 ChooseGrain(u32 count, u32 threadCount)
{
    const u32 chunks = threadCount * CHUNKS_PER_THREAD;
    return std::max(MINIMUM_GRAIN, (count + chunks - 1) / chunks);
}

template <typename Prepare, typename Body>
f64 BestOf(u32 repeat, Prepare&& prepare, Body&& body)
{
    f64 best = 1e30;
    for (u32 r = 0; r < repeat; ++r)
    {
        prepare();
        const Clock::time_point start = Clock::now();
        body();
        best = std::min(best, MillisecondsSince(start));
    }
    return best;
}

void Fail(const char* what)
{
    std::fprintf(stderr, "render_dod_parallel_bench: WRONG RESULT in %s\n", what);
    std::exit(1);
}

// ------------------------------------------------------------------------------------------------ cull
// Phase 1 for rows [begin, end): the library's branch-free test, writing the kept rows to scratch[begin + k]. Returns k.
u32 CullChunk(const InstanceTable& table, const CullView& view, u32 begin, u32 end, u32* scratch)
{
    const u32 passBit = PassBit(view.m_Pass);
    const f32* planes = &view.m_Frustum.m_Planes[0][0];
    const f32* x = table.m_BoundsX.data();
    const f32* y = table.m_BoundsY.data();
    const f32* z = table.m_BoundsZ.data();
    const f32* radius = table.m_BoundsRadius.data();
    const u32* mask = table.m_PassMask.data();
    u32 kept = 0;
    for (u32 i = begin; i < end; ++i)
    {
        bool inside = (mask[i] & passBit) != 0;
        for (u32 p = 0; p < 6; ++p)
        {
            const f32* plane = planes + p * 4;
            inside &= (plane[0] * x[i] + plane[1] * y[i] + plane[2] * z[i] + plane[3] + radius[i]) >= 0.0f;
        }
        scratch[begin + kept] = i;
        kept += inside ? 1u : 0u;
    }
    return kept;
}

struct CullScratch
{
    std::vector<u32> m_Slices;  // phase 1 output: chunk c keeps its rows at [c * grain, c * grain + count[c])
    u32 m_Counts[MAX_CHUNKS * COUNTER_STRIDE] = {};
    u32 m_Offsets[MAX_CHUNKS + 1] = {};
};

void CullParallel(
    jobs::JobSystem& jobSystem,
    const InstanceTable& table,
    const CullView& view,
    CullScratch& scratch,
    std::vector<u32>& visibleRows
)
{
    const u32 count = InstanceRowCount(table);
    const u32 grain = ChooseGrain(count, jobSystem.ThreadCount());
    const u32 chunkCount = (count + grain - 1) / grain;
    scratch.m_Slices.resize(count);
    u32* slices = scratch.m_Slices.data();
    jobSystem.ParallelFor
    (
        "render.cull",
        count,
        grain,
        [&](u32 begin, u32 end, u32 chunk)
        {
            scratch.m_Counts[chunk * COUNTER_STRIDE] = CullChunk(table, view, begin, end, slices);
        }
    );
    u32 total = 0;
    for (u32 c = 0; c < chunkCount; ++c)
    {
        scratch.m_Offsets[c] = total;  // serial prefix over at most MAX_CHUNKS numbers
        total += scratch.m_Counts[c * COUNTER_STRIDE];
    }
    visibleRows.resize(total);
    u32* out = visibleRows.data();
    jobSystem.ParallelFor
    (
        "render.cull.gather",
        chunkCount,
        1,
        [&](u32 beginChunk, u32 endChunk, u32)
        {
            for (u32 c = beginChunk; c < endChunk; ++c)
            {
                std::memcpy
                (
                    out + scratch.m_Offsets[c],
                    slices + c * grain,
                    scratch.m_Counts[c * COUNTER_STRIDE] * sizeof(u32)
                );
            }
        }
    );
}

// ------------------------------------------------------------------------------------------------ draw items
void BuildDrawItemsParallel(
    jobs::JobSystem& jobSystem,
    const InstanceTable& table,
    const MaterialTable& materials,
    const CullView& view,
    const std::vector<u32>& visibleRows,
    std::vector<DrawItem>& items
)
{
    const u32 count = static_cast<u32>(visibleRows.size());
    items.resize(count);
    const f32 inverseFar = 1.0f / view.m_FarDistance;
    const u32 pass = static_cast<u32>(view.m_Pass);
    jobSystem.ParallelFor
    (
        "render.items",
        count,
        ChooseGrain(count, jobSystem.ThreadCount()),
        [&](u32 begin, u32 end, u32)
        {
            for (u32 i = begin; i < end; ++i)
            {
                const u32 row = visibleRows[i];
                const core::Vec3 delta = { table.m_BoundsX[row] - view.m_CameraPosition.m_X,
                                           table.m_BoundsY[row] - view.m_CameraPosition.m_Y,
                                           table.m_BoundsZ[row] - view.m_CameraPosition.m_Z };
                const u32 materialIndex = table.m_Material[row];
                items[i] = { .m_Key = MakeSortKey({ .m_Pass = pass,
                                                    .m_Pipeline = materials.m_Pool.m_Items[materialIndex].m_Pipeline,
                                                    .m_Mesh = table.m_Mesh[row],
                                                    .m_Material = materialIndex,
                                                    .m_NormalizedDepth = Length(delta) * inverseFar }),
                             .m_InstanceRow = row };
            }
        }
    );
}

// ------------------------------------------------------------------------------------------------ radix sort
u32 DigitOf(u64 key, u32 pass)
{
    return static_cast<u32>((key >> (pass * SORT_DIGIT_BITS)) & (SORT_DIGIT_COUNT - 1));
}

struct SortScratch
{
    std::vector<u32> m_Histograms;  // [chunk][pass][digit]
    std::vector<u32> m_Offsets;  // [chunk][digit], for the pass being scattered
};

// Stable LSD radix sort, same digits and same skipped passes as SortDrawItems, so the output is identical.
void SortDrawItemsParallel(
    jobs::JobSystem& jobSystem,
    std::vector<DrawItem>& items,
    std::vector<DrawItem>& scratchItems,
    SortScratch& scratch
)
{
    const u32 itemCount = static_cast<u32>(items.size());
    if (itemCount < 2)
    {
        return;
    }
    scratchItems.resize(itemCount);
    const u32 chunkTarget = std::clamp
    (
        jobSystem.ThreadCount(),
        1u,
        std::min(SORT_MAX_CHUNKS, std::max(1u, itemCount / SORT_MINIMUM_CHUNK_ITEMS))
    );
    const u32 grain = (itemCount + chunkTarget - 1) / chunkTarget;
    const u32 chunkCount = (itemCount + grain - 1) / grain;
    constexpr u32 CHUNK_HISTOGRAM_SIZE = SORT_PASSES * SORT_DIGIT_COUNT;
    scratch.m_Histograms.assign(static_cast<size_t>(chunkCount) * CHUNK_HISTOGRAM_SIZE, 0);
    scratch.m_Offsets.resize(static_cast<size_t>(chunkCount) * SORT_DIGIT_COUNT);
    std::vector<DrawItem>* from = &items;
    std::vector<DrawItem>* to = &scratchItems;
    // Parallel: all six histograms of every chunk in one scan.
    jobSystem.ParallelFor
    (
        "render.sort.histogram",
        itemCount,
        grain,
        [&](u32 begin, u32 end, u32 chunk)
        {
            u32* histogram = &scratch.m_Histograms[static_cast<size_t>(chunk) * CHUNK_HISTOGRAM_SIZE];
            for (u32 i = begin; i < end; ++i)
            {
                const u64 key = items[i].m_Key;
                for (u32 pass = 0; pass < SORT_PASSES; ++pass)
                {
                    ++histogram[pass * SORT_DIGIT_COUNT + DigitOf(key, pass)];
                }
            }
        }
    );
    for (u32 pass = 0; pass < SORT_PASSES; ++pass)
    {
        const u32 firstDigit = DigitOf((*from)[0].m_Key, pass);
        u32 firstDigitTotal = 0;
        for (u32 c = 0; c < chunkCount; ++c)
        {
            firstDigitTotal +=
                scratch
                    .m_Histograms[static_cast<size_t>(c) * CHUNK_HISTOGRAM_SIZE + pass * SORT_DIGIT_COUNT + firstDigit];
        }
        if (firstDigitTotal == itemCount)
        {
            continue;  // every key has the same digit here
        }
        // The chunks of `from` hold different keys than at the first scan once an earlier pass moved items, so this pass's
        // per-chunk histogram is counted again on the current order (parallel, one digit only).
        for (u32 c = 0; c < chunkCount; ++c)
        {
            std::memset
            (
                &scratch.m_Histograms[static_cast<size_t>(c) * CHUNK_HISTOGRAM_SIZE + pass * SORT_DIGIT_COUNT],
                0,
                SORT_DIGIT_COUNT * sizeof(u32)
            );
        }
        jobSystem.ParallelFor
        (
            "render.sort.histogram.pass",
            itemCount,
            grain,
            [&](u32 begin, u32 end, u32 chunk)
            {
                u32* histogram =
                    &scratch.m_Histograms[static_cast<size_t>(chunk) * CHUNK_HISTOGRAM_SIZE + pass * SORT_DIGIT_COUNT];
                for (u32 i = begin; i < end; ++i)
                {
                    ++histogram[DigitOf((*from)[i].m_Key, pass)];
                }
            }
        );
        // Serial prefix over digit x chunk: this is the part that does not shrink with more workers (and grows with them).
        u32 running = 0;
        for (u32 d = 0; d < SORT_DIGIT_COUNT; ++d)
        {
            for (u32 c = 0; c < chunkCount; ++c)
            {
                scratch.m_Offsets[static_cast<size_t>(c) * SORT_DIGIT_COUNT + d] = running;
                running +=
                    scratch.m_Histograms[static_cast<size_t>(c) * CHUNK_HISTOGRAM_SIZE + pass * SORT_DIGIT_COUNT + d];
            }
        }
        const std::vector<DrawItem>& source = *from;
        std::vector<DrawItem>& target = *to;
        jobSystem.ParallelFor
        (
            "render.sort.scatter",
            itemCount,
            grain,
            [&](u32 begin, u32 end, u32 chunk)
            {
                u32* offsets = &scratch.m_Offsets[static_cast<size_t>(chunk) * SORT_DIGIT_COUNT];
                for (u32 i = begin; i < end; ++i)
                {
                    target[offsets[DigitOf(source[i].m_Key, pass)]++] = source[i];
                }
            }
        );
        std::swap(from, to);
    }
    if (from != &items)
    {
        items.swap(scratchItems);
    }
}

// ------------------------------------------------------------------------------------------------ table build
struct StressRowSource
{
    const std::vector<StressInstance>* m_Source = nullptr;
    const StressScene* m_Scene = nullptr;
};

// The same rows AddInstance would write for the stress instances, filled by chunks into a table resized once.
void FillTableParallel(jobs::JobSystem& jobSystem, const StressScene& scene, InstanceTable& table)
{
    const u32 count = static_cast<u32>(scene.m_SourceInstances.size());
    table.m_BoundsX.resize(count);
    table.m_BoundsY.resize(count);
    table.m_BoundsZ.resize(count);
    table.m_BoundsRadius.resize(count);
    table.m_PassMask.resize(count);
    table.m_WorldFromLocal.resize(count);
    table.m_Mesh.resize(count);
    table.m_Material.resize(count);
    jobSystem.ParallelFor
    (
        "render.table.fill",
        count,
        ChooseGrain(count, jobSystem.ThreadCount()),
        [&](u32 begin, u32 end, u32)
        {
            for (u32 row = begin; row < end; ++row)
            {
                const StressInstance& source = scene.m_SourceInstances[row];
                const MeshHandle mesh = scene.m_Shapes[source.m_Shape];
                const core::Sphere bounds = TransformSphere
                (
                    scene.m_Meshes.m_Pool.m_Items[mesh.m_Index].m_BoundingSphere,
                    source.m_WorldFromLocal
                );
                table.m_BoundsX[row] = bounds.m_Center.m_X;
                table.m_BoundsY[row] = bounds.m_Center.m_Y;
                table.m_BoundsZ[row] = bounds.m_Center.m_Z;
                table.m_BoundsRadius[row] = bounds.m_Radius;
                table.m_WorldFromLocal[row] = source.m_WorldFromLocal;
                table.m_PassMask[row] = PassBit(PassKind::FORWARD);
                table.m_Mesh[row] = mesh.m_Index;
                table.m_Material[row] = scene.m_MaterialHandles[source.m_Material].m_Index;
            }
        }
    );
    // The dirty bits are shared words (64 blocks each): set serially, one store per word.
    const u32 blockCount = (count + DIRTY_BLOCK_ROWS - 1) / DIRTY_BLOCK_ROWS;
    table.m_DirtyRows.m_Bits.assign((blockCount + 63) / 64, ~u64{ 0 });
}

bool SameColumns(const InstanceTable& a, const InstanceTable& b)
{
    return a.m_BoundsX == b.m_BoundsX && a.m_BoundsY == b.m_BoundsY && a.m_BoundsZ == b.m_BoundsZ &&
           a.m_BoundsRadius == b.m_BoundsRadius && a.m_PassMask == b.m_PassMask && a.m_Mesh == b.m_Mesh &&
           a.m_Material == b.m_Material &&
           std::memcmp
           (
               a.m_WorldFromLocal.data(),
               b.m_WorldFromLocal.data(),
               a.m_WorldFromLocal.size() * sizeof(core::Affine)
           ) == 0;
}

bool SameItems(const std::vector<DrawItem>& a, const std::vector<DrawItem>& b)
{
    if (a.size() != b.size())
    {
        return false;
    }
    for (size_t i = 0; i < a.size(); ++i)
    {
        if (a[i].m_Key != b[i].m_Key || a[i].m_InstanceRow != b[i].m_InstanceRow)
        {
            return false;
        }
    }
    return true;
}

void BuildTableSerial(const StressScene& scene, InstanceTable& table)
{
    table = {};
    table.m_BoundsX.reserve(scene.m_SourceInstances.size());
    for (const StressInstance& source : scene.m_SourceInstances)
    {
        AddInstance
        (
            table,
            scene.m_Meshes,
            { .m_Mesh = scene.m_Shapes[source.m_Shape],
              .m_Material = scene.m_MaterialHandles[source.m_Material],
              .m_WorldFromLocal = source.m_WorldFromLocal }
        );
    }
}
}  // namespace

int main(int argc, char** argv)
{
    u32 repeat = DEFAULT_REPEAT;
    u32 instanceCount = DEFAULT_INSTANCE_COUNT;
    for (int i = 1; i < argc; ++i)
    {
        if (std::strcmp(argv[i], "--repeat") == 0 && i + 1 < argc)
        {
            repeat = static_cast<u32>(std::atoi(argv[++i]));
        }
        else if (std::strcmp(argv[i], "--instances") == 0 && i + 1 < argc)
        {
            instanceCount = static_cast<u32>(std::atoi(argv[++i]));
        }
    }
    StressDesc desc;
    desc.m_InstanceCount = instanceCount;
    StressScene scene;
    CreateStressScene(scene, desc, STRESS_ASPECT);
    const StressCameraState camera = MakeStressCamera(desc.m_InstanceCount, desc.m_Spacing, STRESS_ASPECT, 0.0f);
    const CullView view =
        MakeCullView(camera.m_ViewProjection, camera.m_Position, camera.m_FarDistance, PassKind::FORWARD);
    const auto none = []()
    {
    };

    // ---- serial library steps ----
    std::vector<u32> referenceRows;
    std::vector<DrawItem> pristineItems;
    std::vector<DrawItem> referenceSorted;
    std::vector<DrawItem> items;
    std::vector<DrawItem> scratchItems;
    DrawStream stream;
    InstanceTable builtTable;
    const f64 buildSerialMs = BestOf
    (
        repeat,
        none,
        [&]()
        {
            BuildTableSerial(scene, builtTable);
        }
    );
    if (!SameColumns(builtTable, scene.m_Instances))
    {
        Fail("serial table build");
    }
    const f64 cullSerialMs = BestOf
    (
        repeat,
        none,
        [&]()
        {
            CullInstances(scene.m_Instances, view, referenceRows);
        }
    );
    const f64 itemsSerialMs = BestOf
    (
        repeat,
        none,
        [&]()
        {
            BuildDrawItems(scene.m_Instances, scene.m_Materials, view, referenceRows, pristineItems);
        }
    );
    const f64 sortSerialMs = BestOf
    (
        repeat,
        [&]()
        {
            items = pristineItems;
        },
        [&]()
        {
            SortDrawItems(items, scratchItems);
        }
    );
    referenceSorted = items;
    const f64 streamSerialMs = BestOf
    (
        repeat,
        none,
        [&]()
        {
            BuildDrawStream(referenceSorted, stream);
        }
    );
    const f64 serialTotalMs = cullSerialMs + itemsSerialMs + sortSerialMs + streamSerialMs;
    std::printf
    (
        "%u instances, %zu visible, %u draws; best of %u, ms\n"
        "serial library: cull %.4f   items %.4f   sort %.4f   stream %.4f   | frame CPU (sum) %.4f   | table build "
        "(AddInstance x N) %.3f\n\n",
        instanceCount,
        referenceRows.size(),
        stream.m_DrawCount,
        repeat,
        cullSerialMs,
        itemsSerialMs,
        sortSerialMs,
        streamSerialMs,
        serialTotalMs,
        buildSerialMs
    );
    std::printf("workers | empty PFor | cull | x | items | x | sort | x | frame CPU (par steps + serial stream) | x | "
                "table fill | x\n");
    for (const u32 workers : WORKER_COUNTS)
    {
        jobs::JobSystem jobSystem(workers);
        // The floor of one ParallelFor call: one tiny chunk per thread, no work in it.
        const f64 emptyMs = BestOf
        (
            repeat * 20,
            none,
            [&]()
            {
                jobSystem.ParallelFor
                (
                    "render.empty",
                    jobSystem.ThreadCount(),
                    1,
                    [](u32, u32, u32)
                    {
                    }
                );
            }
        );
        CullScratch cullScratch;
        std::vector<u32> rows;
        const f64 cullMs = BestOf
        (
            repeat,
            none,
            [&]()
            {
                CullParallel(jobSystem, scene.m_Instances, view, cullScratch, rows);
            }
        );
        if (rows != referenceRows)
        {
            Fail("parallel cull");
        }
        std::vector<DrawItem> parallelItems;
        const f64 itemsMs = BestOf
        (
            repeat,
            none,
            [&]()
            {
                BuildDrawItemsParallel
                (
                    jobSystem,
                    scene.m_Instances,
                    scene.m_Materials,
                    view,
                    referenceRows,
                    parallelItems
                );
            }
        );
        if (!SameItems(parallelItems, pristineItems))
        {
            Fail("parallel items");
        }
        SortScratch sortScratch;
        const f64 sortMs = BestOf
        (
            repeat,
            [&]()
            {
                items = pristineItems;
            },
            [&]()
            {
                SortDrawItemsParallel(jobSystem, items, scratchItems, sortScratch);
            }
        );
        if (!SameItems(items, referenceSorted))
        {
            Fail("parallel sort");
        }
        // The whole frame: parallel cull, items and sort; the stream stays the library's serial function.
        DrawStream parallelStream;
        const f64 frameMs = BestOf
        (
            repeat,
            none,
            [&]()
            {
                CullParallel(jobSystem, scene.m_Instances, view, cullScratch, rows);
                BuildDrawItemsParallel(jobSystem, scene.m_Instances, scene.m_Materials, view, rows, items);
                SortDrawItemsParallel(jobSystem, items, scratchItems, sortScratch);
                BuildDrawStream(items, parallelStream);
            }
        );
        if (parallelStream.m_Words != stream.m_Words || parallelStream.m_InstanceRows != stream.m_InstanceRows)
        {
            Fail("parallel frame stream");
        }
        InstanceTable filled;
        const f64 fillMs = BestOf
        (
            repeat,
            [&]()
            {
                filled = {};
            },
            [&]()
            {
                FillTableParallel(jobSystem, scene, filled);
            }
        );
        if (!SameColumns(filled, scene.m_Instances))
        {
            Fail("parallel table fill");
        }
        std::printf
        (
            "%7u | %10.4f | %.4f | %5.2f | %.4f | %5.2f | %.4f | %5.2f | %37.4f | %5.2f | %10.3f | %5.2f\n",
            workers,
            emptyMs,
            cullMs,
            cullSerialMs / cullMs,
            itemsMs,
            itemsSerialMs / itemsMs,
            sortMs,
            sortSerialMs / sortMs,
            frameMs,
            serialTotalMs / frameMs,
            fillMs,
            buildSerialMs / fillMs
        );
    }
    DestroyStressScene(scene);
    return 0;
}
