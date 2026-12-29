// Source/Editor/Tests/MemorySoakTests.cpp
// A memory soak: 10,000 frames of graph edits and the per-frame view build, all through one AllocationTracker.
//
// The load:
//   - The edits are add, move, wrap in a frame, undo and redo.
//   - A document is closed and a new one opened every 500 frames, as a person does.
//   - The undo tree of an open document keeps every branch by design (bounded by its byte limit).
//   - So its arrays grow slowly while it is open.
//
// What must hold:
//   - After a warm-up the number of live blocks inside a document stays exactly flat.
//   - A block leaked per frame would add hundreds.
//   - Closing a document returns every tracked byte (no leaked block, no broken guard).
//
// Whole process:
//   - The process-wide heap stays within its caching tolerance across the remaining documents.
//   - That last check catches leaks in UndoHistory and other plain allocations.
//
// Runs in about a second.

#include <cstddef>
#include <vector>

#if defined(PRISMLAB_SANITIZE_BUILD) || defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
#define PRISMLAB_MEMORY_SOAK_HAS_SANITIZER 1
#elif defined(__has_feature)
#if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer) || __has_feature(memory_sanitizer)
#define PRISMLAB_MEMORY_SOAK_HAS_SANITIZER 1
#endif
#endif

#if !defined(PRISMLAB_MEMORY_SOAK_HAS_SANITIZER)
#if defined(_MSC_VER) && defined(_DEBUG)
#include <crtdbg.h>
#elif defined(_WIN32)
#include <malloc.h>
#elif defined(__GLIBC__) && (__GLIBC__ > 2 || (__GLIBC__ == 2 && __GLIBC_MINOR__ >= 33))
#include <malloc.h>
#elif defined(__APPLE__)
#include <malloc/malloc.h>
#endif
#endif

#include "doctest/doctest.h"

#include "Core/TrackingAllocator.h"
#include "Editor/GraphDocument.h"
#include "UI/Canvas.h"
#include "Undo/UndoHistory.h"

namespace
{
	constexpr u32 SOAK_FRAME_COUNT = 10000;
	// A document is closed and a new one opened after this many frames.
	constexpr u32 SOAK_FRAMES_PER_DOCUMENT = 500;
	// frames before the live blocks are counted: the pools and vectors have grown to what one frame needs
	constexpr u32 SOAK_WARMUP_FRAMES = 100;
	constexpr u32 NODE_TYPE = 0;
	constexpr f32 NODE_SPACING = 40.0f;
	// bytes of guard before and after every block; the guards are scanned while the blocks are live
	constexpr u32 SOAK_GUARD_BYTES = 16;
	// frames between two guard scans of the live blocks
	constexpr u32 SOAK_GUARD_CHECK_INTERVAL = 50;
	// Allowed net growth of the process-wide heap across the documents after the first warm-up document closes.
	// Absorbs allocator caching (glibc tcache across 64 bins is ~236 KiB worst-case; Windows LFH subsegments are 16-64 KiB)
	// while failing a small per-frame leak (~28 bytes/frame over 9,500 frames) or any leaked undo history.
	constexpr u64 PROCESS_HEAP_GROWTH_TOLERANCE_BYTES = 256ull * 1024ull;
	// Plain-heap allocation above the tolerance so the companion test proves SampleProcessHeap detects it.
	constexpr u64 INTENTIONAL_VECTOR_LEAK_BYTES = PROCESS_HEAP_GROWTH_TOLERANCE_BYTES + 128ull * 1024ull;
	constexpr u8 INTENTIONAL_LEAK_FILL_BYTE = 90u;

	struct ProcessHeapSample
	{
		const char* m_UnavailableReason = nullptr;
		u64 m_LiveBytes = 0;
		bool m_IsAvailable = false;
	};

