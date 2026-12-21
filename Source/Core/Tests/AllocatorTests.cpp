// Source/Core/Tests/AllocatorTests.cpp
// Allocator interface and implementations: alignment, in-place resize, rewind, double-ended collisions, pool
// exhaustion, tracking (counts, peak, leaks, guards), frame and scratch arenas, Array and StdAllocator in both modes,
// and the same heap tests on every general-purpose heap (CRT, mimalloc, BinnedHeap, HeapAllocator).

#include <atomic>
#include <cstdint>
#include <cstring>
#include <thread>
#include <unordered_map>

#include "doctest/doctest.h"

#include "Core/Allocator.h"
#include "Core/Arena.h"
#include "Core/Array.h"
#include "Core/BinnedHeap.h"
#include "Core/LibraryAllocators.h"
#include "Core/Log.h"
#include "Core/MemoryContext.h"
#include "Core/MimallocHeap.h"
#include "Core/StdAllocator.h"
#include "Core/Study/BlockPool.h"
#include "Core/Study/StackAllocator.h"
#include "Core/TrackingAllocator.h"
#include "Core/VirtualMemory.h"

namespace
{
	bool IsAligned(const void* memory, u64 alignment)
	{
		return (reinterpret_cast<u64>(memory) & (alignment - 1)) == 0;
	}

	// Allocates every alignment from 1 to 4096 and checks the address; frees in reverse order.
	void CheckAlignments(core::Allocator allocator)
	{
		constexpr u32 ALIGNMENT_COUNT = 13; // 1 .. 4096
		void* blocks[ALIGNMENT_COUNT] = {};

		for (u32 i = 0; i < ALIGNMENT_COUNT; ++i)
		{
			const u64 alignment = 1ull << i;
			blocks[i] = core::Allocate(allocator, 24, alignment);
			REQUIRE(blocks[i] != nullptr);
			CHECK(IsAligned(blocks[i], alignment));
			std::memset(blocks[i], 0x5A, 24);
		}

		for (u32 i = ALIGNMENT_COUNT; i > 0; --i)
		{
			core::Free(allocator, blocks[i - 1], 24, 1ull << (i - 1));
		}
	}

	u32 g_LoggedWarnings = 0;

	void CountingSink(void* user, core::LogLevel level, const char* message)
	{
		MARK_UNUSED(user);
		MARK_UNUSED(message);

		if (level == core::LogLevel::WARNING || level == core::LogLevel::ERR)
		{
			++g_LoggedWarnings;
		}
	}
} // namespace

TEST_CASE("HeapAndPageAllocatorsAlign")
{
	CheckAlignments(core::HeapAllocator());
	CheckAlignments(core::CrtHeapAllocator());
	CheckAlignments(core::PageAllocator());
	void* pages = core::Allocate(core::PageAllocator(), 10, 1);
	REQUIRE(pages);
	CHECK(IsAligned(pages, core::GetPageSize()));
	CHECK(core::Resize(core::PageAllocator(), pages, 10, core::GetPageSize(), 1)); // still inside the first page
	core::Free(core::PageAllocator(), pages, core::GetPageSize(), 1);
}

TEST_CASE("PageAllocatorRefusesSizesThatWrapWhenRoundedToPages")
{
	// Rounded up to whole pages, these sizes pass the end of size_t (and of u64 on a 64-bit target) and come out as a
	// few bytes or none: the request must fail instead of handing out a tiny block.
	const core::Allocator pages = core::PageAllocator();
	const u64 sizes[] =
	{
		~u64{ 0 },
		~u64{ 0 } - 1,
		core::MAX_ALLOCATION_BYTES - (core::GetPageSize() - 1) + 1,
	};

	for (const u64 size : sizes)
	{
		CHECK(core::Allocate(pages, size, 1) == nullptr);
		CHECK(core::AllocateZeroed(pages, size, 1) == nullptr);
	}
}

TEST_CASE("AllocationSizesBeyondSizeTAreRejected")
{
	// On a 32-bit build a size such as 4 GiB + 4 could pass a u64-only overflow guard and then be truncated to 4 bytes
	// by the backend's size_t cast. The 64-bit host cannot reach that case, so it checks the limit and the typed
	// helpers' guard; the 32-bit case runs where size_t is 32 bits.
	CHECK(core::MAX_ALLOCATION_BYTES == static_cast<u64>(~size_t{ 0 }));
	core::Allocator heap = core::HeapAllocator();
	CHECK(core::AllocateArray<u32>(heap, core::MAX_ALLOCATION_BYTES / sizeof(u32) + 1) == nullptr);
	CHECK(core::AllocateZeroedArray<u32>(heap, core::MAX_ALLOCATION_BYTES / sizeof(u32) + 1) == nullptr);

	if constexpr (sizeof(size_t) == 4)
	{
		CHECK(core::Allocate(heap, 0x1'0000'0004ull, 4) == nullptr);
		CHECK(core::AllocateZeroed(heap, 0x1'0000'0004ull, 4) == nullptr);
		void* block = core::Allocate(heap, 16, 4);
		REQUIRE(block != nullptr);
		// truncated, this would read as a growth to 20 bytes
		CHECK_FALSE(core::Resize(heap, block, 16, 0x1'0000'0014ull, 4));

		core::Free(heap, block, 16, 4);
	}
}

TEST_CASE("ReallocateCopiesWhenResizeFails")
{
	core::Allocator heap = core::CrtHeapAllocator(); // never grows in place
	u32* values = core::AllocateArray<u32>(heap, 4);
	REQUIRE(values);

	for (u32 i = 0; i < 4; ++i)
	{
		values[i] = i + 1;
	}

	u32* grown = static_cast<u32*>(core::Reallocate(heap, values, 16, 4096, alignof(u32)));
	REQUIRE(grown);
	CHECK((grown[0] == 1 && grown[3] == 4));
	core::FreeArray(heap, grown, 1024);
}

TEST_CASE("CreateAndDestroyRunConstructors")
{
	struct Counted
	{
		Counted(int* destroyed, int value)
			: m_Destroyed(destroyed)
			, m_Value(value)
		{
		}

		~Counted()
		{
			++*m_Destroyed;
		}

		Counted(const Counted&) = delete;
		Counted& operator=(const Counted&) = delete;

		int* m_Destroyed;
		int m_Value;
	};

	int destroyed = 0;
	Counted* object = core::Create<Counted>(core::HeapAllocator(), &destroyed, 7);
	REQUIRE(object);
	CHECK(object->m_Value == 7);
	CHECK(destroyed == 0);
	core::Destroy(core::HeapAllocator(), object);
	CHECK(destroyed == 1);
}

TEST_CASE("ArenaAllocatorAlignsResizesTopAndRewinds")
{
	core::Arena arena = core::CreateArena(core::HeapAllocator(), 64 * 1024);
	core::Allocator allocator = core::ArenaAllocator(arena);
	CheckAlignments(allocator);
	// Reverse-order frees pop only a block that ends exactly at the top; the padding before an aligned block is not part
	// of it: the first free leaves the top at the start of the last block, and what lies below stays. At most the padding
	// padding (alignment - 1 bytes for each of the alignments 1 .. 4096) and the 24-byte blocks themselves remain; ResetArena
	// clears it. The exact value depends on the address calloc returned.
	constexpr u64 MAX_ALIGNMENT_PADDING = 8178; // sum of (alignment - 1) for 1, 2, 4 .. 4096
	// CheckAlignments allocates 13 blocks of 24 bytes
	constexpr u64 ALIGNMENT_BLOCKS_BYTES = 13 * 24;
	CHECK(arena.m_UsedSize <= MAX_ALIGNMENT_PADDING + ALIGNMENT_BLOCKS_BYTES);
	core::ResetArena(arena);
	CHECK(arena.m_UsedSize == 0);

	u8* first = static_cast<u8*>(core::Allocate(allocator, 100, 16));
	u8* second = static_cast<u8*>(core::Allocate(allocator, 100, 16));
	REQUIRE((first && second));
	CHECK(!core::Resize(allocator, first, 100, 200, 16)); // not the top block
	CHECK(core::Resize(allocator, second, 100, 1000, 16)); // the top block grows in place
	const u64 usedAfterGrow = arena.m_UsedSize;
	core::Free(allocator, first, 100, 16); // not the top: no-op
	CHECK(arena.m_UsedSize == usedAfterGrow);
	core::Free(allocator, second, 1000, 16); // top: popped
	CHECK(arena.m_UsedSize == static_cast<u64>(second - arena.m_Base));

	const u64 mark = core::GetArenaMark(arena);
	{
		core::ArenaScope scope(arena);
		CHECK(core::Allocate(allocator, 4000, 8) != nullptr);
	}
	CHECK(arena.m_UsedSize == mark);
	CHECK(arena.m_PeakUsedSize >= usedAfterGrow);
	core::DestroyArena(arena);
}

