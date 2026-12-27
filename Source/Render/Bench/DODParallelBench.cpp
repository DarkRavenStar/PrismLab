// Source/Render/Bench/DODParallelBench.cpp
// PrismLabRenderDODParallelBench: what a jobs::JobSystem ParallelFor gives the DOD frame preparation of the renderer.
//
// Usage: PrismLabRenderDODParallelBench [--repeat N] [--instances N]
// Best of N runs (default 5), 100k instances by default, the stress scene of Docs/Benchmarks/Render.md (StressScene.h, camera
// at frame 0, forward pass).
// Free functions over the public tables of RenderTables.h and Cull.h; the only class used is jobs::JobSystem.
//
// This bench compares the serial library steps with the parallel cull, item and sort systems and a parallel table fill.
// It checks the resulting rows, keys, sorted order and table columns and times both paths. What each variant costs:
//   cull         Two phases. Every chunk compacts its own visible rows (branch-free, into its own slice). Then the chunk counts
//                are prefix-summed (serial, at most a few dozen numbers) and a second ParallelFor moves each slice to its
//                final place, so the output keeps the library's row order.
//   items        One independent key per visible row: a plain ParallelFor map.
//   sort         Parallel LSD radix sort: per-chunk histograms (parallel), a prefix sum over chunk x digit per pass (serial:
//                2048 digits x chunks), a stable scatter per chunk (parallel). The serial prefix sum and the scattered writes
//                are the limit.
//   stream       The run-length encoding is a serial scan over the sorted keys (17 microseconds at 100k). It is only timed, not
//                parallelized: a ParallelFor call alone costs about as much (see "empty ParallelFor" below).
//   table build  The library's AddInstance loop (a push_back per column per row) against a resize and a ParallelFor fill of the
//                same rows.
// Run with nothing else running. Not a CTest test; build it in Release.

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <vector>

#include "Jobs/JobSystem.h"
#include "Render/Cull.h"
#include "Render/RenderSystems.h"
#include "Render/RenderTables.h"
#include "Render/StressScene.h"

namespace
{
	constexpr u32 DEFAULT_INSTANCE_COUNT = 100000;
	constexpr u32 DEFAULT_REPEAT = 5;
	constexpr u32 WORKER_COUNTS[] = { 0, 2, 4, 8, 16 };
	// flat loops: the render library's own chunking, so the bench measures what the renderer runs
	constexpr u32 CHUNKS_PER_THREAD = render::CULL_CHUNKS_PER_THREAD;
	constexpr u32 MINIMUM_ITEMS_PER_JOB = render::CULL_MINIMUM_ITEMS_PER_JOB;
	constexpr f32 STRESS_ASPECT = 960.0f / 540.0f;

	using Clock = std::chrono::steady_clock;

	f64 MillisecondsSince(Clock::time_point start)
	{
		return std::chrono::duration<f64, std::milli>(Clock::now() - start).count();
	}

	u32 ChooseMinimumItemsPerJob(u32 count, u32 threadCount)
	{
		const u32 chunks = threadCount * CHUNKS_PER_THREAD;

		return std::max(MINIMUM_ITEMS_PER_JOB, (count + chunks - 1) / chunks);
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
		std::fprintf(stderr, "PrismLabRenderDODParallelBench: WRONG RESULT in %s\n", what);
		std::exit(1);
	}

	// ------------------------------------------------------------------------------------------------ library systems
	// The parallel cull, key build and radix sort are library code (Source/Render/RenderSystems.h); the bench times them.
	void CullParallel(
		jobs::JobSystem& jobSystem,
		const render::InstanceTable& table,
		const render::CullView& view,
		render::FrameScratch& scratch,
		std::vector<u32>& visibleRows
	)
	{
		render::CullSystem({ .m_Jobs = &jobSystem }, table, view, scratch, visibleRows);
	}

	void BuildDrawItemsParallel(
		jobs::JobSystem& jobSystem,
		const render::InstanceTable& table,
		const render::MaterialTable& materials,
		const render::CullView& view,
		const std::vector<u32>& visibleRows,
		std::vector<render::DrawItem>& items
	)
	{
		render::DrawItemSystem({ .m_Jobs = &jobSystem }, table, materials, view, visibleRows, items);
	}

	// The ping-pong buffer is scratch.m_SortScratch.
	void SortDrawItemsParallel(jobs::JobSystem& jobSystem, std::vector<render::DrawItem>& items, render::FrameScratch& scratch)
	{
		render::SortSystem({ .m_Jobs = &jobSystem }, items, scratch);
	}

