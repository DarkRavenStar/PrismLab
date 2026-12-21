// Source/Render/Tests/RenderSystemsTests.cpp
// Proves the render systems are real users of the shared job system: results byte-equal to the serial reference at every
// worker count and steal seed, and the job system's ParallelFor item counter moves by exactly the rows the system owns.
// A system that looped on its own instead of calling ParallelFor would leave the counter at zero and fail here.

#include <cmath>
#include <vector>

#include "doctest/doctest.h"

#include "Jobs/JobSystem.h"
#include "Render/Cull.h"
#include "Render/RenderSystems.h"
#include "Render/RenderTables.h"
#include "Render/StressScene.h"

namespace rg = render;

namespace
{
	// several chunks of CULL_MINIMUM_ITEMS_PER_JOB rows
	constexpr u32 SYSTEM_TEST_INSTANCE_COUNT = 20000;
	constexpr u32 WORKER_COUNTS[] = { 0, 1, 8 };
	constexpr u32 STEAL_SEEDS[] = { 1, 2, 3 };
	// Below, at and just past the SIMD widths (4 and 8), a scalar tail after full steps, and tables of several cull chunks
	// whose last chunk is not a whole step (a chunk that lost its first-row offset only shows from the second chunk on).
	constexpr u32 CULL_TEST_COUNTS[] =
	{
		0,
		1,
		3,
		4,
		5,
		7,
		8,
		9,
		1000,
		rg::CULL_MINIMUM_ITEMS_PER_JOB + 1,
		3 * rg::CULL_MINIMUM_ITEMS_PER_JOB + 5,
	};
	// The cull test's box: |x|, |y|, |z| <= this, grown by the radius. Centres are whole numbers and the radius is a half,
	// so no sphere sits on a plane and every build (fused multiply-add or not) must give the same rows.
	constexpr f32 CULL_TEST_BOX_HALF_SIZE = 10.0f;
	constexpr f32 CULL_TEST_RADIUS = 0.5f;

	bool SameItems(const std::vector<rg::DrawItem>& a, const std::vector<rg::DrawItem>& b)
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

	struct SortPassCase
	{
		u64 m_KeyMask = 0;
		u32 m_MovingPassCount = 0;
	};

	struct SystemFixture
	{
		rg::StressScene m_Scene;
		rg::CullView m_View;

		SystemFixture()
		{
			rg::CreateStressScene(m_Scene, { .m_InstanceCount = SYSTEM_TEST_INSTANCE_COUNT }, 1.0f);
			m_View = rg::MakeCullView
			(
				m_Scene.m_ViewProjection,
				m_Scene.m_CameraPosition,
				m_Scene.m_FarDistance,
				rg::PassType::FORWARD
			);
		}

		~SystemFixture()
		{
			rg::DestroyStressScene(m_Scene);
		}
	};

	// A table holding only the five columns the cull reads. The centres walk through and past the test box on every axis,
	// and the pass masks cycle through none, forward only, depth only and both.
	rg::InstanceTable MakeCullTestTable(u32 count)
	{
		rg::InstanceTable table;

		for (u32 row = 0; row < count; ++row)
		{
			table.m_BoundsX.push_back(static_cast<f32>(static_cast<i32>(row * 7 % 31) - 15));
			table.m_BoundsY.push_back(static_cast<f32>(static_cast<i32>(row * 5 % 27) - 13));
			table.m_BoundsZ.push_back(static_cast<f32>(static_cast<i32>(row * 3 % 23) - 11));
			table.m_BoundsRadius.push_back(CULL_TEST_RADIUS);
			const u32 forward = (row & 1u) != 0 ? rg::PassBit(rg::PassType::FORWARD) : 0u;
			const u32 depth = (row & 2u) != 0 ? rg::PassBit(rg::PassType::DEPTH) : 0u;
			table.m_PassMask.push_back(forward | depth);
		}

		return table;
	}