TEST_CASE("VirtualArenaCommitsOnDemandAndDecommits")
{
	core::Arena arena = core::CreateVirtualArena(256ull << 20);
	REQUIRE(arena.m_Base);
	CHECK(arena.m_IsVirtual);
	CHECK(arena.m_CommittedSize == 0);
	u8* big = static_cast<u8*>(core::AllocateFromArena(arena, 3ull << 20, 64));
	REQUIRE(big);
	big[(3ull << 20) - 1] = 1; // last byte is writable
	CHECK(arena.m_CommittedSize >= (3ull << 20));
	CHECK(arena.m_CommittedSize < (4ull << 20));
	core::ResetArena(arena);
	core::DecommitArena(arena);
	CHECK(arena.m_CommittedSize == core::ARENA_COMMIT_GRANULARITY);
	CHECK(core::AllocateFromArena(arena, 512ull << 20, 1) == nullptr); // past the reservation
	u8* again = static_cast<u8*>(core::AllocateFromArena(arena, 1ull << 20, 16));
	REQUIRE(again);
	CHECK(again[100] == 0); // recommitted pages are zero
	core::DestroyArena(arena);
}

TEST_CASE("VirtualMemoryRefusesSizesBeyondTheAddressSpace")
{
	// Rounded up to whole pages these sizes wrap, or pass size_t: every call must fail instead of mapping a few bytes.
	const u64 pageSize = core::GetPageSize();
	const u64 sizes[] =
	{
		~u64{ 0 },
		~u64{ 0 } - pageSize + 2,
	};

	u8* base = static_cast<u8*>(core::ReserveVirtualMemory(pageSize));
	REQUIRE(base);

	for (const u64 size : sizes)
	{
		CHECK(core::ReserveVirtualMemory(size) == nullptr);
		CHECK_FALSE(core::CommitVirtualMemory(base, size));
		CHECK_FALSE(core::DecommitVirtualMemory(base, size));

		core::GuardedMapping mapping;
		CHECK_FALSE(core::MapGuardedMemory(size, 1, mapping));
		CHECK(mapping.m_Base == nullptr);

		core::Arena arena = core::CreateVirtualArena(size);
		CHECK(arena.m_Base == nullptr);
		CHECK(arena.m_Capacity == 0);
		core::DestroyArena(arena);
	}

	CHECK(core::ReleaseVirtualMemory(base, pageSize));
}

TEST_CASE("DecommittingNoBytesKeepsTheReservationCommitted")
{
	const u64 pageSize = core::GetPageSize();
	u8* base = static_cast<u8*>(core::ReserveVirtualMemory(pageSize));
	REQUIRE(base);
	REQUIRE(core::CommitVirtualMemory(base, pageSize));
	base[0] = 7;
	CHECK(core::DecommitVirtualMemory(base, 0));
	CHECK(base[0] == 7); // the page is still readable
	CHECK(core::ReleaseVirtualMemory(base, pageSize));
}

TEST_CASE("DecommitArenaKeepsEveryPageForAKeepSizeThatWouldWrap")
{
	core::Arena arena = core::CreateVirtualArena(16ull << 20);
	REQUIRE(arena.m_Base);
	u8* data = static_cast<u8*>(core::AllocateFromArena(arena, 1ull << 20, 16));
	REQUIRE(data);
	data[0] = 7;
	const u64 committed = arena.m_CommittedSize;

	// "Keep more than there is" keeps everything. Rounded up to the commit granularity these sizes wrap to 0.
	const u64 keepSizes[] =
	{
		~u64{ 0 },
		~u64{ 0 } - core::ARENA_COMMIT_GRANULARITY + 2,
	};

	for (const u64 keepSize : keepSizes)
	{
		core::DecommitArena(arena, keepSize);
		// stops here: the used bytes would be unreadable below
		REQUIRE(arena.m_CommittedSize == committed);
	}

	CHECK(data[0] == 7);
	core::DestroyArena(arena);
}

TEST_CASE("StackAllocatorBothEndsAndCollision")
{
	core::StackAllocator stack = core::CreateStackAllocator(1024, core::HeapAllocator());
	REQUIRE(stack.m_Base);
	core::Allocator front = core::StackFrontAllocator(stack);
	core::Allocator back = core::StackBackAllocator(stack);

	u8* persistent = static_cast<u8*>(core::Allocate(front, 300, 16));
	u8* temporary = static_cast<u8*>(core::Allocate(back, 300, 64));
	REQUIRE((persistent && temporary));
	CHECK(IsAligned(persistent, 16));
	CHECK(IsAligned(temporary, 64));
	CHECK(persistent + 300 <= temporary); // ends do not overlap
	CHECK(temporary + 300 <= stack.m_Base + stack.m_Capacity);

	// Collision: neither end may take the bytes between them once they are used up.
	const u64 freeSize = core::GetStackFreeSize(stack);
	CHECK(core::Allocate(front, freeSize + 1, 1) == nullptr);
	CHECK(core::Allocate(back, freeSize + 1, 1) == nullptr);
	void* rest = core::Allocate(back, freeSize, 1);
	CHECK(rest != nullptr);
	CHECK(core::GetStackFreeSize(stack) == 0);
	CHECK(core::Allocate(front, 1, 1) == nullptr);
	CHECK(core::Allocate(back, 1, 1) == nullptr);

	// Marks rewind one end only.
	const core::StackMark frontMark = core::GetStackMark(stack, core::StackEnd::FRONT);
	core::RewindStack(stack, core::StackMark{ .m_End = core::StackEnd::BACK, .m_Size = 0 });
	CHECK(stack.m_BackSize == 0);
	CHECK(stack.m_FrontSize == frontMark.m_Size);
	CHECK(core::Resize(front, persistent, 300, 600, 16)); // front top grows into the freed space
	CHECK(stack.m_FrontSize == 600);
	core::Free(front, persistent, 600, 16);
	CHECK(stack.m_FrontSize == 0);
	CHECK(stack.m_PeakSize == 1024);
	core::DestroyStackAllocator(stack);
}

TEST_CASE("BlockPoolExhaustionAndReuse")
{
	core::BlockPool pool = core::CreateBlockPool(40, 16, 3, core::HeapAllocator());
	REQUIRE(pool.m_Blocks);
	CHECK(pool.m_BlockSize == 48); // rounded up to the alignment
	core::Allocator allocator = core::BlockPoolAllocator(pool);
	void* a = core::Allocate(allocator, 40, 16);
	void* b = core::Allocate(allocator, 8, 8);
	void* c = core::Allocate(allocator, 48, 16);
	REQUIRE((a && b && c));
	CHECK((IsAligned(a, 16) && IsAligned(b, 16) && IsAligned(c, 16)));
	CHECK(core::Allocate(allocator, 8, 8) == nullptr); // exhausted
	CHECK(core::Allocate(allocator, 49, 8) == nullptr); // larger than a block
	core::Free(allocator, b, 8, 8);
	CHECK(core::Allocate(allocator, 16, 16) == b); // the freed block comes back first
	CHECK(pool.m_PeakUsedCount == 3);
	CHECK(core::OwnsBlock(pool, a));
	int local = 0;
	CHECK(!core::OwnsBlock(pool, &local));
	core::DestroyBlockPool(pool);
}