	// ------------------------------------------------------------------------------------------------ table build
	// The same rows AddInstance would write for the stress instances, filled by chunks into a table resized once.
	void FillTableParallel(jobs::JobSystem& jobSystem, const render::StressScene& scene, render::InstanceTable& table)
	{
		const u32 count = static_cast<u32>(scene.m_SourceInstances.size());
		table.m_BoundsX.resize(count);
		table.m_BoundsY.resize(count);
		table.m_BoundsZ.resize(count);
		table.m_BoundsRadius.resize(count);
		table.m_PassMask.resize(count);
		table.m_WorldFromLocal.resize(count);
		table.m_Mesh.resize(count);
		table.m_MeshGeneration.resize(count);
		table.m_Material.resize(count);
		jobs::ParallelFor
		(
			jobSystem,
			"render.table.fill",
			count,
			ChooseMinimumItemsPerJob(count, jobs::ThreadCount(jobSystem)),
			[&](u32 begin, u32 end, u32)
			{
				for (u32 row = begin; row < end; ++row)
				{
					const render::StressInstance& source = scene.m_SourceInstances[row];
					const render::MeshHandle mesh = scene.m_Shapes[source.m_Shape];
					const core::Sphere bounds = core::TransformSphere
					(
						scene.m_Meshes.m_Pool.m_Items[mesh.m_Index].m_BoundingSphere,
						source.m_WorldFromLocal
					);

					table.m_BoundsX[row] = bounds.m_Center.x;
					table.m_BoundsY[row] = bounds.m_Center.y;
					table.m_BoundsZ[row] = bounds.m_Center.z;
					table.m_BoundsRadius[row] = bounds.m_Radius;
					table.m_WorldFromLocal[row] = source.m_WorldFromLocal;
					table.m_PassMask[row] = render::PassBit(render::PassType::FORWARD);
					table.m_Mesh[row] = mesh.m_Index;
					table.m_MeshGeneration[row] = mesh.m_Generation;
					table.m_Material[row] = scene.m_MaterialHandles[source.m_Material].m_Index;
				}
			}
		);

		// Every block changed at the table's current version: one store per block, set serially after the parallel fill.
		const u32 blockCount = (count + render::DIRTY_BLOCK_ROWS - 1) / render::DIRTY_BLOCK_ROWS;
		table.m_DirtyRows.m_BlockVersions.assign(blockCount, table.m_DirtyRows.m_Version);
	}

	bool SameColumns(const render::InstanceTable& a, const render::InstanceTable& b)
	{
		return a.m_BoundsX == b.m_BoundsX && a.m_BoundsY == b.m_BoundsY && a.m_BoundsZ == b.m_BoundsZ &&
			a.m_BoundsRadius == b.m_BoundsRadius && a.m_PassMask == b.m_PassMask && a.m_Mesh == b.m_Mesh &&
			a.m_MeshGeneration == b.m_MeshGeneration && a.m_Material == b.m_Material && a.m_FreeRows == b.m_FreeRows &&
			a.m_DirtyRows.m_BlockVersions == b.m_DirtyRows.m_BlockVersions && // the stamps, not only how many
			a.m_DirtyRows.m_Version == b.m_DirtyRows.m_Version &&
			std::memcmp
			(
				a.m_WorldFromLocal.data(),
				b.m_WorldFromLocal.data(),
				a.m_WorldFromLocal.size() * sizeof(core::Affine)
			) == 0;
	}

	// A whole number from 1 up to the largest u32 (no sign, no trailing text). False for anything else, which
	// leaves `count`.
	bool ParseCount(const char* text, u32& count)
	{
		char* end = nullptr;
		const unsigned long long number = std::strtoull(text, &end, 10);
		const bool isNumber = end != text && *end == '\0' && text[0] != '-';

		if (!isNumber || number == 0 || number > std::numeric_limits<u32>::max())
		{
			return false;
		}

		count = static_cast<u32>(number);

		return true;
	}

	bool SameItems(const std::vector<render::DrawItem>& a, const std::vector<render::DrawItem>& b)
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

	void BuildTableSerial(const render::StressScene& scene, render::InstanceTable& table)
	{
		table = {};
		table.m_BoundsX.reserve(scene.m_SourceInstances.size());

		for (const render::StressInstance& source : scene.m_SourceInstances)
		{
			render::AddInstance
			(
				table,
				scene.m_Meshes,
				{
					.m_Mesh = scene.m_Shapes[source.m_Shape],
					.m_Material = scene.m_MaterialHandles[source.m_Material],
					.m_WorldFromLocal = source.m_WorldFromLocal,
				}
			);
		}
	}
} // namespace

