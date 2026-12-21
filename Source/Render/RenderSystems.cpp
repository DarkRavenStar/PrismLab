// Source/Render/RenderSystems.cpp
// The render systems: parallel cull, key build and radix sort.
// See RenderSystems.h for the contract.

#include "RenderSystems.h"

#include <algorithm>
#include <cstring>
#include <utility>

#include "Profile/Profile.h"

namespace
{

	u32 ChooseMinimumItemsPerJob(u32 count, u32 threadCount, u32 minimumItemsPerJobFloor, u32 chunksPerThread)
	{
		const u32 chunks = std::max(1u, threadCount) * chunksPerThread;

		return std::max(minimumItemsPerJobFloor, (count + chunks - 1) / chunks);
	}

	// Phase 1 of the cull for rows [begin, end): core::CullSpheres (SIMD, the same test as the serial CullInstances),
	// writing the kept rows to slices[begin + k]. Returns k.
	u32 CullChunk(const render::InstanceTable& table, const render::CullView& view, u32 begin, u32 end, u32* slices)
	{
		// CullSpheres numbers the rows from the start of the arrays it is given, so it gets the columns offset to `begin`
		// and the rows are shifted back to table rows afterwards. It writes only inside the chunk's own slice (it needs
		// room for end - begin entries), so chunks do not touch each other's output.
		u32* slice = slices + begin;
		const u32 kept = core::CullSpheres
		(
			view.m_Frustum,
			table.m_BoundsX.data() + begin,
			table.m_BoundsY.data() + begin,
			table.m_BoundsZ.data() + begin,
			table.m_BoundsRadius.data() + begin,
			table.m_PassMask.data() + begin,
			render::PassBit(view.m_Pass),
			end - begin,
			slice
		);

		for (u32 k = 0; k < kept; ++k)
		{
			slice[k] += begin;
		}

		return kept;
	}

	u32 DigitOf(u64 key, u32 pass)
	{
		return static_cast<u32>((key >> (pass * render::SORT_BITS_PER_PASS)) & (render::SORT_DIGIT_COUNT - 1));
	}
} // namespace

namespace render
{
	u32 CullMinimumItemsPerJob(u32 count, u32 threadCount)
	{
		const u32 rows = ChooseMinimumItemsPerJob(count, threadCount, CULL_MINIMUM_ITEMS_PER_JOB, CULL_CHUNKS_PER_THREAD);

		// Whole SIMD steps: every chunk then starts where the serial CullSpheres call starts a step, so a row goes through
		// the vector lanes or the scalar tail in both alike (they may round differently where multiply-add is fused).
		return (rows + core::simd::STREAM_WIDTH - 1) / core::simd::STREAM_WIDTH * core::simd::STREAM_WIDTH;
	}

	void CullSystem(
		const RenderContext& context,
		const render::InstanceTable& table,
		const render::CullView& view,
		FrameScratch& scratch,
		std::vector<u32>& visibleRows
	)
	{
		PROFILE_ZONE("render::CullSystem");
		const u32 count = InstanceRowCount(table);

		if (count == 0)
		{
			visibleRows.clear();

			return;
		}

		jobs::JobSystem* jobs = context.m_Jobs;
		const u32 minimumItemsPerJob = CullMinimumItemsPerJob(count, (jobs != nullptr ? jobs::ThreadCount(*jobs) : 1u));
		const u32 chunkCount = (count + minimumItemsPerJob - 1) / minimumItemsPerJob;
		scratch.m_CullSlices.resize(count);
		scratch.m_CullCounts.assign(static_cast<size_t>(chunkCount) * render::CULL_COUNTER_STRIDE, 0);
		scratch.m_CullOffsets.assign(static_cast<size_t>(chunkCount) + 1, 0);
		u32* slices = scratch.m_CullSlices.data();
		u32* counts = scratch.m_CullCounts.data();
		jobs::ParallelFor
		(
			jobs,
			"render.cull",
			count,
			minimumItemsPerJob,
			[&](u32 begin, u32 end, u32 chunk)
			{
				counts[chunk * render::CULL_COUNTER_STRIDE] = CullChunk(table, view, begin, end, slices);
			}
		);

		u32 total = 0;

		for (u32 chunk = 0; chunk < chunkCount; ++chunk)
		{
			scratch.m_CullOffsets[chunk] = total; // serial prefix over at most a few dozen numbers
			total += counts[chunk * render::CULL_COUNTER_STRIDE];
		}

		visibleRows.resize(total);
		u32* out = visibleRows.data();
		const u32* offsets = scratch.m_CullOffsets.data();
		jobs::ParallelFor
		(
			jobs,
			"render.cull.gather",
			chunkCount,
			1,
			[&](u32 beginChunk, u32 endChunk, u32)
			{
				for (u32 chunk = beginChunk; chunk < endChunk; ++chunk)
				{
					std::memcpy
					(
						out + offsets[chunk],
						slices + chunk * minimumItemsPerJob,
						counts[chunk * render::CULL_COUNTER_STRIDE] * sizeof(u32)
					);
				}
			}
		);
	}