TEST_CASE("TrackingAllocatorCountsPeakLeaksAndGuards")
{
	core::AllocationTracker tracker
	{
		.m_Parent = core::HeapAllocator(),
		.m_Name = "test",
		.m_GuardSize = 16,
	};

	core::Allocator allocator = core::TrackingAllocator(tracker);
	CheckAlignments(allocator);

	void* a = core::Allocate(allocator, 100, 8);
	void* b = core::Allocate(allocator, 200, 64);
	REQUIRE((a && b));
	CHECK(IsAligned(b, 64));
	core::AllocationStats stats = core::GetAllocationStats(tracker);
	CHECK(stats.m_LiveCount == 2);
	CHECK(stats.m_LiveBytes == 300);
	// CheckAlignments held 13 blocks of 24 bytes at once; the two blocks above peak at 300
	CHECK(stats.m_PeakBytes == 312);
	core::Free(allocator, a, 100, 8);
	CHECK(core::GetAllocationStats(tracker).m_LiveBytes == 200);
	CHECK(core::GetAllocationStats(tracker).m_PeakBytes == 312);

	// Leak report: b is still live.
	g_LoggedWarnings = 0;
	core::SetLogSink(CountingSink, nullptr);
	CHECK(core::ReportLeaks(tracker) == 1);
	CHECK(g_LoggedWarnings == 1);

	// Guards: write one byte past the end of b.
	CHECK(core::CheckGuards(tracker) == 0);
	static_cast<u8*>(b)[200] = 0;
	CHECK(core::CheckGuards(tracker) == 1);
	g_LoggedWarnings = 0;
	core::Free(allocator, b, 200, 64); // reported on free as well
	CHECK(g_LoggedWarnings == 1);
	core::SetLogSink(nullptr, nullptr);

	stats = core::GetAllocationStats(tracker);
	CHECK(stats.m_LiveCount == 0);
	CHECK(stats.m_AllocationCount == stats.m_FreeCount);
	CHECK(stats.m_AllocationCount == 13 + 2);
	CHECK(core::ReportLeaks(tracker, false) == 0);
}

TEST_CASE("BlockPoolRefusesSizesBeyond64Bits")
{
	// Rounding the block size up to the alignment would wrap to zero.
	const core::BlockPool rounded = core::CreateBlockPool(~0ull, 16, 1, core::HeapAllocator());
	CHECK(rounded.m_Blocks == nullptr);
	// Four blocks of 2^62 bytes would wrap to zero.
	const core::BlockPool total = core::CreateBlockPool(1ull << 62, 16, 4, core::HeapAllocator());
	CHECK(total.m_Blocks == nullptr);
}

TEST_CASE("TrackingAllocatorRefusesSizesItsHeaderWouldWrap")
{
	core::Arena arena = core::CreateArena(core::HeapAllocator(), 4096);
	core::AllocationTracker tracker{ .m_Parent = core::ArenaAllocator(arena) };
	core::Allocator allocator = core::TrackingAllocator(tracker);
	constexpr u64 WRAPPING_SIZE = ~0ull - 8; // with the header added it would be a few dozen bytes
	CHECK(core::Allocate(allocator, WRAPPING_SIZE, 16) == nullptr);
	CHECK(core::GetAllocationStats(tracker).m_FailedCount == 1);
	void* block = core::Allocate(allocator, 64, 16);
	REQUIRE(block);
	CHECK(!core::Resize(allocator, block, 64, WRAPPING_SIZE, 16));
	CHECK(core::GetAllocationStats(tracker).m_LiveBytes == 64);
	core::Free(allocator, block, 64, 16);
	core::DestroyArena(arena);
}

// Without the lock a reader sees counters of two different moments only now and then, so this test finds a missing lock
// by chance (two writers and a reader overlap on any machine with two cores, and still it may miss); only a thread
// sanitizer run gives the guarantee.
TEST_CASE("TrackingAllocatorStatsBelongToOneMoment")
{
	constexpr u32 ROUND_COUNT = 20000;
	constexpr u32 WRITER_COUNT = 2;
	constexpr u64 BLOCK_BYTES = 64;
	core::AllocationTracker tracker{ .m_Parent = core::HeapAllocator(), .m_IsThreadSafe = true };
	const core::Allocator allocator = core::TrackingAllocator(tracker);
	std::atomic<u32> finishedWriterCount{ 0 };
	const auto writeBlocks = [&]
	{
		for (u32 round = 0; round < ROUND_COUNT; ++round)
		{
			void* block = core::Allocate(allocator, BLOCK_BYTES, 16);

			if (block)
			{
				core::Free(allocator, block, BLOCK_BYTES, 16);
			}
		}

		finishedWriterCount.fetch_add(1);
	};

	std::thread firstWriter(writeBlocks);
	std::thread secondWriter(writeBlocks);

	u64 mismatchCount = 0;

	while (finishedWriterCount.load() < WRITER_COUNT)
	{
		const core::AllocationStats stats = core::GetAllocationStats(tracker);

		if (stats.m_AllocationCount - stats.m_FreeCount != stats.m_LiveCount ||
			stats.m_LiveBytes != stats.m_LiveCount * BLOCK_BYTES)
		{
			++mismatchCount;
		}
	}

	firstWriter.join();
	secondWriter.join();
	CHECK(mismatchCount == 0);
}

TEST_CASE("TrackingOverArenaKeepsInPlaceResize")
{
	core::Arena arena = core::CreateArena(core::HeapAllocator(), 4096);
	core::AllocationTracker tracker{ .m_Parent = core::ArenaAllocator(arena), .m_GuardSize = 8 };
	core::Allocator allocator = core::TrackingAllocator(tracker);
	u8* block = static_cast<u8*>(core::Allocate(allocator, 32, 16));
	REQUIRE(block);
	CHECK(core::Resize(allocator, block, 32, 256, 16)); // top of the arena: grows in place, guard moves
	CHECK(core::CheckGuards(tracker) == 0);
	CHECK(core::GetAllocationStats(tracker).m_LiveBytes == 256);
	core::Free(allocator, block, 256, 16);
	CHECK(arena.m_UsedSize == 0);
	core::DestroyArena(arena);
}

namespace
{
	// A parent allocator that notes whether the tracker's lock is held while the tracker asks it to resize.
	// It refuses every resize, so the tracker's own bookkeeping is not involved.
	struct LockObservingParent
	{
		const core::AllocationTracker* m_Tracker = nullptr;
		u32 m_ResizeCallCount = 0;
		bool m_WasLockedDuringResize = false;
	};

	void* LockObservingAllocate(void* context, u64 size, u64 alignment)
	{
		MARK_UNUSED(context);

		return core::Allocate(core::HeapAllocator(), size, alignment);
	}

	bool LockObservingResize(void* context, void* memory, u64 oldSize, u64 newSize, u64 alignment)
	{
		MARK_UNUSED(memory);
		MARK_UNUSED(oldSize);
		MARK_UNUSED(newSize);
		MARK_UNUSED(alignment);
		LockObservingParent& parent = *static_cast<LockObservingParent*>(context);
		++parent.m_ResizeCallCount;
		parent.m_WasLockedDuringResize = parent.m_Tracker->m_IsLocked.load();

		return false;
	}

	void LockObservingFree(void* context, void* memory, u64 size, u64 alignment)
	{
		MARK_UNUSED(context);
		core::Free(core::HeapAllocator(), memory, size, alignment);
	}

	constexpr core::AllocatorFunctions LOCK_OBSERVING_FUNCTIONS =
	{
		.m_Allocate = LockObservingAllocate,
		.m_Resize = LockObservingResize,
		.m_Free = LockObservingFree,
	};
} // namespace