int main(int argc, char** argv)
{
	u32 repeat = DEFAULT_REPEAT;
	u32 instanceCount = DEFAULT_INSTANCE_COUNT;

	// a bad value or an unknown option is a usage error, not a silent default; every option takes one value
	for (int i = 1; i < argc; i += 2)
	{
		const bool isRepeat = std::strcmp(argv[i], "--repeat") == 0;
		const bool isInstances = std::strcmp(argv[i], "--instances") == 0;
		const bool hasValue = (isRepeat || isInstances) && i + 1 < argc;

		if (!hasValue || !ParseCount(argv[i + 1], isRepeat ? repeat : instanceCount))
		{
			std::fprintf(stderr, "usage: PrismLabRenderDODParallelBench [--repeat N] [--instances N] (N is 1 or more)\n");

			return 2;
		}
	}

	render::StressDesc desc;
	desc.m_InstanceCount = instanceCount;
	render::StressScene scene;
	render::CreateStressScene(scene, desc, STRESS_ASPECT);
	const render::StressCameraState camera =
		render::MakeStressCamera(desc.m_InstanceCount, desc.m_Spacing, STRESS_ASPECT, 0.0f);

	const render::CullView view =
		render::MakeCullView(camera.m_ViewProjection, camera.m_Position, camera.m_FarDistance, render::PassType::FORWARD);

	const auto none = []()
	{
	};

	// ---- serial library steps ----
	std::vector<u32> referenceRows;
	std::vector<render::DrawItem> pristineItems;
	std::vector<render::DrawItem> referenceSorted;
	std::vector<render::DrawItem> items;
	std::vector<render::DrawItem> scratchItems;
	std::vector<u32> histogram;
	render::DrawList stream;
	render::InstanceTable builtTable;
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
			render::CullInstances(scene.m_Instances, view, referenceRows);
		}
	);

	const f64 itemsSerialMs = BestOf
	(
		repeat,
		none,
		[&]()
		{
			render::BuildDrawItems(scene.m_Instances, scene.m_Materials, view, referenceRows, pristineItems);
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
			render::SortDrawItems(items, scratchItems, histogram);
		}
	);

	referenceSorted = items;
	const f64 streamSerialMs = BestOf
	(
		repeat,
		none,
		[&]()
		{
			render::BuildDrawStream(referenceSorted, stream);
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
				jobs::ParallelFor
				(
					jobSystem,
					"render.empty",
					jobs::ThreadCount(jobSystem),
					1,
					[](u32, u32, u32)
					{
					}
				);
			}
		);

		render::FrameScratch cullScratch;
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

		std::vector<render::DrawItem> parallelItems;
		const f64 itemsMs = BestOf
		(
			repeat,
			none,
			[&]()
			{
				BuildDrawItemsParallel(jobSystem, scene.m_Instances, scene.m_Materials, view, referenceRows, parallelItems);
			}
		);

		if (!SameItems(parallelItems, pristineItems))
		{
			Fail("parallel items");
		}

		render::FrameScratch sortScratch;
		const f64 sortMs = BestOf
		(
			repeat,
			[&]()
			{
				items = pristineItems;
			},
			[&]()
			{
				SortDrawItemsParallel(jobSystem, items, sortScratch);
			}
		);

		if (!SameItems(items, referenceSorted))
		{
			Fail("parallel sort");
		}

		// The whole frame: parallel cull, items and sort; the stream stays the library's serial function.
		render::DrawList parallelStream;
		const f64 frameMs = BestOf
		(
			repeat,
			none,
			[&]()
			{
				CullParallel(jobSystem, scene.m_Instances, view, cullScratch, rows);
				BuildDrawItemsParallel(jobSystem, scene.m_Instances, scene.m_Materials, view, rows, items);

				SortDrawItemsParallel(jobSystem, items, sortScratch);
				render::BuildDrawStream(items, parallelStream);
			}
		);

		if (parallelStream.m_Words != stream.m_Words ||
			parallelStream.m_InstanceRows != stream.m_InstanceRows)
		{
			Fail("parallel frame stream");
		}

		render::InstanceTable filled;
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

	render::DestroyStressScene(scene);

	return 0;
}