	void DrawItemSystem(
		const RenderContext& context,
		const render::InstanceTable& table,
		const MaterialTable& materials,
		const render::CullView& view,
		const std::vector<u32>& visibleRows,
		std::vector<DrawItem>& items
	)
	{
		PROFILE_ZONE("render::DrawItemSystem");
		jobs::JobSystem* jobs = context.m_Jobs;
		const u32 count = static_cast<u32>(visibleRows.size());
		items.resize(count);
		const f32 inverseFar = render::InverseFarDistance(view.m_FarDistance);
		const u32 pass = static_cast<u32>(view.m_Pass);
		jobs::ParallelFor
		(
			jobs,
			"render.items",
			count,
			ChooseMinimumItemsPerJob
			(
				count,
				(jobs != nullptr ? jobs::ThreadCount(*jobs) : 1u),
				ITEM_MINIMUM_ITEMS_PER_JOB,
				ITEM_CHUNKS_PER_THREAD
			),
			[&](u32 begin, u32 end, u32)
			{
				for (u32 i = begin; i < end; ++i)
				{
					items[i] = render::MakeDrawItem(table, materials, view, pass, inverseFar, visibleRows[i]);
				}
			}
		);
	}

	// u32 counts of every pass's digits for one chunk
	static constexpr u32 CHUNK_HISTOGRAM_SIZE = SORT_PASS_COUNT * render::SORT_DIGIT_COUNT;

	// Parallel: the histograms of every pass for every chunk in one scan.
	static void CountAllPassHistograms(
		jobs::JobSystem* jobs,
		const std::vector<DrawItem>& items,
		u32 itemCount,
		u32 minimumItemsPerJob,
		std::vector<u32>& histograms
	)
	{
		jobs::ParallelFor
		(
			jobs,
			"render.sort.histogram",
			itemCount,
			minimumItemsPerJob,
			[&](u32 begin, u32 end, u32 chunk)
			{
				u32* histogram = &histograms[static_cast<size_t>(chunk) * CHUNK_HISTOGRAM_SIZE];

				for (u32 i = begin; i < end; ++i)
				{
					const u64 key = items[i].m_Key;

					for (u32 pass = 0; pass < SORT_PASS_COUNT; ++pass)
					{
						++histogram[pass * render::SORT_DIGIT_COUNT + DigitOf(key, pass)];
					}
				}
			}
		);
	}