	rg::CullView MakeCullTestView(rg::PassType pass)
	{
		rg::CullView view;

		for (u32 plane = 0; plane < 6; ++plane)
		{
			// Two planes per axis, the normals pointing into the box.
			view.m_Frustum.m_Planes[plane][plane / 2] = (plane & 1u) != 0 ? -1.0f : 1.0f;
			view.m_Frustum.m_Planes[plane][3] = CULL_TEST_BOX_HALF_SIZE;
		}

		view.m_Pass = pass;

		return view;
	}

	// The expected rows worked out from the box itself, so the check does not depend on the culling code that the serial
	// and the parallel path share.
	std::vector<u32> ExpectedCullRows(const rg::InstanceTable& table, rg::PassType pass)
	{
		const f32 limit = CULL_TEST_BOX_HALF_SIZE + CULL_TEST_RADIUS;
		std::vector<u32> rows;

		for (u32 row = 0; row < rg::InstanceRowCount(table); ++row)
		{
			const bool isInside = std::fabs(table.m_BoundsX[row]) <= limit &&
				std::fabs(table.m_BoundsY[row]) <= limit &&
				std::fabs(table.m_BoundsZ[row]) <= limit;

			if (isInside && (table.m_PassMask[row] & rg::PassBit(pass)) != 0)
			{
				rows.push_back(row);
			}
		}

		return rows;
	}
} // namespace

TEST_CASE("RenderSystemsRunWithoutAJobSystem")
{
	SystemFixture fixture;
	rg::FrameScratch scratch;
	rg::DrawList stream;
	rg::FrameStats stats;
	rg::PrepareDrawStreamSystem
	(
		{},
		fixture.m_Scene.m_Instances,
		fixture.m_Scene.m_Materials,
		fixture.m_View,
		scratch,
		stream,
		stats
	);

	CHECK(stats.m_InstancesVisible > 0);
	CHECK(scratch.m_Items.size() == stats.m_InstancesVisible);

	for (size_t index = 1; index < scratch.m_Items.size(); ++index)
	{
		CHECK(scratch.m_Items[index - 1].m_Key <= scratch.m_Items[index].m_Key);
	}
}

TEST_CASE("CullSystemKeepsEveryVisibleRowInOrderForUnalignedCountsAndPassMasks")
{
	for (const u32 workers : WORKER_COUNTS)
	{
		jobs::JobSystem jobSystem(workers);
		const rg::RenderContext context{ .m_Jobs = &jobSystem };
		// Reused across the counts, like a frame's scratch: rows of an earlier, larger table must not survive.
		rg::FrameScratch scratch;
		std::vector<u32> serialRows;
		std::vector<u32> parallelRows;

		for (const u32 count : CULL_TEST_COUNTS)
		{
			const rg::InstanceTable table = MakeCullTestTable(count);

			// No row carries the SWATCH_ENTRY_SOURCE bit: that pass must come out empty.
			for (const rg::PassType pass : { rg::PassType::FORWARD, rg::PassType::DEPTH, rg::PassType::SWATCH_ENTRY_SOURCE })
			{
				CAPTURE(workers);
				CAPTURE(count);
				CAPTURE(static_cast<u32>(pass));
				const rg::CullView view = MakeCullTestView(pass);
				const std::vector<u32> expectedRows = ExpectedCullRows(table, pass);
				rg::CullInstances(table, view, serialRows);
				rg::CullSystem(context, table, view, scratch, parallelRows);
				CHECK(serialRows == expectedRows);
				CHECK(parallelRows == expectedRows);

				if (count > 1 && pass != rg::PassType::SWATCH_ENTRY_SOURCE)
				{
					// the comparisons above must compare something
					CHECK_FALSE(expectedRows.empty());
				}
			}
		}
	}
}