	// Live bytes currently held by the process-wide C/C++ heap (covers UndoHistory's std::vectors and any other ordinary
	// allocation outside the document's AllocationTracker). Skipped under sanitizers, which replace the allocator with their
	// own quarantine, and on platforms without a lightweight heap-stats query.
	ProcessHeapSample SampleProcessHeap()
	{
#if defined(PRISMLAB_MEMORY_SOAK_HAS_SANITIZER)
		return { .m_UnavailableReason = "sanitizer build" };
#elif defined(_MSC_VER) && defined(_DEBUG)
		_CrtMemState state{};
		_CrtMemCheckpoint(&state);

		return { .m_LiveBytes = static_cast<u64>(state.lSizes[_NORMAL_BLOCK]), .m_IsAvailable = true };
#elif defined(_WIN32)
		_HEAPINFO entry{};
		u64 liveBytes = 0;
		i32 status = _heapwalk(&entry);

		while (status == _HEAPOK)
		{
			if (entry._useflag == _USEDENTRY)
			{
				liveBytes += static_cast<u64>(entry._size);
			}

			status = _heapwalk(&entry);
		}

		if (status != _HEAPEND && status != _HEAPEMPTY)
		{
			return { .m_UnavailableReason = "_heapwalk did not finish cleanly" };
		}

		return { .m_LiveBytes = liveBytes, .m_IsAvailable = true };
#elif defined(__GLIBC__) && (__GLIBC__ > 2 || (__GLIBC__ == 2 && __GLIBC_MINOR__ >= 33))
		const struct mallinfo2 info = mallinfo2();
		const u64 liveBytes = static_cast<u64>(info.uordblks) + static_cast<u64>(info.hblkhd);

		return { .m_LiveBytes = liveBytes, .m_IsAvailable = true };
#elif defined(__APPLE__)
		malloc_statistics_t stats{};
		malloc_zone_statistics(nullptr, &stats);

		return { .m_LiveBytes = static_cast<u64>(stats.size_in_use), .m_IsAvailable = true };
#else
		return { .m_UnavailableReason = "no process heap stats API on this platform" };
#endif
	}

#ifdef PRISMLAB_MEMORY_SOAK_HAS_SANITIZER
#undef PRISMLAB_MEMORY_SOAK_HAS_SANITIZER
#endif

	u64 HeapGrowthBytes(u64 beforeBytes, u64 afterBytes)
	{
		return afterBytes > beforeBytes ? afterBytes - beforeBytes : 0;
	}

	// One frame of editing: every edit is undone before the frame ends, so a frame leaves the document as it found it.
	void EditFrame(editor::GraphDocument& document, u32 frame)
	{
		const f32 x = static_cast<f32>(frame % 16) * NODE_SPACING;
		const u32 first = document.AddNode(NODE_TYPE, { .x = x, .y = 0.0f });
		const u32 second = document.AddNode(NODE_TYPE, { .x = x, .y = NODE_SPACING });
		REQUIRE(first != ui::INVALID_INDEX);
		REQUIRE(second != ui::INVALID_INDEX);
		document.MoveSelection(std::vector<u32>{ first, second }, std::vector<u32>{}, { .x = 3.0f, .y = 2.0f });

		document.EndCoalescing();
		CHECK(!document.View().m_Nodes.empty());

		if (frame % 4 == 0)
		{
			ui::SelectionBitset selected;
			selected.Resize(second + 1);
			selected.Set(first);
			selected.Set(second);
			document.WrapInFrame(selected, "soak");
		}

		while (document.CanUndo())
		{
			REQUIRE(document.Undo());
		}

		// the per-frame view build, as the canvas does it each frame
		MARK_UNUSED(document.View());

		if (frame % 2 == 0 && document.CanRedo())
		{
			REQUIRE(document.Redo());
			REQUIRE(document.Undo());
		}
	}
} // namespace