	// One pass's per-chunk digit counts, counted again over `from` in its current order (parallel).
	static void RecountPassHistogram(
		jobs::JobSystem* jobs,
		const std::vector<DrawItem>& from,
		u32 itemCount,
		u32 minimumItemsPerJob,
		u32 chunkCount,
		u32 pass,
		std::vector<u32>& histograms
	)
	{
		for (u32 chunk = 0; chunk < chunkCount; ++chunk)
		{
			std::memset
			(
				&histograms[static_cast<size_t>(chunk) * CHUNK_HISTOGRAM_SIZE + pass * render::SORT_DIGIT_COUNT],
				0,
				render::SORT_DIGIT_COUNT * sizeof(u32)
			);
		}

		jobs::ParallelFor
		(
			jobs,
			"render.sort.histogram.pass",
			itemCount,
			minimumItemsPerJob,
			[&](u32 begin, u32 end, u32 chunk)
			{
				u32* histogram =
					&histograms[static_cast<size_t>(chunk) * CHUNK_HISTOGRAM_SIZE + pass * render::SORT_DIGIT_COUNT];

				for (u32 i = begin; i < end; ++i)
				{
					++histogram[DigitOf(from[i].m_Key, pass)];
				}
			}
		);
	}

	// BuildPassOffsets keeps one count per digit on the stack. Fibers have 256 KB of stack (DEFAULT_FIBER_STACK_SIZE in
	// Jobs/JobSystem.h), so the row stays small: past this limit it moves into FrameScratch.
	static constexpr u32 SORT_DIGIT_ROW_STACK_LIMIT_BYTES = 16 * 1024;
	static_assert(sizeof(u32) * render::SORT_DIGIT_COUNT <= SORT_DIGIT_ROW_STACK_LIMIT_BYTES);

	// Serial prefix over digit x chunk: the part that does not shrink with more workers. The offset of (digit, chunk) is the
	// count of every lower digit plus the count of this digit in the earlier chunks. Chunk is the outer loop, so every read
	// walks one chunk's row of digit counts front to back (the histogram of a chunk is SORT_PASS_COUNT rows of
	// SORT_DIGIT_COUNT counts); the digit-outer order read one count per chunk at a stride of a whole chunk histogram, a cache
	// line each, and the serial part grew with the chunk count.
	static void BuildPassOffsets(const std::vector<u32>& histograms, u32 chunkCount, u32 pass, std::vector<u32>& offsets)
	{
		u32 digitStart[render::SORT_DIGIT_COUNT] = {};

		for (u32 chunk = 0; chunk < chunkCount; ++chunk)
		{
			const u32* counts =
				&histograms[static_cast<size_t>(chunk) * CHUNK_HISTOGRAM_SIZE + pass * render::SORT_DIGIT_COUNT];

			for (u32 digit = 0; digit < render::SORT_DIGIT_COUNT; ++digit)
			{
				digitStart[digit] += counts[digit]; // the total of the digit over all chunks
			}
		}

		u32 running = 0;

		for (u32 digit = 0; digit < render::SORT_DIGIT_COUNT; ++digit)
		{
			const u32 total = digitStart[digit];
			digitStart[digit] = running; // now where the digit's first chunk starts
			running += total;
		}

		for (u32 chunk = 0; chunk < chunkCount; ++chunk)
		{
			const u32* counts =
				&histograms[static_cast<size_t>(chunk) * CHUNK_HISTOGRAM_SIZE + pass * render::SORT_DIGIT_COUNT];
			u32* chunkOffsets = &offsets[static_cast<size_t>(chunk) * render::SORT_DIGIT_COUNT];

			for (u32 digit = 0; digit < render::SORT_DIGIT_COUNT; ++digit)
			{
				chunkOffsets[digit] = digitStart[digit];
				digitStart[digit] += counts[digit];
			}
		}
	}

	// Parallel stable scatter of `source` into `target` by one digit.
	static void ScatterPass(
		jobs::JobSystem* jobs,
		const std::vector<DrawItem>& source,
		std::vector<DrawItem>& target,
		u32 itemCount,
		u32 minimumItemsPerJob,
		u32 pass,
		std::vector<u32>& offsets
	)
	{
		jobs::ParallelFor
		(
			jobs,
			"render.sort.scatter",
			itemCount,
			minimumItemsPerJob,
			[&](u32 begin, u32 end, u32 chunk)
			{
				u32* chunkOffsets = &offsets[static_cast<size_t>(chunk) * render::SORT_DIGIT_COUNT];

				for (u32 i = begin; i < end; ++i)
				{
					target[chunkOffsets[DigitOf(source[i].m_Key, pass)]++] = source[i];
				}
			}
		);
	}