TEST_CASE("RenderSystemsMatchTheSerialReferenceAtEveryWorkerCountAndSeed")
{
	SystemFixture fixture;
	const rg::InstanceTable& table = fixture.m_Scene.m_Instances;
	const rg::MaterialTable& materials = fixture.m_Scene.m_Materials;

	rg::FrameScratch referenceScratch;
	rg::DrawList referenceStream;
	rg::FrameStats referenceStats;
	rg::PrepareDrawStream(table, materials, fixture.m_View, referenceScratch, referenceStream, referenceStats);

	REQUIRE(referenceStats.m_InstancesVisible > 0);

	for (const u32 workers : WORKER_COUNTS)
	{
		for (const u32 seed : STEAL_SEEDS)
		{
			jobs::JobSystem jobSystem({ .m_WorkerThreadCount = workers, .m_StealSeed = seed });
			const rg::RenderContext context{ .m_Jobs = &jobSystem };
			rg::FrameScratch scratch;
			rg::DrawList stream;
			rg::FrameStats stats;
			rg::PrepareDrawStreamSystem(context, table, materials, fixture.m_View, scratch, stream, stats);

			CHECK(scratch.m_VisibleRows == referenceScratch.m_VisibleRows);
			CHECK(SameItems(scratch.m_Items, referenceScratch.m_Items));
			CHECK(stream.m_Words == referenceStream.m_Words);
			CHECK(stream.m_InstanceRows == referenceStream.m_InstanceRows);
			CHECK(stats.m_InstancesVisible == referenceStats.m_InstancesVisible);
			CHECK(stats.m_DrawCalls == referenceStats.m_DrawCalls);
		}
	}
}

TEST_CASE("SortSystemCountsAPassAgainOnlyAfterAScatter")
{
	// The key bits decide which passes see differing digits, and so which passes move items.
	constexpr u64 DIGIT_MASK = rg::SORT_DIGIT_COUNT - 1;
	constexpr SortPassCase CASES[] =
	{
		{ .m_KeyMask = 0, .m_MovingPassCount = 0 },
		// The first pass is skipped: the one moving pass still uses the counts of the first scan.
		{ .m_KeyMask = DIGIT_MASK << (3 * rg::SORT_BITS_PER_PASS), .m_MovingPassCount = 1 },
		{ .m_KeyMask = DIGIT_MASK | (DIGIT_MASK << (2 * rg::SORT_BITS_PER_PASS)),
			.m_MovingPassCount = 2 },
		{ .m_KeyMask = ~0ull, .m_MovingPassCount = rg::SORT_PASS_COUNT },
	};

	// several chunks, the last one shorter
	constexpr u32 ITEM_COUNT = 3 * rg::SORT_MINIMUM_CHUNK_ITEMS + 5;
	// odd: consecutive rows differ in every digit
	constexpr u64 KEY_SCRAMBLE = 0x9E3779B97F4A7C15ull;

	for (const u32 workers : WORKER_COUNTS)
	{
		jobs::JobSystem jobSystem(workers);
		const rg::RenderContext context{ .m_Jobs = &jobSystem };

		for (const SortPassCase& sortCase : CASES)
		{
			CAPTURE(workers);
			CAPTURE(sortCase.m_MovingPassCount);
			std::vector<rg::DrawItem> items;

			for (u32 row = 0; row < ITEM_COUNT; ++row)
			{
				rg::DrawItem item{};
				item.m_Key = (row * KEY_SCRAMBLE) & sortCase.m_KeyMask;
				item.m_InstanceRow = row;
				items.push_back(item);
			}

			std::vector<rg::DrawItem> expected = items;
			std::vector<rg::DrawItem> expectedScratch;
			std::vector<u32> histogram;
			rg::SortDrawItems(expected, expectedScratch, histogram);
			rg::FrameScratch scratch;
			const jobs::JobStats before = jobs::GetJobStats(jobSystem);
			rg::SortSystem(context, items, scratch);
			const jobs::JobStats after = jobs::GetJobStats(jobSystem);
			CHECK(SameItems(items, expected));
			// The first scan, one scatter per moving pass, and one count for each moving pass after the first.
			const u32 moving = sortCase.m_MovingPassCount;
			const u32 calls = moving == 0 ? 1 : 2 * moving;
			CHECK(after.m_ParallelForCallCount - before.m_ParallelForCallCount == calls);
			CHECK(after.m_ParallelForItemCount - before.m_ParallelForItemCount == static_cast<u64>(calls) * ITEM_COUNT);
		}
	}
}