TEST_CASE("MemorySoakTenThousandEditFramesLeaveNoBlockBehind")
{
	core::AllocationTracker tracker
	{
		.m_Parent = core::HeapAllocator(),
		.m_Name = "soak",
		.m_GuardSize = SOAK_GUARD_BYTES,
	};

	u32 totalFrames = 0;
	u32 closedDocuments = 0;
	ProcessHeapSample baselineHeap;

	while (totalFrames < SOAK_FRAME_COUNT)
	{
		{
			editor::GraphDocument document("soak", nullptr, nullptr, core::TrackingAllocator(tracker));

			core::AllocationStats afterWarmup;

			for (u32 frame = 0; frame < SOAK_FRAMES_PER_DOCUMENT; ++frame, ++totalFrames)
			{
				EditFrame(document, frame);

				if (frame % SOAK_GUARD_CHECK_INTERVAL == 0)
				{
					CHECK(core::CheckGuards(tracker) == 0);
				}

				if (frame + 1 == SOAK_WARMUP_FRAMES)
				{
					afterWarmup = core::GetAllocationStats(tracker);
				}
			}

			const core::AllocationStats end = core::GetAllocationStats(tracker);
			CHECK(end.m_AllocationCount != 0); // the soak really went through the tracker
			CHECK(end.m_LiveCount == afterWarmup.m_LiveCount);
			CHECK(core::CheckGuards(tracker) == 0);

			// the undo tree stays inside its limits: no unbounded growth of steps or payload bytes
			const undo::UndoHistory* history = document.History();
			REQUIRE(history != nullptr);
			CHECK(undo::StepCount(*history) <= undo::DEFAULT_STEP_LIMIT + 1);
			CHECK(history->m_Bytes.size() <= undo::DEFAULT_BYTE_LIMIT);
		}

		// closing the document returns every byte
		CHECK(core::GetAllocationStats(tracker).m_LiveBytes == 0);
		CHECK(core::ReportLeaks(tracker) == 0);
		++closedDocuments;

		// Sample the process heap once the first document has warmed one-time statics and allocator caches.
		if (closedDocuments == 1)
		{
			baselineHeap = SampleProcessHeap();
		}
	}

	CHECK(totalFrames == SOAK_FRAME_COUNT);
	CHECK(core::CheckGuards(tracker) == 0);
	CHECK(core::GetAllocationStats(tracker).m_GuardFailureCount == 0);

	if (baselineHeap.m_IsAvailable)
	{
		const ProcessHeapSample endHeap = SampleProcessHeap();
		REQUIRE(endHeap.m_IsAvailable);
		const u64 growthBytes = HeapGrowthBytes(baselineHeap.m_LiveBytes, endHeap.m_LiveBytes);
		CHECK_MESSAGE
		(
			growthBytes <= PROCESS_HEAP_GROWTH_TOLERANCE_BYTES,
			"process heap grew by " << growthBytes << " bytes across " << (closedDocuments - 1) << " documents (limit "
									<< PROCESS_HEAP_GROWTH_TOLERANCE_BYTES << " bytes)"
		);
	}
	else
	{
		MESSAGE
		(
			"MemorySoakTenThousandEditFramesLeaveNoBlockBehind: process heap check skipped (",
			baselineHeap.m_UnavailableReason,
			")"
		);
	}
}

TEST_CASE("MemorySoakTrackerSeesAnIntentionalLeak")
{
	core::AllocationTracker tracker
	{
		.m_Parent = core::HeapAllocator(),
		.m_Name = "leak",
		.m_GuardSize = SOAK_GUARD_BYTES,
	};

	const core::Allocator allocator = core::TrackingAllocator(tracker);
	void* leaked = core::Allocate(allocator, 64, alignof(u64));
	REQUIRE(leaked != nullptr);

	CHECK(core::GetAllocationStats(tracker).m_LiveBytes > 0);
	CHECK(core::ReportLeaks(tracker, false) == 1);

	core::Free(allocator, leaked, 64, alignof(u64));
	CHECK(core::GetAllocationStats(tracker).m_LiveBytes == 0);
}

TEST_CASE("MemorySoakProcessHeapSeesAnIntentionalVectorLeak")
{
	const ProcessHeapSample before = SampleProcessHeap();

	if (!before.m_IsAvailable)
	{
		MESSAGE("MemorySoakProcessHeapSeesAnIntentionalVectorLeak: skipped (", before.m_UnavailableReason, ")");

		return;
	}

	{
		std::vector<u8> leaked(static_cast<std::size_t>(INTENTIONAL_VECTOR_LEAK_BYTES), INTENTIONAL_LEAK_FILL_BYTE);
		// the pointer escapes, so an optimiser cannot drop the allocation
		[[maybe_unused]] const u8* volatile escapedPointer = leaked.data();
		const ProcessHeapSample during = SampleProcessHeap();
		REQUIRE(during.m_IsAvailable);
		CHECK(HeapGrowthBytes(before.m_LiveBytes, during.m_LiveBytes) > PROCESS_HEAP_GROWTH_TOLERANCE_BYTES);
		CHECK(leaked.back() == INTENTIONAL_LEAK_FILL_BYTE);
	}

	const ProcessHeapSample after = SampleProcessHeap();
	REQUIRE(after.m_IsAvailable);
	CHECK(HeapGrowthBytes(before.m_LiveBytes, after.m_LiveBytes) <= PROCESS_HEAP_GROWTH_TOLERANCE_BYTES);
}