	void SortSystem(const RenderContext& context, std::vector<DrawItem>& items, FrameScratch& scratch)
	{
		PROFILE_ZONE("render::SortSystem");
		const u32 itemCount = static_cast<u32>(items.size());

		if (itemCount < 2)
		{
			return;
		}

		jobs::JobSystem* jobs = context.m_Jobs;
		std::vector<DrawItem>& scratchItems = scratch.m_SortScratch;
		scratchItems.resize(itemCount);
		const u32 chunkTarget = std::clamp
		(
			(jobs != nullptr ? jobs::ThreadCount(*jobs) : 1u),
			1u,
			std::min(SORT_MAX_CHUNKS, std::max(1u, itemCount / SORT_MINIMUM_CHUNK_ITEMS))
		);

		const u32 minimumItemsPerJob = (itemCount + chunkTarget - 1) / chunkTarget;
		const u32 chunkCount = (itemCount + minimumItemsPerJob - 1) / minimumItemsPerJob;
		scratch.m_SortHistograms.assign(static_cast<size_t>(chunkCount) * CHUNK_HISTOGRAM_SIZE, 0);
		scratch.m_SortOffsets.resize(static_cast<size_t>(chunkCount) * render::SORT_DIGIT_COUNT);
		std::vector<u32>& histograms = scratch.m_SortHistograms;
		std::vector<u32>& offsets = scratch.m_SortOffsets;
		std::vector<DrawItem>* from = &items;
		std::vector<DrawItem>* to = &scratchItems;
		CountAllPassHistograms(jobs, items, itemCount, minimumItemsPerJob, histograms);

		// Until a scatter has run, `from` holds the items in the order of the first scan, so its per-chunk counts still fit.
		bool hasMovedItems = false;

		for (u32 pass = 0; pass < SORT_PASS_COUNT; ++pass)
		{
			const u32 firstDigit = DigitOf((*from)[0].m_Key, pass);
			u32 firstDigitTotal = 0;

			for (u32 chunk = 0; chunk < chunkCount; ++chunk)
			{
				firstDigitTotal += histograms
					[static_cast<size_t>(chunk) * CHUNK_HISTOGRAM_SIZE + pass * render::SORT_DIGIT_COUNT + firstDigit];
			}

			if (firstDigitTotal == itemCount)
			{
				continue; // every key has the same digit here
			}

			if (hasMovedItems)
			{
				// A scatter changed which keys each chunk of `from` holds, so this pass's per-chunk histogram is counted
				// again on the current order (parallel, one digit only).
				RecountPassHistogram(jobs, *from, itemCount, minimumItemsPerJob, chunkCount, pass, histograms);
			}

			BuildPassOffsets(histograms, chunkCount, pass, offsets);
			ScatterPass(jobs, *from, *to, itemCount, minimumItemsPerJob, pass, offsets);
			std::swap(from, to);
			hasMovedItems = true;
		}

		if (from != &items)
		{
			items.swap(scratchItems);
		}
	}

	void PrepareDrawStreamSystem(
		const RenderContext& context,
		const render::InstanceTable& table,
		const MaterialTable& materials,
		const render::CullView& view,
		FrameScratch& scratch,
		DrawList& stream,
		FrameStats& stats
	)
	{
		PROFILE_ZONE("render::PrepareDrawStreamSystem");
		const f64 t0 = GetTimeInSeconds();
		CullSystem(context, table, view, scratch, scratch.m_VisibleRows);
		const f64 t1 = GetTimeInSeconds();
		DrawItemSystem(context, table, materials, view, scratch.m_VisibleRows, scratch.m_Items);
		SortSystem(context, scratch.m_Items, scratch);
		const f64 t2 = GetTimeInSeconds();
		BuildDrawStream(scratch.m_Items, stream);
		const f64 t3 = GetTimeInSeconds();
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
} // namespace render