// A reader on another thread (CheckGuards, GetAllocationStats) must not see a block whose size is half changed, so the
// tracker holds its lock across the parent's resize. A single thread can observe that through the lock flag.
TEST_CASE("TrackingResizeHoldsTheLockWhileTheParentResizes")
{
	LockObservingParent parent;
	const core::Allocator parentAllocator{ .m_Context = &parent, .m_Functions = &LOCK_OBSERVING_FUNCTIONS };
	core::AllocationTracker tracker
	{
		.m_Parent = parentAllocator,
		.m_GuardSize = 8,
		.m_IsThreadSafe = true,
	};

	parent.m_Tracker = &tracker;
	const core::Allocator allocator = core::TrackingAllocator(tracker);

	void* block = core::Allocate(allocator, 64, 16);
	REQUIRE(block != nullptr);
	CHECK_FALSE(core::Resize(allocator, block, 64, 128, 16));
	CHECK(parent.m_ResizeCallCount == 1);
	CHECK(parent.m_WasLockedDuringResize);

	// a refused resize leaves the lock free and the block as it was
	CHECK_FALSE(tracker.m_IsLocked.load());
	CHECK(core::GetAllocationStats(tracker).m_LiveBytes == 64);
	CHECK(core::CheckGuards(tracker) == 0);
	core::Free(allocator, block, 64, 16);
}

// The same rule with a second thread: a block is resized in place again and again while another thread scans the
// guards. Without the tracker's lock held across the parent's resize and the header update, the reader sees the new size
// before the guard bytes move (it counts a broken guard) and a thread sanitizer reports the two unsynchronised accesses to
// the header size and the guard bytes on its first overlap, so this test does not rely on the reader getting unlucky.
TEST_CASE("TrackingCheckGuardsRunsWhileAnotherThreadResizesTheBlock")
{
	constexpr u32 RESIZE_COUNT = 20000;
	constexpr u64 GUARD_BYTES = 8;
	constexpr u64 SMALL_BYTES = 32;
	constexpr u64 LARGE_BYTES = 256;
	constexpr u64 ARENA_BYTES = 4096;
	constexpr u64 ALIGNMENT = 16;
	// Only the resizing thread touches the arena; the arena grows and shrinks its top block in place.
	core::Arena arena = core::CreateArena(core::HeapAllocator(), ARENA_BYTES);
	core::AllocationTracker tracker
	{
		.m_Parent = core::ArenaAllocator(arena),
		.m_GuardSize = GUARD_BYTES,
		.m_IsThreadSafe = true,
	};

	const core::Allocator allocator = core::TrackingAllocator(tracker);
	void* block = core::Allocate(allocator, SMALL_BYTES, ALIGNMENT);
	REQUIRE(block != nullptr);
	std::atomic<bool> isResizing{ true };
	std::atomic<u32> refusedResizeCount{ 0 };
	std::thread resizer
	(
		[&]
		{
			u64 size = SMALL_BYTES;

			for (u32 round = 0; round < RESIZE_COUNT; ++round)
			{
				const u64 newSize = size == SMALL_BYTES ? LARGE_BYTES : SMALL_BYTES;

				if (core::Resize(allocator, block, size, newSize, ALIGNMENT))
				{
					size = newSize;
				}
				else
				{
					refusedResizeCount.fetch_add(1);
				}
			}

			isResizing.store(false);
		}
	);

	u64 brokenGuardCount = 0;
	u64 scanCount = 0;

	do
	{
		brokenGuardCount += core::CheckGuards(tracker);
		++scanCount;
	} while (isResizing.load());

	resizer.join();
	CHECK(refusedResizeCount.load() == 0);
	CHECK(scanCount > 0);
	CHECK(brokenGuardCount == 0);
	CHECK(core::CheckGuards(tracker) == 0);
	const u64 finalSize = core::GetAllocationStats(tracker).m_LiveBytes;
	CHECK((finalSize == SMALL_BYTES || finalSize == LARGE_BYTES));
	core::Free(allocator, block, finalSize, ALIGNMENT);
	core::DestroyArena(arena);
}

// Every default-aligned request must come back 16-byte aligned, whichever path the heap takes for it (plain malloc on
// 64-bit targets, where the C runtime guarantees 16).
TEST_CASE("DefaultAlignedBlocksOfTheHeapsAreSixteenByteAligned")
{
	const core::Allocator heaps[] =
	{
		core::HeapAllocator(),
		core::CrtHeapAllocator(),
	};

	constexpr u64 LARGEST_SIZE = 100;

	for (const core::Allocator heap : heaps)
	{
		for (u64 size = 1; size <= LARGEST_SIZE; ++size)
		{
			void* block = core::Allocate(heap, size);
			REQUIRE(block != nullptr);
			CHECK(IsAligned(block, core::MALLOC_ALIGNMENT));
			std::memset(block, 0x5A, size);
			core::Free(heap, block, size, core::MALLOC_ALIGNMENT);
		}
	}
}

namespace
{
	// Wraps the heap and remembers the size and alignment of every live block, so a Free that passes other values than the
	// Allocate did (which the CRT path turns into a free of the wrong kind) is counted.
	struct FreeMatchChecker
	{
		static constexpr u32 MAX_BLOCKS = 16;
		void* m_Block[MAX_BLOCKS] = {};
		u64 m_Size[MAX_BLOCKS] = {};
		u64 m_Alignment[MAX_BLOCKS] = {};
		u32 m_Count = 0;
		u32 m_MismatchCount = 0;
	};

	void* CheckerAllocate(void* context, u64 size, u64 alignment)
	{
		FreeMatchChecker& checker = *static_cast<FreeMatchChecker*>(context);
		void* memory = core::Allocate(core::HeapAllocator(), size, alignment);

		if (memory != nullptr && checker.m_Count < FreeMatchChecker::MAX_BLOCKS)
		{
			checker.m_Block[checker.m_Count] = memory;
			checker.m_Size[checker.m_Count] = size;
			checker.m_Alignment[checker.m_Count] = alignment;
			++checker.m_Count;
		}

		return memory;
	}

	bool CheckerResize(void*, void*, u64, u64, u64)
	{
		return false;
	}

	void CheckerFree(void* context, void* memory, u64 size, u64 alignment)
	{
		FreeMatchChecker& checker = *static_cast<FreeMatchChecker*>(context);

		for (u32 i = 0; i < checker.m_Count; ++i)
		{
			if (checker.m_Block[i] != memory)
			{
				continue;
			}

			if (checker.m_Size[i] != size || checker.m_Alignment[i] != alignment)
			{
				++checker.m_MismatchCount;
			}

			checker.m_Block[i] = nullptr;
		}

		core::Free(core::HeapAllocator(), memory, size, alignment);
	}

	constexpr core::AllocatorFunctions FREE_MATCH_FUNCTIONS =
	{
		.m_Allocate = CheckerAllocate,
		.m_Resize = CheckerResize,
		.m_Free = CheckerFree,
	};
} // namespace

// Each thread writes the sizes of its own arena row on every scratch allocation; rows must not share a line with a neighbour.
// The table is allocated 64-byte aligned, so it must be freed with that alignment too.
TEST_CASE("ScratchArenaRowsStartOnACacheLine")
{
	constexpr std::uintptr_t CACHE_LINE_BYTES = 64;
	FreeMatchChecker checker;
	const core::Allocator allocator = { .m_Context = &checker, .m_Functions = &FREE_MATCH_FUNCTIONS };
	core::ScratchArenas scratch;
	REQUIRE(core::CreateScratchArenas(scratch, allocator, 3, 64ull << 20));
	REQUIRE(checker.m_Count > 0);
	CHECK(reinterpret_cast<std::uintptr_t>(scratch.m_Arenas) % CACHE_LINE_BYTES == 0);
	CHECK(alignof(core::BinnedHeapClass) == CACHE_LINE_BYTES);
	core::DestroyScratchArenas(scratch);
	CHECK(checker.m_MismatchCount == 0);
}