// The offset prefix of the sort runs over digit x chunk: one chunk, the most chunks (SORT_MAX_CHUNKS) and a chunk that holds
// none of most digits (its keys are all equal) give the serial order. A job system has one thread more than its workers.
TEST_CASE("SortSystemMatchesTheSerialSortAtOneChunkAndAtTheMostChunks")
{
	struct ChunkCase
	{
		u32 m_Workers = 0;
		u32 m_ItemCount = 0;
		bool m_IsFirstChunkConstant = false;
		u32 m_ExpectedChunks = 0;
	};

	constexpr u64 KEY_SCRAMBLE = 0x9E3779B97F4A7C15ull;
	constexpr ChunkCase CASES[] =
	{
		{
			.m_Workers = 8,
			.m_ItemCount = rg::SORT_MINIMUM_CHUNK_ITEMS,
			.m_ExpectedChunks = 1,
		},
		{
			.m_Workers = 8,
			.m_ItemCount = 2,
			.m_ExpectedChunks = 1,
		},
		{
			.m_Workers = 8,
			.m_ItemCount = 3 * rg::SORT_MINIMUM_CHUNK_ITEMS + 5,
			.m_IsFirstChunkConstant = true,
			.m_ExpectedChunks = 3,
		},
		{
			.m_Workers = 1,
			.m_ItemCount = 3 * rg::SORT_MINIMUM_CHUNK_ITEMS + 5,
			.m_IsFirstChunkConstant = true,
			.m_ExpectedChunks = 2,
		},
		{
			.m_Workers = rg::SORT_MAX_CHUNKS - 1, // the creating thread is one more
			.m_ItemCount = rg::SORT_MAX_CHUNKS * rg::SORT_MINIMUM_CHUNK_ITEMS + 7,
			.m_ExpectedChunks = rg::SORT_MAX_CHUNKS,
		},
	};

	for (const ChunkCase& chunkCase : CASES)
	{
		CAPTURE(chunkCase.m_Workers);
		CAPTURE(chunkCase.m_ItemCount);
		jobs::JobSystem jobSystem(chunkCase.m_Workers);
		const rg::RenderContext context{ .m_Jobs = &jobSystem };
		std::vector<rg::DrawItem> items;

		for (u32 row = 0; row < chunkCase.m_ItemCount; ++row)
		{
			rg::DrawItem item{};
			const bool isConstant = chunkCase.m_IsFirstChunkConstant && row < rg::SORT_MINIMUM_CHUNK_ITEMS;
			item.m_Key = isConstant ? 0 : row * KEY_SCRAMBLE;
			item.m_InstanceRow = row;
			items.push_back(item);
		}

		std::vector<rg::DrawItem> expected = items;
		std::vector<rg::DrawItem> expectedScratch;
		std::vector<u32> histogram;
		rg::SortDrawItems(expected, expectedScratch, histogram);
		rg::FrameScratch scratch;
		rg::SortSystem(context, items, scratch);
		CHECK(SameItems(items, expected));
		// the chunk count the prefix ran over: one histogram of every pass per chunk
		CHECK(scratch.m_SortOffsets.size() == static_cast<size_t>(chunkCase.m_ExpectedChunks) * rg::SORT_DIGIT_COUNT);
	}
}

