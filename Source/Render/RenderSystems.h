// Source/Render/RenderSystems.h
// The renderer's CPU frame preparation as systems on the shared job system: cull, sort keys, radix sort, and the chain
// that builds a draw stream.
//
// How it works:
//   - Free functions over the public tables (RenderTables.h, Cull.h).
//   - The only context they take is the RenderContext below (the application's one jobs::JobSystem and an allocator).
//
// Threads:
//   - Every system runs one profile zone and splits its range with jobs::ParallelFor.
//   - So a system that stopped using the job system would fail the item-count tests.
//   - Those are in Source/Render/Tests/RenderSystemsTests.cpp.
//
// Result contract:
//   - For any worker count (0 = inline) and any steal seed the output is byte-equal to the serial reference functions.
//   - Those are CullInstances, BuildDrawItems and SortDrawItems of Cull.h. They stay as the reference the tests compare with.
//
// Who calls it:
//   - render::RenderScene (Renderer.cpp), the stress panel (Editor/StressPanel.cpp) and the render tool.
//   - The benchmark Source/Render/Bench/DODParallelBench.cpp.

#pragma once

#include <vector>

#include "Cull.h"

#include "Core/Allocator.h"
#include "Core/BasicTypes.h"
#include "Jobs/JobSystem.h"

namespace render
{
	// What the renderer needs from the application. Non-owning; the application keeps the job system alive, and whatever
	// stands behind the allocator.
	struct RenderContext
	{
		jobs::JobSystem* m_Jobs = nullptr;
		core::Allocator m_Allocator = core::HeapAllocator(); // for the scene tables
	};

	// Minimum items per job: rows (or items) per job. Below the minimum a job costs more than the rows it carries (measured in
	// Docs/Benchmarks/Jobs.md, "Minimum items per job").
	inline constexpr u32 CULL_MINIMUM_ITEMS_PER_JOB = 2048;
	// a few chunks per thread so one slow chunk does not stall the join
	inline constexpr u32 CULL_CHUNKS_PER_THREAD = 4;
	// u32 per padded per-chunk counter (one 64-byte cache line)
	inline constexpr u32 CULL_COUNTER_STRIDE = 16;
	inline constexpr u32 ITEM_MINIMUM_ITEMS_PER_JOB = 2048;
	inline constexpr u32 ITEM_CHUNKS_PER_THREAD = 4;
	// the radix sort uses one chunk per thread, at least this many items each
	inline constexpr u32 SORT_MINIMUM_CHUNK_ITEMS = 2048;
	inline constexpr u32 SORT_BITS_PER_PASS = 11;
	inline constexpr u32 SORT_DIGIT_COUNT = 1u << SORT_BITS_PER_PASS;
	inline constexpr u32 SORT_PASS_COUNT = (64 + SORT_BITS_PER_PASS - 1) / SORT_BITS_PER_PASS;
	inline constexpr u32 SORT_MAX_CHUNKS = 64;

	// Rows per cull job for a table of `count` rows on `threadCount` threads, a multiple of core::simd::STREAM_WIDTH
	// (tests use it to predict the chunk count).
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
} // namespace render