TEST_CASE("OpenScratchScopesAreCountedInEveryBuild")
{
	core::ScratchArenas scratch;
	REQUIRE(core::CreateScratchArenas(scratch, core::HeapAllocator(), 3, 64ull << 20));
	const core::MemoryContext memory =
	{
		.m_Mode = core::AllocatorMode::PASSED,
		.m_Persistent = core::HeapAllocator(),
		.m_Scratch = &scratch,
	};

	CHECK(core::OpenScratchScopeCount() == 0);
	{
		core::ScratchScope outer(memory, 2);
		core::ScratchScope inner(memory, 2, outer.m_Arena);
		CHECK(core::OpenScratchScopeCount() == 2);
	}
	CHECK(core::OpenScratchScopeCount() == 0);
	core::DestroyScratchArenas(scratch);
}

TEST_CASE("FrameArenasAlternateSlots")
{
	core::FrameArenas frames = core::CreateFrameArenas(16ull << 20);
	core::Allocator frame = core::FrameAllocator(frames);
	void* first = core::Allocate(frame, 128, 16); // frame 0, slot 0
	REQUIRE(first);
	core::BeginFrame(frames); // frame 1, slot 1: slot 0 keeps its data (the GPU may still read it)
	CHECK(frames.m_CurrentSlot == 1);
	CHECK(frames.m_Arenas[0].m_UsedSize == 128);
	void* second = core::Allocate(frame, 128, 16); // the same Allocator value follows the current slot
	REQUIRE(second);
	CHECK(core::GetCurrentFrameArena(frames).m_UsedSize == 128);
	core::BeginFrame(frames); // frame 2, slot 0 again: reset
	CHECK(frames.m_CurrentSlot == 0);
	CHECK(frames.m_Arenas[0].m_UsedSize == 0);
	CHECK(frames.m_Arenas[1].m_UsedSize == 128);
	core::DestroyFrameArenas(frames);
}

TEST_CASE("ScratchScopesRewindAndAvoidTheCallersArena")
{
	core::ScratchArenas scratch;
	REQUIRE(core::CreateScratchArenas(scratch, core::HeapAllocator(), 3, 64ull << 20));
	core::MemoryContext memory
	{
		.m_Mode = core::AllocatorMode::PASSED,
		.m_Persistent = core::HeapAllocator(),
		.m_Scratch = &scratch,
	};

	{
		core::ScratchScope outer(memory, 2);
		REQUIRE(outer.m_Arena);
		CHECK(core::Allocate(outer.m_Allocator, 1000, 16) != nullptr);
		{
			// a callee given outer's allocator takes the other arena
			core::ScratchScope inner(memory, 2, outer.m_Arena);

			CHECK(inner.m_Arena != outer.m_Arena);
			CHECK(core::Allocate(inner.m_Allocator, 1000, 16) != nullptr);
		}
		CHECK(core::GetScratchArena(scratch, 2, outer.m_Arena).m_UsedSize == 0);
		CHECK(outer.m_Arena->m_UsedSize == 1000);
	}
	CHECK(core::GetScratchArena(scratch, 2).m_UsedSize == 0);

	memory.m_Mode = core::AllocatorMode::GLOBAL;
	core::ScratchScope global(memory, 2);
	CHECK(global.m_Arena == nullptr);
	CHECK(global.m_Allocator.m_Functions == core::CrtHeapAllocator().m_Functions);
	core::DestroyScratchArenas(scratch);
}

TEST_CASE("ArrayGrowsInPlaceOnAnArenaAndFreesOnTheHeap")
{
	core::Arena arena = core::CreateVirtualArena(64ull << 20);
	core::AllocationTracker heapTracker{ .m_Parent = core::CrtHeapAllocator() };

	for (core::AllocatorMode mode : { core::AllocatorMode::PASSED, core::AllocatorMode::GLOBAL })
	{
		CAPTURE(core::AllocatorModeName(mode));
		const core::Allocator allocator =
			mode == core::AllocatorMode::PASSED ? core::ArenaAllocator(arena) : core::TrackingAllocator(heapTracker);

		{
			core::Array<u32> values(allocator);

			for (u32 i = 0; i < 10000; ++i)
			{
				REQUIRE(core::Push(values, i));
			}

			CHECK(values.m_Count == 10000);
			CHECK(values[9999] == 9999);
			u64 sum = 0;

			for (u32 value : values)
			{
				sum += value;
			}

			CHECK(sum == 10000ull * 9999 / 2);
			core::Array<u32> moved = static_cast<core::Array<u32>&&>(values);
			CHECK((values.m_Items == nullptr && moved.m_Count == 10000));
			REQUIRE(core::SetCount(moved, 3));
			CHECK(core::AsSpan(moved).size() == 3);
		}
		if (mode == core::AllocatorMode::PASSED)
		{
			// every growth was in place, so the destructor popped the only block
			CHECK(arena.m_UsedSize == 0);

			CHECK(arena.m_PeakUsedSize == core::AlignUp(16384 * sizeof(u32), 1));
		}
		else
		{
			CHECK(heapTracker.m_Stats.m_LiveCount == 0);
			CHECK(heapTracker.m_Stats.m_AllocationCount > 1); // the heap copies on growth
		}
	}

	core::DestroyArena(arena);
}

TEST_CASE("SetCountTakesAFillValueThatLivesInTheArray")
{
	// Never resizes in place and overwrites every freed block, so a reference into the old block reads the pattern.
	const core::AllocatorFunctions overwritingFunctions =
	{
		.m_Allocate =
			[](void*, u64 size, u64 alignment)
		{
			return core::Allocate(core::CrtHeapAllocator(), size, alignment);
		},
		.m_Resize =
			[](void*, void*, u64, u64, u64)
		{
			return false;
		},
		.m_Free =
			[](void*, void* memory, u64 size, u64 alignment)
		{
			std::memset(memory, 0xdd, static_cast<size_t>(size));
			core::Free(core::CrtHeapAllocator(), memory, size, alignment);
		},
	};

	core::Array<u32> values(core::Allocator{ .m_Context = nullptr, .m_Functions = &overwritingFunctions });
	REQUIRE(core::Reserve(values, 1));
	REQUIRE(core::Push(values, 7));
	REQUIRE(core::SetCount(values, 16, values[0])); // grows, so the block holding the fill value is freed
	CHECK(values[15] == 7);
}

TEST_CASE("PushReservedFillsTheReservedRoomWithoutAllocating")
{
	constexpr u32 RESERVED_COUNT = 3;
	core::AllocationTracker tracker{ .m_Parent = core::CrtHeapAllocator() };
	{
		core::Array<u32> values(core::TrackingAllocator(tracker));
		REQUIRE(core::Reserve(values, RESERVED_COUNT));
		const u32* reservedItems = values.m_Items;

		for (u32 i = 0; i < RESERVED_COUNT; ++i)
		{
			core::PushReserved(values, i);
		}

		CHECK(values.m_Count == RESERVED_COUNT);
		CHECK(values[RESERVED_COUNT - 1] == RESERVED_COUNT - 1);
		CHECK(values.m_Items == reservedItems);
		CHECK(tracker.m_Stats.m_AllocationCount == 1);
	}
	CHECK(tracker.m_Stats.m_LiveCount == 0);
}