// A row whose material index is not in the pool falls back to slot 0 on the serial and on the parallel path alike.
TEST_CASE("DrawItemSystemKeepsAForeignMaterialIndexInsideThePool")
{
	constexpr u32 FOREIGN_MATERIAL_OFFSET = 1000;
	constexpr u32 WORKER_COUNT = 3;
	SystemFixture fixture;
	rg::InstanceTable& table = fixture.m_Scene.m_Instances;
	jobs::JobSystem jobSystem(WORKER_COUNT);
	const rg::RenderContext context{ .m_Jobs = &jobSystem };
	rg::FrameScratch scratch;
	rg::CullSystem(context, table, fixture.m_View, scratch, scratch.m_VisibleRows);
	REQUIRE(!scratch.m_VisibleRows.empty());
	const u32 firstVisibleRow = scratch.m_VisibleRows[0];

	// What the row must give: the same item as with material 0 written into it.
	table.m_Material[firstVisibleRow] = 0;
	std::vector<rg::DrawItem> expected;
	rg::BuildDrawItems(table, fixture.m_Scene.m_Materials, fixture.m_View, scratch.m_VisibleRows, expected);

	table.m_Material[firstVisibleRow] = fixture.m_Scene.m_Materials.m_Pool.m_Slots.m_Capacity + FOREIGN_MATERIAL_OFFSET;
	std::vector<rg::DrawItem> serial;
	rg::BuildDrawItems(table, fixture.m_Scene.m_Materials, fixture.m_View, scratch.m_VisibleRows, serial);
	rg::DrawItemSystem(context, table, fixture.m_Scene.m_Materials, fixture.m_View, scratch.m_VisibleRows, scratch.m_Items);

	REQUIRE(serial.size() == expected.size());
	REQUIRE(scratch.m_Items.size() == expected.size());

	for (size_t index = 0; index < expected.size(); ++index)
	{
		CHECK(serial[index].m_Key == expected[index].m_Key);
		CHECK(scratch.m_Items[index].m_Key == expected[index].m_Key);
		CHECK(scratch.m_Items[index].m_InstanceRow == expected[index].m_InstanceRow);
	}
}

TEST_CASE("RenderSystemsCountTheirRowsInTheJobSystem")
{
	SystemFixture fixture;
	const rg::InstanceTable& table = fixture.m_Scene.m_Instances;
	const u32 rows = rg::InstanceRowCount(table);

	for (const u32 workers : WORKER_COUNTS)
	{
		jobs::JobSystem jobSystem(workers);
		const rg::RenderContext context{ .m_Jobs = &jobSystem };
		rg::FrameScratch scratch;

		// Cull: one item per instance row for the cull pass, one per chunk for the gather pass.
		const jobs::JobStats beforeCull = jobs::GetJobStats(jobSystem);
		rg::CullSystem(context, table, fixture.m_View, scratch, scratch.m_VisibleRows);
		const jobs::JobStats afterCull = jobs::GetJobStats(jobSystem);
		const u32 minimumItemsPerJob = rg::CullMinimumItemsPerJob(rows, jobs::ThreadCount(jobSystem));
		const u32 chunks = (rows + minimumItemsPerJob - 1) / minimumItemsPerJob;
		CHECK(afterCull.m_ParallelForItemCount - beforeCull.m_ParallelForItemCount == static_cast<u64>(rows) + chunks);

		CHECK(afterCull.m_ParallelForCallCount - beforeCull.m_ParallelForCallCount == 2);

		// Keys: one item per visible row.
		const u32 visibleCount = static_cast<u32>(scratch.m_VisibleRows.size());
		REQUIRE(visibleCount > 0);
		rg::DrawItemSystem(context, table, fixture.m_Scene.m_Materials, fixture.m_View, scratch.m_VisibleRows, scratch.m_Items);

		const jobs::JobStats afterItems = jobs::GetJobStats(jobSystem);
		CHECK(afterItems.m_ParallelForItemCount - afterCull.m_ParallelForItemCount == visibleCount);

		// Sort: every ParallelFor of the sort covers all items (a histogram scan, then per pass a count and a scatter).
		rg::SortSystem(context, scratch.m_Items, scratch);
		const jobs::JobStats afterSort = jobs::GetJobStats(jobSystem);
		const u64 sortItems = afterSort.m_ParallelForItemCount - afterItems.m_ParallelForItemCount;
		CHECK((sortItems >= visibleCount && sortItems % visibleCount == 0));
	}
}
