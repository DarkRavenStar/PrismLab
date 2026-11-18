// source/render/RenderSystems.h
// The renderer's CPU frame preparation as systems on the shared job system: cull, sort keys, radix sort, and the chain
// that builds a draw stream.
// Paradigm: DOD. Free functions over the public tables (SceneTables.h, Cull.h); the only context they take is the
// RenderContext below (a pointer to the application's one jobs::JobSystem). Every system runs one profile zone and splits
// its range with JobSystem::ParallelFor, so a system that stopped using the job system would fail the item-count tests
// (source/render/tests/RenderSystemsTests.cpp).
// Result contract: for any worker count (0 = inline) and any steal seed the output is byte-equal to the serial reference
// functions of Cull.h (CullInstances, BuildDrawItems, SortDrawItems), which stay as the reference the tests compare with.
// Who calls it: render::RenderScene (Renderer.cpp), the stress panel (editor/StressPanel.cpp), the render tool and the
// benchmark source/render/bench/DodParallelBench.cpp.
#pragma once

#include <vector>

#include <core/BasicTypes.h>
#include <jobs/JobSystem.h>

#include "Cull.h"

namespace render
{
// What the render systems need from the application. Non-owning; the application keeps the job system alive.
struct RenderContext
{
    jobs::JobSystem* m_Jobs = nullptr;
};

// Minimum items per job: rows (or items) per job. Below the minimum a job costs more than the rows it carries (measured in
// source/render/README.md, "Parallel frame preparation").
constexpr u32 CULL_MINIMUM_ITEMS_PER_JOB = 2048;
constexpr u32 CULL_CHUNKS_PER_THREAD = 4;  // a few chunks per thread so one slow chunk does not stall the join
constexpr u32 VISIBILITY_COUNTER_SPACING_BYTES = 16;  // u32 per padded per-chunk counter (one 64-byte cache line)
constexpr u32 ITEM_MINIMUM_ITEMS_PER_JOB = 2048;
constexpr u32 ITEM_CHUNKS_PER_THREAD = 4;
constexpr u32 SORT_MINIMUM_CHUNK_ITEMS = 2048;  // the radix sort uses one chunk per thread, at least this many items each
constexpr u32 SORT_BITS_PER_PASS = 11;
constexpr u32 SORT_DIGIT_COUNT = 1u << SORT_BITS_PER_PASS;
constexpr u32 SORT_PASS_COUNT = (64 + SORT_BITS_PER_PASS - 1) / SORT_BITS_PER_PASS;
constexpr u32 SORT_MAX_CHUNKS = 64;

// Rows per cull job for a table of `count` rows on `threadCount` threads (tests use it to predict the chunk count).
u32 CullMinimumItemsPerJob(u32 count, u32 threadCount);

// Same result as CullInstances (rows in table order). Two phases: each chunk compacts its rows into its own slice, the
// chunk counts are prefix-summed, a second ParallelFor moves each slice to its place. Zone: render::CullSystem.
void CullSystem
(
    const RenderContext& context,
    const InstanceTable& table,
    const CullView& view,
    FrameScratch& scratch,
    std::vector<u32>& visibleRows
);

// Same result as BuildDrawItems: one independent key per visible row. Zone: render::DrawItemSystem.
void DrawItemSystem
(
    const RenderContext& context,
    const InstanceTable& table,
    const MaterialTable& materials,
    const CullView& view,
    const std::vector<u32>& visibleRows,
    std::vector<DrawItem>& items
);

// Same result as SortDrawItems (stable LSD radix sort, same digits, same skipped passes): per-chunk histograms in
// parallel, a serial prefix over digit x chunk, a stable parallel scatter. Zone: render::SortSystem.
void SortSystem(const RenderContext& context, std::vector<DrawItem>& items, FrameScratch& scratch);

// cull -> keys -> sort (systems) -> stream (serial run-length encoding), filling the CPU part of `stats` like
// PrepareDrawStream. Zone: render::PrepareDrawStreamSystem.
void PrepareDrawStreamSystem
(
    const RenderContext& context,
    const InstanceTable& table,
    const MaterialTable& materials,
    const CullView& view,
    FrameScratch& scratch,
    DrawList& stream,
    FrameStats& stats
);
}  // namespace render