TEST_CASE("GuardedMemoryPutsTheGuardPagesBelowTheUsableBytes")
{
	constexpr u32 GUARD_PAGE_COUNT = 1;
	const u64 pageSize = core::GetPageSize();
	core::GuardedMapping mapping;
	// One byte more than three pages: the usable part rounds up to four.
	REQUIRE(core::MapGuardedMemory(3 * pageSize + 1, GUARD_PAGE_COUNT, mapping));
	CHECK(mapping.m_GuardSize == GUARD_PAGE_COUNT * pageSize);
	CHECK(mapping.m_UsableSize == 4 * pageSize);
	CHECK(mapping.m_SizeBytes == mapping.m_GuardSize + mapping.m_UsableSize);
	CHECK(mapping.m_Usable == mapping.m_Base + mapping.m_GuardSize);
	mapping.m_Usable[0] = 1;
	mapping.m_Usable[mapping.m_UsableSize - 1] = 2;
	CHECK((mapping.m_Usable[0] == 1 && mapping.m_Usable[mapping.m_UsableSize - 1] == 2));
	core::UnmapGuardedMemory(mapping);
	CHECK((mapping.m_Base == nullptr && mapping.m_SizeBytes == 0));
	core::UnmapGuardedMemory(mapping); // an empty mapping is ignored
}

TEST_CASE("StdAllocatorDrivesStdContainers")
{
	core::Arena arena = core::CreateArena(core::HeapAllocator(), 1 << 20);
	{
		std::unordered_map<u64, u32, std::hash<u64>, std::equal_to<u64>, core::StdAllocator<std::pair<const u64, u32>>> seen
		(
			16,
			std::hash<u64>{},
			std::equal_to<u64>{},
			core::StdAllocator<std::pair<const u64, u32>>(core::ArenaAllocator(arena))
		);

		for (u32 i = 0; i < 100; ++i)
		{
			seen.emplace(static_cast<u64>(i) * 7919, i);
		}

		CHECK(seen.at(7919 * 42) == 42);
		core::StdString text{ core::StdAllocator<char>(core::ArenaAllocator(arena)) };
		text.assign(200, 'x');
		CHECK(text.size() == 200);
		CHECK(arena.m_UsedSize > 0);
	}
	core::AllocationTracker tracker{ .m_Parent = core::HeapAllocator() };
	{
		core::StdVector<u64> values{ core::StdAllocator<u64>(core::TrackingAllocator(tracker)) };
		values.resize(1000);
	}
	CHECK(tracker.m_Stats.m_LiveCount == 0);
	CHECK(tracker.m_Stats.m_AllocationCount >= 1);
	core::DestroyArena(arena);
}

TEST_CASE("VirtualMemoryReserveCommitRelease")
{
	const u64 size = 8 * core::GetPageSize();
	u8* base = static_cast<u8*>(core::ReserveVirtualMemory(size));
	REQUIRE(base);
	REQUIRE(core::CommitVirtualMemory(base, core::GetPageSize()));
	base[0] = 42;
	CHECK(base[0] == 42);
	CHECK(core::DecommitVirtualMemory(base, core::GetPageSize()));
	CHECK(core::ReleaseVirtualMemory(base, size));
}

namespace
{
	constexpr u32 HEAP_STRESS_BLOCKS = 4000;
	constexpr u32 HEAP_STRESS_ROUNDS = 3;
	// past BINNED_HEAP_LARGEST_CLASS, so the large path runs too
	constexpr u64 HEAP_STRESS_MAX_SIZE = 70000;

	// Allocates blocks of varied sizes and alignments, fills each with its own byte, frees every other one, reallocates,
	// and checks every byte before each free: overlapping blocks or a broken free list show up as a wrong byte.
	void CheckHeap(core::Allocator heap)
	{
		struct Block
		{
			u8* m_Memory;
			u64 m_Size;
			u64 m_Alignment;
		};

		Block* blocks = core::AllocateArray<Block>(core::CrtHeapAllocator(), HEAP_STRESS_BLOCKS);
		REQUIRE(blocks);
		u32 state = 2463534242u;
		auto nextRandom = [&state]()
		{
			state ^= state << 13; // xorshift32 (Marsaglia): fixed sequence every run
			state ^= state >> 17;
			state ^= state << 5;

			return state;
		};

		auto fill = [&](u32 i)
		{
			const u32 r = nextRandom();
			const u64 size = r % 8 == 0 ? r % HEAP_STRESS_MAX_SIZE : r % 600;
			const u64 alignment = 1ull << (r >> 28) % 8; // 1 .. 128
			u8* memory = static_cast<u8*>(core::Allocate(heap, size, alignment));
			REQUIRE(memory != nullptr);
			CHECK(IsAligned(memory, alignment));
			std::memset(memory, static_cast<int>(i & 0xff), static_cast<size_t>(size));
			blocks[i] = Block
			{
				.m_Memory = memory,
				.m_Size = size,
				.m_Alignment = alignment,
			};
		};

		auto check = [&](u32 i)
		{
			for (u64 b = 0; b < blocks[i].m_Size; ++b)
			{
				if (blocks[i].m_Memory[b] != static_cast<u8>(i & 0xff))
				{
					FAIL("heap block " << i << " byte " << b << " was overwritten");
				}
			}

			core::Free(heap, blocks[i].m_Memory, blocks[i].m_Size, blocks[i].m_Alignment);
		};

		for (u32 i = 0; i < HEAP_STRESS_BLOCKS; ++i)
		{
			fill(i);
		}

		for (u32 round = 0; round < HEAP_STRESS_ROUNDS; ++round)
		{
			for (u32 i = round % 2; i < HEAP_STRESS_BLOCKS; i += 2)
			{
				check(i);
				fill(i);
			}
		}

		for (u32 i = 0; i < HEAP_STRESS_BLOCKS; ++i)
		{
			check(i);
		}

		core::FreeArray(core::CrtHeapAllocator(), blocks, HEAP_STRESS_BLOCKS);

		// Growth through Reallocate keeps the contents (in place or copied).
		u8* grown = static_cast<u8*>(core::Allocate(heap, 24, 16));
		REQUIRE(grown);
		std::memset(grown, 0x3C, 24);
		u64 size = 24;

		for (u64 next = 40; next < 300000; next = next * 3 / 2)
		{
			grown = static_cast<u8*>(core::Reallocate(heap, grown, size, next, 16));
			REQUIRE(grown);
			CHECK((grown[0] == 0x3C && grown[23] == 0x3C));
			size = next;
		}

		core::Free(heap, grown, size, 16);
	}

	// Not analysed: it is called after every thread that allocated has returned its blocks, so no one holds the class lock.
	u64 UsedBlockCount(const core::BinnedHeapClass& sizeClass) CORE_NO_THREAD_SAFETY_ANALYSIS
	{
		return sizeClass.m_UsedCount;
	}
} // namespace

TEST_CASE("EveryHeapPassesTheSameTests")
{
	core::BinnedHeap binned;
	core::InitializeBinnedHeap(binned);

	const struct
	{
		const char* m_Name;
		core::Allocator m_Heap;
	} heaps[] =
	{
		{ .m_Name = "crt", .m_Heap = core::CrtHeapAllocator() },
		{ .m_Name = "mimalloc", .m_Heap = core::MimallocHeapAllocator() },
		{ .m_Name = "binned", .m_Heap = core::BinnedHeapAllocator(binned) },
		{ .m_Name = core::HeapAllocatorName(), .m_Heap = core::HeapAllocator() },
	};

	for (const auto& heap : heaps)
	{
		CAPTURE(heap.m_Name);
		CheckAlignments(heap.m_Heap);
		CheckHeap(heap.m_Heap);
	}

	for (const core::BinnedHeapClass& sizeClass : binned.m_Classes)
	{
		CHECK(UsedBlockCount(sizeClass) == 0); // every block came back
	}

	CHECK(binned.m_LargeBytes.load() == 0);
	core::DestroyBinnedHeap(binned);
}

TEST_CASE("BinnedHeapClassTable")
{
	CHECK(core::GetBinnedHeapClassSize(0) == 16);
	CHECK(core::GetBinnedHeapClassSize(7) == 128);
	CHECK(core::GetBinnedHeapClassSize(8) == 160);
	CHECK(core::GetBinnedHeapClassSize(core::BINNED_HEAP_CLASS_COUNT - 1) == core::BINNED_HEAP_LARGEST_CLASS);
	u64 previous = 0;

	for (u32 i = 0; i < core::BINNED_HEAP_CLASS_COUNT; ++i)
	{
		const u64 classSize = core::GetBinnedHeapClassSize(i);
		CHECK(classSize > previous); // strictly increasing
		CHECK(classSize % 16 == 0);
		CHECK(core::GetBinnedHeapClass(classSize, 1) == i); // a class's own size maps to it
		// and so does the smallest size above the previous class
		CHECK(core::GetBinnedHeapClass(previous + 1, 1) == i);

		previous = classSize;
	}

	CHECK(core::GetBinnedHeapClass(core::BINNED_HEAP_LARGEST_CLASS + 1, 1) == core::BINNED_HEAP_CLASS_COUNT);
	// no power of two holds it: still returns
	CHECK(core::GetBinnedHeapClass(~0ull, 64) == core::BINNED_HEAP_CLASS_COUNT);

	// aligned requests round up to a power of two
	CHECK(core::GetBinnedHeapClassSize(core::GetBinnedHeapClass(24, 64)) == 64);

	CHECK(core::GetBinnedHeapClassSize(core::GetBinnedHeapClass(3000, 1024)) == 4096);
}

TEST_CASE("BinnedHeapCountsALargeBlockResizedInPlace")
{
	core::BinnedHeap binned;
	core::InitializeBinnedHeap(binned);
	const core::Allocator heap = core::BinnedHeapAllocator(binned);
	// Both sizes take the same number of pages, with 4 KB and with 16 KB pages, so the block stays where it is.
	constexpr u64 FIRST_SIZE = 40000;
	constexpr u64 RESIZED_SIZE = 40960;
	void* block = core::Allocate(heap, FIRST_SIZE);
	REQUIRE(block);
	REQUIRE(core::Resize(heap, block, FIRST_SIZE, RESIZED_SIZE));
	CHECK(binned.m_LargeBytes.load() == RESIZED_SIZE);
	core::Free(heap, block, RESIZED_SIZE);
	CHECK(binned.m_LargeBytes.load() == 0);
	core::DestroyBinnedHeap(binned);
}

TEST_CASE("UnsizedBlocksRememberTheirSize")
{
	core::Arena arena = core::CreateArena(core::HeapAllocator(), 1 << 20);

	for (core::Allocator allocator : { core::HeapAllocator(), core::CrtHeapAllocator(), core::ArenaAllocator(arena) })
	{
		u8* block = static_cast<u8*>(core::AllocateUnsized(allocator, 100, 64));
		REQUIRE(block);
		CHECK(IsAligned(block, 64));
		CHECK(core::GetUnsizedAllocationSize(block) == 100);
		std::memset(block, 0x42, 100);
		block = static_cast<u8*>(core::ReallocateUnsized(allocator, block, 5000, 64));
		REQUIRE(block);
		CHECK(IsAligned(block, 64));
		CHECK((block[0] == 0x42 && block[99] == 0x42));
		CHECK(core::GetUnsizedAllocationSize(block) == 5000);
		CHECK(core::ReallocateUnsized(allocator, block, 0, 64) == nullptr); // size 0 frees
		core::FreeUnsized(allocator, nullptr);
	}

	core::ResetArena(arena);

	// Tracked parent: every library-style block comes back, sizes match (the tracker asserts sized frees).
	core::AllocationTracker tracker{ .m_Parent = core::HeapAllocator() };
	core::LibraryAllocator adaptor{ .m_Allocator = core::TrackingAllocator(tracker) };
	void* cgltf = core::CgltfAllocate(&adaptor, 300);
	void* imgui = core::ImGuiAllocate(40, &adaptor);
	void* miniz = core::MinizAllocate(&adaptor, 10, 24);
	REQUIRE((cgltf && imgui && miniz));
	CHECK(core::GetUnsizedAllocationSize(miniz) == 240);
	miniz = core::MinizReallocate(&adaptor, miniz, 100, 24);
	REQUIRE(miniz);
	CHECK(core::MinizAllocate(&adaptor, ~static_cast<size_t>(0), 2) == nullptr); // items * size overflows
	void* c = core::CallbackRealloc(&adaptor, nullptr, 16); // realloc(nullptr) allocates
	REQUIRE(c);
	CHECK(tracker.m_Stats.m_LiveCount == 4);
	core::CgltfFree(&adaptor, cgltf);
	core::ImGuiFree(imgui, &adaptor);
	core::MinizFree(&adaptor, miniz);
	core::CallbackFree(&adaptor, c);
	CHECK(tracker.m_Stats.m_LiveCount == 0);
	CHECK(core::ReportLeaks(tracker, false) == 0);
	core::DestroyArena(arena);
}

TEST_CASE("MimallocScratchScopeFreesEverythingAtTheEnd")
{
	{
		core::MimallocScratchScope scratch;
		REQUIRE(core::IsValid(scratch.m_Allocator));

		if (core::HasMimalloc())
		{
			CHECK(scratch.m_Heap.m_Heap != nullptr);
			CheckAlignments(scratch.m_Allocator);

			for (u32 i = 0; i < 1000; ++i)
			{
				// not freed: the scope end releases them
				CHECK(core::Allocate(scratch.m_Allocator, 64 + i, 16) != nullptr);
			}
		}
		else
		{
			// falls back to the C runtime heap, so nothing is left unfreed here
			CHECK(scratch.m_Heap.m_Heap == nullptr);
			CHECK(scratch.m_Allocator.m_Functions == core::CrtHeapAllocator().m_Functions);
		}

		core::Array<u32> values(scratch.m_Allocator);

		for (u32 i = 0; i < 5000; ++i)
		{
			REQUIRE(core::Push(values, i));
		}

		CHECK(values[4999] == 4999);
	}
	core::MimallocHeap heap = core::CreateMimallocHeap();
	CHECK(core::IsValid(core::MimallocLocalHeapAllocator(heap)) == core::HasMimalloc());
	core::DestroyMimallocHeap(heap);
	CHECK(heap.m_Heap == nullptr);
}

namespace
{
	u32 g_FailedAssertCount = 0;

	void CountFailedAsserts(const char*, const char*, const char*, int)
	{
		++g_FailedAssertCount;
	}
} // namespace

TEST_CASE("BlockPoolDoubleFreeIsRefused")
{
	core::BlockPool pool = core::CreateBlockPool(32, 16, 4, core::HeapAllocator());
	void* first = core::AllocateBlock(pool);
	void* second = core::AllocateBlock(pool);
	REQUIRE((first && second));
	core::FreeBlock(pool, first);
	g_FailedAssertCount = 0;
	const core::AssertHandler previous = core::SetAssertHandler(CountFailedAsserts);
	core::FreeBlock(pool, first); // the block is already free
	core::SetAssertHandler(previous);
#if CORE_ASSERTS_ENABLED
	CHECK(g_FailedAssertCount == 1); // debug builds report it
#endif
	// Either way the free list must not hold the block twice: two allocations never return the same block.
	CHECK(pool.m_UsedCount == 1);
	void* thirdBlock = core::AllocateBlock(pool);
	void* fourthBlock = core::AllocateBlock(pool);
	CHECK(thirdBlock != fourthBlock);
	CHECK(pool.m_UsedCount == 3);
	core::DestroyBlockPool(pool);
}

TEST_CASE("BlockPoolRefusesAForeignBlockInEveryBuild")
{
	core::BlockPool pool = core::CreateBlockPool(32, 16, 4, core::HeapAllocator());
	void* block = core::AllocateBlock(pool);
	REQUIRE(block != nullptr);
	alignas(16) u8 foreign[32] = {};
	foreign[0] = 0x5A;

	g_FailedAssertCount = 0;
	const core::AssertHandler previous = core::SetAssertHandler(CountFailedAsserts);
	core::FreeBlock(pool, foreign);
	core::SetAssertHandler(previous);
#if CORE_ASSERTS_ENABLED
	CHECK(g_FailedAssertCount == 1);
#endif
	// the foreign bytes were not touched and the free list does not lead to them
	CHECK(foreign[0] == 0x5A);
	CHECK(pool.m_UsedCount == 1);

	for (u32 i = 0; i < 3; ++i)
	{
		void* other = core::AllocateBlock(pool);
		CHECK(other != static_cast<void*>(foreign));
		CHECK(core::OwnsBlock(pool, other));
	}

	CHECK(core::AllocateBlock(pool) == nullptr); // every block of the pool is accounted for
	core::DestroyBlockPool(pool);
}

TEST_CASE("StackRewindToAMarkAboveTheCurrentSizeChangesNothing")
{
	core::StackAllocator stack = core::CreateStackAllocator(256, core::HeapAllocator());
	REQUIRE(stack.m_Base != nullptr);
	REQUIRE(core::AllocateFromStack(stack, core::StackEnd::FRONT, 32, 1) != nullptr);
	REQUIRE(core::AllocateFromStack(stack, core::StackEnd::BACK, 16, 1) != nullptr);
	const u64 frontSize = stack.m_FrontSize;
	const u64 backSize = stack.m_BackSize;

	g_FailedAssertCount = 0;
	const core::AssertHandler previous = core::SetAssertHandler(CountFailedAsserts);
	core::RewindStack(stack, core::StackMark{ .m_End = core::StackEnd::FRONT, .m_Size = frontSize + 100 });
	core::RewindStack(stack, core::StackMark{ .m_End = core::StackEnd::BACK, .m_Size = backSize + 100 });
	core::SetAssertHandler(previous);
#if CORE_ASSERTS_ENABLED
	CHECK(g_FailedAssertCount == 2);
#endif
	CHECK(stack.m_FrontSize == frontSize);
	CHECK(stack.m_BackSize == backSize);
	core::DestroyStackAllocator(stack);
}

TEST_CASE("StackBackEndPopsAfterAlignedBlocks")
{
	core::StackAllocator stack = core::CreateStackAllocator(1024, core::HeapAllocator());
	REQUIRE(stack.m_Base);
	core::Allocator back = core::StackBackAllocator(stack);
	void* small = core::Allocate(back, 10, 1);
	void* aligned = core::Allocate(back, 10, 64); // aligning down leaves padding between the two blocks
	REQUIRE((small && aligned));
	CHECK(IsAligned(aligned, 64));
	core::Free(back, aligned, 10, 64);
	core::Free(back, small, 10, 1);
	CHECK(stack.m_BackSize == 0); // the padding was given back with the blocks
	void* again = core::Allocate(back, 10, 64);
	CHECK(again != nullptr);
	core::Free(back, again, 10, 64);
	CHECK(stack.m_BackSize == 0);
	core::DestroyStackAllocator(stack);
}

TEST_CASE("PageAllocatorResizeSucceedsOnlyWithTheSamePageCount")
{
	const u64 pageSize = core::GetPageSize();
	core::Allocator pages = core::PageAllocator();
	void* memory = core::Allocate(pages, pageSize * 3, 1);
	REQUIRE(memory);
	// Shrinking by whole pages must report false: the page free later unmaps the size it is given, and POSIX would
	// leak the pages beyond it if the block silently kept its old extent.
	CHECK(!core::Resize(pages, memory, pageSize * 3, pageSize, 1));
	CHECK(core::Resize(pages, memory, pageSize * 3, pageSize * 2 + 1, 1)); // same three pages
	core::Free(pages, memory, pageSize * 3, 1);
}

namespace
{
	// Counts which entry a request took; the plain entry dirties the block so only a clear can make it zero.
	struct ZeroedProbe
	{
		u32 m_AllocateCount = 0;
		u32 m_AllocateZeroedCount = 0;
		u8 m_Storage[64] = {};
	};

	void* ProbeAllocate(void* context, u64 size, u64 alignment)
	{
		MARK_UNUSED(size);
		MARK_UNUSED(alignment);
		ZeroedProbe& probe = *static_cast<ZeroedProbe*>(context);
		++probe.m_AllocateCount;
		std::memset(probe.m_Storage, 0xAB, sizeof(probe.m_Storage));

		return probe.m_Storage;
	}

	void* ProbeAllocateZeroed(void* context, u64 size, u64 alignment)
	{
		MARK_UNUSED(size);
		MARK_UNUSED(alignment);
		ZeroedProbe& probe = *static_cast<ZeroedProbe*>(context);
		++probe.m_AllocateZeroedCount;
		std::memset(probe.m_Storage, 0, sizeof(probe.m_Storage));

		return probe.m_Storage;
	}

	bool ProbeResize(void*, void*, u64, u64, u64)
	{
		return false;
	}

	void ProbeFree(void*, void*, u64, u64) {}

	constexpr core::AllocatorFunctions PROBE_PLAIN_FUNCTIONS =
	{
		.m_Allocate = ProbeAllocate,
		.m_Resize = ProbeResize,
		.m_Free = ProbeFree,
	};

	constexpr core::AllocatorFunctions PROBE_ZEROED_FUNCTIONS =
	{
		.m_Allocate = ProbeAllocate,
		.m_Resize = ProbeResize,
		.m_Free = ProbeFree,
		.m_AllocateZeroed = ProbeAllocateZeroed,
	};
} // namespace

TEST_CASE("AllocateZeroedArrayUsesTheZeroedEntryWhenTheAllocatorHasOne")
{
	// With an entry: one call to it and none to Allocate, so no memset runs over a lazily committed block.
	ZeroedProbe withEntry;
	const core::Allocator zeroed{ .m_Context = &withEntry, .m_Functions = &PROBE_ZEROED_FUNCTIONS };
	u32* items = core::AllocateZeroedArray<u32>(zeroed, 8);
	REQUIRE(items);
	CHECK(withEntry.m_AllocateZeroedCount == 1);
	CHECK(withEntry.m_AllocateCount == 0);

	// Without one: Allocate plus a memset, and the dirty marker is gone.
	ZeroedProbe withoutEntry;
	const core::Allocator plain{ .m_Context = &withoutEntry, .m_Functions = &PROBE_PLAIN_FUNCTIONS };
	u32* cleared = core::AllocateZeroedArray<u32>(plain, 8);
	REQUIRE(cleared);
	CHECK(withoutEntry.m_AllocateCount == 1);
	CHECK(withoutEntry.m_AllocateZeroedCount == 0);

	for (u32 i = 0; i < 8; ++i)
	{
		CHECK(cleared[i] == 0);
	}
}

TEST_CASE("EveryHeapGivesZeroedMemoryAtEveryAlignment")
{
	const core::Allocator heaps[] =
	{
		core::HeapAllocator(),
		core::CrtHeapAllocator(),
		core::MimallocHeapAllocator(),
		core::PageAllocator(),
	};

	constexpr u64 SIZE = 4096;

	for (const core::Allocator heap : heaps)
	{
		for (const u64 alignment : { 1ull, 16ull, 64ull })
		{
			// Dirty a block first so a recycled block would show a missing clear.
			u8* dirty = static_cast<u8*>(core::Allocate(heap, SIZE, alignment));
			REQUIRE(dirty);
			std::memset(dirty, 0xCD, SIZE);
			core::Free(heap, dirty, SIZE, alignment);

			u8* zeroed = static_cast<u8*>(core::AllocateZeroed(heap, SIZE, alignment));
			REQUIRE(zeroed);
			CHECK(IsAligned(zeroed, alignment));
			bool isAllZero = true;

			for (u64 i = 0; i < SIZE; ++i)
			{
				isAllZero = isAllZero && zeroed[i] == 0;
			}

			CHECK(isAllZero);
			core::Free(heap, zeroed, SIZE, alignment);
		}
	}
}
