// Source/Core/Tests/AllocatorTests.cpp
// Allocator interface and implementations: alignment, in-place resize, rewind, double-ended collisions, pool
// exhaustion, tracking (counts, peak, leaks, guards), frame and scratch arenas, Array and StdAllocator in both modes,
// and the same heap tests on every general-purpose heap (CRT, mimalloc, BinnedHeap, HeapAllocator).
#include <atomic>
#include <cstring>
#include <thread>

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
#include "Core/Study/TrackingAllocator.h"
#include "Core/VirtualMemory.h"

using namespace core;

namespace
{
	bool IsAligned(const void* memory, u64 alignment)
	{
		return (reinterpret_cast<u64>(memory) & (alignment - 1)) == 0;
	}

	// Allocates every alignment from 1 to 4096 and checks the address; frees in reverse order.
	void CheckAlignments(Allocator allocator)
	{
		constexpr u32 ALIGNMENT_COUNT = 13; // 1 .. 4096
		void* blocks[ALIGNMENT_COUNT] = {};

		for (u32 i = 0; i < ALIGNMENT_COUNT; ++i)
		{
			const u64 alignment = 1ull << i;
			blocks[i] = Allocate(allocator, 24, alignment);
			REQUIRE(blocks[i] != nullptr);
			CHECK(IsAligned(blocks[i], alignment));
			std::memset(blocks[i], 0x5A, 24);
		}

		for (u32 i = ALIGNMENT_COUNT; i > 0; --i)
		{
			Free(allocator, blocks[i - 1], 24, 1ull << (i - 1));
		}
	}

	u32 g_LoggedWarnings = 0;
	void CountingSink(void* user, LogLevel level, const char* message)
	{
		MARK_UNUSED(user);
		MARK_UNUSED(message);

		if (level == LogLevel::WARNING || level == LogLevel::ERR)
		{
			++g_LoggedWarnings;
		}
	}
} // namespace

TEST_CASE("HeapAndPageAllocatorsAlign")
{
	CheckAlignments(HeapAllocator());
	CheckAlignments(CrtHeapAllocator());
	CheckAlignments(PageAllocator());
	void* pages = Allocate(PageAllocator(), 10, 1);
	REQUIRE(pages);
	CHECK(IsAligned(pages, GetPageSize()));
	CHECK(Resize(PageAllocator(), pages, 10, GetPageSize(), 1)); // still inside the first page
	Free(PageAllocator(), pages, GetPageSize(), 1);
}

TEST_CASE("PageAllocatorRefusesSizesThatWrapWhenRoundedToPages")
{
	// Rounded up to whole pages, these sizes pass the end of size_t (and of u64 on a 64-bit target) and come out as a
	// few bytes or none: the request must fail instead of handing out a tiny block.
	const Allocator pages = PageAllocator();
	const u64 sizes[] =
	{
		~u64{ 0 },
		~u64{ 0 } - 1,
		MAX_ALLOCATION_BYTES - (GetPageSize() - 1) + 1,
	};

	for (const u64 size : sizes)
	{
		CHECK(Allocate(pages, size, 1) == nullptr);
		CHECK(AllocateZeroed(pages, size, 1) == nullptr);
	}
}

TEST_CASE("AllocationSizesBeyondSizeTAreRejected")
{
	// On a 32-bit build a size such as 4 GiB + 4 could pass a u64-only overflow guard and then be truncated to 4 bytes
	// by the backend's size_t cast. The 64-bit host cannot reach that case, so it checks the limit and the typed
	// helpers' guard; the 32-bit case runs where size_t is 32 bits.
	CHECK(MAX_ALLOCATION_BYTES == static_cast<u64>(~size_t{ 0 }));
	Allocator heap = HeapAllocator();
	CHECK(AllocateArray<u32>(heap, MAX_ALLOCATION_BYTES / sizeof(u32) + 1) == nullptr);
	CHECK(AllocateZeroedArray<u32>(heap, MAX_ALLOCATION_BYTES / sizeof(u32) + 1) == nullptr);

	if constexpr (sizeof(size_t) == 4)
	{
		CHECK(Allocate(heap, 0x1'0000'0004ull, 4) == nullptr);
		CHECK(AllocateZeroed(heap, 0x1'0000'0004ull, 4) == nullptr);
		void* block = Allocate(heap, 16, 4);
		REQUIRE(block != nullptr);
		// truncated, this would read as a growth to 20 bytes
		CHECK_FALSE(Resize(heap, block, 16, 0x1'0000'0014ull, 4));

		Free(heap, block, 16, 4);
	}
}

TEST_CASE("ReallocateCopiesWhenResizeFails")
{
	Allocator heap = CrtHeapAllocator(); // never grows in place
	u32* values = AllocateArray<u32>(heap, 4);
	REQUIRE(values);

	for (u32 i = 0; i < 4; ++i)
	{
		values[i] = i + 1;
	}

	u32* grown = static_cast<u32*>(Reallocate(heap, values, 16, 4096, alignof(u32)));
	REQUIRE(grown);
	CHECK((grown[0] == 1 && grown[3] == 4));
	FreeArray(heap, grown, 1024);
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
	Counted* object = Create<Counted>(HeapAllocator(), &destroyed, 7);
	REQUIRE(object);
	CHECK(object->m_Value == 7);
	CHECK(destroyed == 0);
	Destroy(HeapAllocator(), object);
	CHECK(destroyed == 1);
}

TEST_CASE("ArenaAllocatorAlignsResizesTopAndRewinds")
{
	Arena arena = CreateArena(HeapAllocator(), 64 * 1024);
	Allocator allocator = ArenaAllocator(arena);
	CheckAlignments(allocator);
	// Reverse-order frees pop only a block that ends exactly at the top, and the padding in front of an aligned block is not part
	// of it: the first free leaves the top at the start of the last block, and what lies below stays. At most the padding
	// padding (alignment - 1 bytes for each of the alignments 1 .. 4096) and the 24-byte blocks themselves remain; ResetArena
	// clears it. The exact value depends on the address calloc returned.
	constexpr u64 MAX_ALIGNMENT_PADDING = 8178; // sum of (alignment - 1) for 1, 2, 4 .. 4096
	// CheckAlignments allocates 13 blocks of 24 bytes
	constexpr u64 ALIGNMENT_BLOCKS_BYTES = 13 * 24;
	CHECK(arena.m_UsedSize <= MAX_ALIGNMENT_PADDING + ALIGNMENT_BLOCKS_BYTES);
	ResetArena(arena);
	CHECK(arena.m_UsedSize == 0);

	u8* first = static_cast<u8*>(Allocate(allocator, 100, 16));
	u8* second = static_cast<u8*>(Allocate(allocator, 100, 16));
	REQUIRE((first && second));
	CHECK(!Resize(allocator, first, 100, 200, 16)); // not the top block
	CHECK(Resize(allocator, second, 100, 1000, 16)); // the top block grows in place
	const u64 usedAfterGrow = arena.m_UsedSize;
	Free(allocator, first, 100, 16); // not the top: no-op
	CHECK(arena.m_UsedSize == usedAfterGrow);
	Free(allocator, second, 1000, 16); // top: popped
	CHECK(arena.m_UsedSize == static_cast<u64>(second - arena.m_Base));

	const u64 mark = GetArenaMark(arena);
	{
		ArenaScope scope(arena);
		CHECK(Allocate(allocator, 4000, 8) != nullptr);
	}
	CHECK(arena.m_UsedSize == mark);
	CHECK(arena.m_PeakUsedSize >= usedAfterGrow);
	DestroyArena(arena);
}

TEST_CASE("VirtualArenaCommitsOnDemandAndDecommits")
{
	Arena arena = CreateVirtualArena(256ull << 20);
	REQUIRE(arena.m_Base);
	CHECK(arena.m_IsVirtual);
	CHECK(arena.m_CommittedSize == 0);
	u8* big = static_cast<u8*>(AllocateFromArena(arena, 3ull << 20, 64));
	REQUIRE(big);
	big[(3ull << 20) - 1] = 1; // last byte is writable
	CHECK(arena.m_CommittedSize >= (3ull << 20));
	CHECK(arena.m_CommittedSize < (4ull << 20));
	ResetArena(arena);
	DecommitArena(arena);
	CHECK(arena.m_CommittedSize == ARENA_COMMIT_GRANULARITY);
	CHECK(AllocateFromArena(arena, 512ull << 20, 1) == nullptr); // past the reservation
	u8* again = static_cast<u8*>(AllocateFromArena(arena, 1ull << 20, 16));
	REQUIRE(again);
	CHECK(again[100] == 0); // recommitted pages are zero
	DestroyArena(arena);
}

TEST_CASE("VirtualMemoryRefusesSizesBeyondTheAddressSpace")
{
	// Rounded up to whole pages these sizes wrap, or pass size_t: every call must fail instead of mapping a few bytes.
	const u64 pageSize = GetPageSize();
	const u64 sizes[] =
	{
		~u64{ 0 },
		~u64{ 0 } - pageSize + 2,
	};

	u8* base = static_cast<u8*>(ReserveVirtualMemory(pageSize));
	REQUIRE(base);

	for (const u64 size : sizes)
	{
		CHECK(ReserveVirtualMemory(size) == nullptr);
		CHECK_FALSE(CommitVirtualMemory(base, size));
		CHECK_FALSE(DecommitVirtualMemory(base, size));

		GuardedMapping mapping;
		CHECK_FALSE(MapGuardedMemory(size, 1, mapping));
		CHECK(mapping.m_Base == nullptr);

		Arena arena = CreateVirtualArena(size);
		CHECK(arena.m_Base == nullptr);
		CHECK(arena.m_Capacity == 0);
		DestroyArena(arena);
	}

	CHECK(ReleaseVirtualMemory(base, pageSize));
}

TEST_CASE("DecommittingNoBytesKeepsTheReservationCommitted")
{
	const u64 pageSize = GetPageSize();
	u8* base = static_cast<u8*>(ReserveVirtualMemory(pageSize));
	REQUIRE(base);
	REQUIRE(CommitVirtualMemory(base, pageSize));
	base[0] = 7;
	CHECK(DecommitVirtualMemory(base, 0));
	CHECK(base[0] == 7); // the page is still readable
	CHECK(ReleaseVirtualMemory(base, pageSize));
}

TEST_CASE("DecommitArenaKeepsEveryPageForAKeepSizeThatWouldWrap")
{
	Arena arena = CreateVirtualArena(16ull << 20);
	REQUIRE(arena.m_Base);
	u8* data = static_cast<u8*>(AllocateFromArena(arena, 1ull << 20, 16));
	REQUIRE(data);
	data[0] = 7;
	const u64 committed = arena.m_CommittedSize;

	// "Keep more than there is" keeps everything. Rounded up to the commit granularity these sizes wrap to 0.
	const u64 keepSizes[] =
	{
		~u64{ 0 },
		~u64{ 0 } - ARENA_COMMIT_GRANULARITY + 2,
	};

	for (const u64 keepSize : keepSizes)
	{
		DecommitArena(arena, keepSize);
		// stops here: the used bytes would be unreadable below
		REQUIRE(arena.m_CommittedSize == committed);
	}

	CHECK(data[0] == 7);
	DestroyArena(arena);
}

TEST_CASE("StackAllocatorBothEndsAndCollision")
{
	StackAllocator stack = CreateStackAllocator(1024, HeapAllocator());
	REQUIRE(stack.m_Base);
	Allocator front = StackFrontAllocator(stack);
	Allocator back = StackBackAllocator(stack);

	u8* persistent = static_cast<u8*>(Allocate(front, 300, 16));
	u8* temporary = static_cast<u8*>(Allocate(back, 300, 64));
	REQUIRE((persistent && temporary));
	CHECK(IsAligned(persistent, 16));
	CHECK(IsAligned(temporary, 64));
	CHECK(persistent + 300 <= temporary); // ends do not overlap
	CHECK(temporary + 300 <= stack.m_Base + stack.m_Capacity);

	// Collision: neither end may take the bytes between them once they are used up.
	const u64 freeSize = GetStackFreeSize(stack);
	CHECK(Allocate(front, freeSize + 1, 1) == nullptr);
	CHECK(Allocate(back, freeSize + 1, 1) == nullptr);
	void* rest = Allocate(back, freeSize, 1);
	CHECK(rest != nullptr);
	CHECK(GetStackFreeSize(stack) == 0);
	CHECK(Allocate(front, 1, 1) == nullptr);
	CHECK(Allocate(back, 1, 1) == nullptr);

	// Marks rewind one end only.
	const StackMark frontMark = GetStackMark(stack, StackEnd::FRONT);
	RewindStack(stack, StackMark{ .m_End = StackEnd::BACK, .m_Size = 0 });
	CHECK(stack.m_BackSize == 0);
	CHECK(stack.m_FrontSize == frontMark.m_Size);
	CHECK(Resize(front, persistent, 300, 600, 16)); // front top grows into the freed space
	CHECK(stack.m_FrontSize == 600);
	Free(front, persistent, 600, 16);
	CHECK(stack.m_FrontSize == 0);
	CHECK(stack.m_PeakSize == 1024);
	DestroyStackAllocator(stack);
}

TEST_CASE("BlockPoolExhaustionAndReuse")
{
	BlockPool pool = CreateBlockPool(40, 16, 3, HeapAllocator());
	REQUIRE(pool.m_Blocks);
	CHECK(pool.m_BlockSize == 48); // rounded up to the alignment
	Allocator allocator = BlockPoolAllocator(pool);
	void* a = Allocate(allocator, 40, 16);
	void* b = Allocate(allocator, 8, 8);
	void* c = Allocate(allocator, 48, 16);
	REQUIRE((a && b && c));
	CHECK((IsAligned(a, 16) && IsAligned(b, 16) && IsAligned(c, 16)));
	CHECK(Allocate(allocator, 8, 8) == nullptr); // exhausted
	CHECK(Allocate(allocator, 49, 8) == nullptr); // larger than a block
	Free(allocator, b, 8, 8);
	CHECK(Allocate(allocator, 16, 16) == b); // the freed block comes back first
	CHECK(pool.m_PeakUsedCount == 3);
	CHECK(OwnsBlock(pool, a));
	int local = 0;
	CHECK(!OwnsBlock(pool, &local));
	DestroyBlockPool(pool);
}

TEST_CASE("TrackingAllocatorCountsPeakLeaksAndGuards")
{
	AllocationTracker tracker{
		.m_Parent = HeapAllocator(),
		.m_Name = "test",
		.m_GuardSize = 16,
	};

	Allocator allocator = TrackingAllocator(tracker);
	CheckAlignments(allocator);

	void* a = Allocate(allocator, 100, 8);
	void* b = Allocate(allocator, 200, 64);
	REQUIRE((a && b));
	CHECK(IsAligned(b, 64));
	AllocationStats stats = GetAllocationStats(tracker);
	CHECK(stats.m_LiveCount == 2);
	CHECK(stats.m_LiveBytes == 300);
	// CheckAlignments held 13 blocks of 24 bytes at once; the two blocks above peak at 300
	CHECK(stats.m_PeakBytes == 312);
	Free(allocator, a, 100, 8);
	CHECK(GetAllocationStats(tracker).m_LiveBytes == 200);
	CHECK(GetAllocationStats(tracker).m_PeakBytes == 312);

	// Leak report: b is still live.
	g_LoggedWarnings = 0;
	SetLogSink(CountingSink, nullptr);
	CHECK(ReportLeaks(tracker) == 1);
	CHECK(g_LoggedWarnings == 1);

	// Guards: write one byte past the end of b.
	CHECK(CheckGuards(tracker) == 0);
	static_cast<u8*>(b)[200] = 0;
	CHECK(CheckGuards(tracker) == 1);
	g_LoggedWarnings = 0;
	Free(allocator, b, 200, 64); // reported on free as well
	CHECK(g_LoggedWarnings == 1);
	SetLogSink(nullptr, nullptr);

	stats = GetAllocationStats(tracker);
	CHECK(stats.m_LiveCount == 0);
	CHECK(stats.m_AllocationCount == stats.m_FreeCount);
	CHECK(stats.m_AllocationCount == 13 + 2);
	CHECK(ReportLeaks(tracker, false) == 0);
}

TEST_CASE("BlockPoolRefusesSizesBeyond64Bits")
{
	// Rounding the block size up to the alignment would wrap to zero.
	const BlockPool rounded = CreateBlockPool(~0ull, 16, 1, HeapAllocator());
	CHECK(rounded.m_Blocks == nullptr);
	// Four blocks of 2^62 bytes would wrap to zero.
	const BlockPool total = CreateBlockPool(1ull << 62, 16, 4, HeapAllocator());
	CHECK(total.m_Blocks == nullptr);
}

TEST_CASE("TrackingAllocatorRefusesSizesItsHeaderWouldWrap")
{
	Arena arena = CreateArena(HeapAllocator(), 4096);
	AllocationTracker tracker{ .m_Parent = ArenaAllocator(arena) };
	Allocator allocator = TrackingAllocator(tracker);
	constexpr u64 WRAPPING_SIZE = ~0ull - 8; // with the header added it would be a few dozen bytes
	CHECK(Allocate(allocator, WRAPPING_SIZE, 16) == nullptr);
	CHECK(GetAllocationStats(tracker).m_FailedCount == 1);
	void* block = Allocate(allocator, 64, 16);
	REQUIRE(block);
	CHECK(!Resize(allocator, block, 64, WRAPPING_SIZE, 16));
	CHECK(GetAllocationStats(tracker).m_LiveBytes == 64);
	Free(allocator, block, 64, 16);
	DestroyArena(arena);
}

// Without the lock a reader sees counters of two different moments only now and then, so this test finds a missing lock
// by chance; a thread sanitizer run finds it every time.
TEST_CASE("TrackingAllocatorStatsBelongToOneMoment")
{
	constexpr u32 ROUND_COUNT = 20000;
	constexpr u64 BLOCK_BYTES = 64;
	AllocationTracker tracker{ .m_Parent = HeapAllocator(), .m_IsThreadSafe = true };
	const Allocator allocator = TrackingAllocator(tracker);
	std::atomic<bool> isDone{ false };
	std::thread writer
	(
		[&]
		{
			for (u32 round = 0; round < ROUND_COUNT; ++round)
			{
				void* block = Allocate(allocator, BLOCK_BYTES, 16);

				if (block)
				{
					Free(allocator, block, BLOCK_BYTES, 16);
				}
			}

			isDone.store(true);
		}
	);

	u64 mismatchCount = 0;

	while (!isDone.load())
	{
		const AllocationStats stats = GetAllocationStats(tracker);

		if (stats.m_AllocationCount - stats.m_FreeCount != stats.m_LiveCount ||
			stats.m_LiveBytes != stats.m_LiveCount * BLOCK_BYTES)
		{
			++mismatchCount;
		}
	}

	writer.join();
	CHECK(mismatchCount == 0);
}

TEST_CASE("TrackingOverArenaKeepsInPlaceResize")
{
	Arena arena = CreateArena(HeapAllocator(), 4096);
	AllocationTracker tracker{ .m_Parent = ArenaAllocator(arena), .m_GuardSize = 8 };
	Allocator allocator = TrackingAllocator(tracker);
	u8* block = static_cast<u8*>(Allocate(allocator, 32, 16));
	REQUIRE(block);
	CHECK(Resize(allocator, block, 32, 256, 16)); // top of the arena: grows in place, guard moves
	CHECK(CheckGuards(tracker) == 0);
	CHECK(GetAllocationStats(tracker).m_LiveBytes == 256);
	Free(allocator, block, 256, 16);
	CHECK(arena.m_UsedSize == 0);
	DestroyArena(arena);
}

TEST_CASE("OpenScratchScopesAreCountedInEveryBuild")
{
	ScratchArenas scratch;
	REQUIRE(CreateScratchArenas(scratch, HeapAllocator(), 3, 64ull << 20));
	const MemoryContext memory =
	{
		.m_Mode = AllocatorMode::PASSED,
		.m_Persistent = HeapAllocator(),
		.m_Scratch = &scratch,
	};

	CHECK(OpenScratchScopeCount() == 0);
	{
		ScratchScope outer(memory, 2);
		ScratchScope inner(memory, 2, outer.m_Arena);
		CHECK(OpenScratchScopeCount() == 2);
	}
	CHECK(OpenScratchScopeCount() == 0);
	DestroyScratchArenas(scratch);
}

TEST_CASE("FrameArenasAlternateSlots")
{
	FrameArenas frames = CreateFrameArenas(16ull << 20);
	Allocator frame = FrameAllocator(frames);
	void* first = Allocate(frame, 128, 16); // frame 0, slot 0
	REQUIRE(first);
	BeginFrame(frames); // frame 1, slot 1: slot 0 keeps its data (the GPU may still read it)
	CHECK(frames.m_CurrentSlot == 1);
	CHECK(frames.m_Arenas[0].m_UsedSize == 128);
	void* second = Allocate(frame, 128, 16); // the same Allocator value follows the current slot
	REQUIRE(second);
	CHECK(GetCurrentFrameArena(frames).m_UsedSize == 128);
	BeginFrame(frames); // frame 2, slot 0 again: reset
	CHECK(frames.m_CurrentSlot == 0);
	CHECK(frames.m_Arenas[0].m_UsedSize == 0);
	CHECK(frames.m_Arenas[1].m_UsedSize == 128);
	DestroyFrameArenas(frames);
}

TEST_CASE("ScratchScopesRewindAndAvoidTheCallersArena")
{
	ScratchArenas scratch;
	REQUIRE(CreateScratchArenas(scratch, HeapAllocator(), 3, 64ull << 20));
	MemoryContext memory{
		.m_Mode = AllocatorMode::PASSED,
		.m_Persistent = HeapAllocator(),
		.m_Scratch = &scratch,
	};

	{
		ScratchScope outer(memory, 2);
		REQUIRE(outer.m_Arena);
		CHECK(Allocate(outer.m_Allocator, 1000, 16) != nullptr);
		{
			// a callee given outer's allocator takes the other arena
			ScratchScope inner(memory, 2, outer.m_Arena);

			CHECK(inner.m_Arena != outer.m_Arena);
			CHECK(Allocate(inner.m_Allocator, 1000, 16) != nullptr);
		}
		CHECK(GetScratchArena(scratch, 2, outer.m_Arena).m_UsedSize == 0);
		CHECK(outer.m_Arena->m_UsedSize == 1000);
	}
	CHECK(GetScratchArena(scratch, 2).m_UsedSize == 0);

	memory.m_Mode = AllocatorMode::GLOBAL;
	ScratchScope global(memory, 2);
	CHECK(global.m_Arena == nullptr);
	CHECK(global.m_Allocator.m_Functions == CrtHeapAllocator().m_Functions);
	DestroyScratchArenas(scratch);
}

TEST_CASE("ArrayGrowsInPlaceOnAnArenaAndFreesOnTheHeap")
{
	Arena arena = CreateVirtualArena(64ull << 20);
	AllocationTracker heapTracker{ .m_Parent = CrtHeapAllocator() };

	for (AllocatorMode mode : { AllocatorMode::PASSED, AllocatorMode::GLOBAL })
	{
		CAPTURE(AllocatorModeName(mode));
		const Allocator allocator =
			mode == AllocatorMode::PASSED ? ArenaAllocator(arena) : TrackingAllocator(heapTracker);

		{
			Array<u32> values(allocator);

			for (u32 i = 0; i < 10000; ++i)
			{
				REQUIRE(Push(values, i));
			}

			CHECK(values.m_Count == 10000);
			CHECK(values[9999] == 9999);
			u64 sum = 0;

			for (u32 value : values)
			{
				sum += value;
			}

			CHECK(sum == 10000ull * 9999 / 2);
			Array<u32> moved = static_cast<Array<u32>&&>(values);
			CHECK((values.m_Items == nullptr && moved.m_Count == 10000));
			REQUIRE(SetCount(moved, 3));
			CHECK(AsSpan(moved).size() == 3);
		}
		if (mode == AllocatorMode::PASSED)
		{
			// every growth was in place, so the destructor popped the only block
			CHECK(arena.m_UsedSize == 0);

			CHECK(arena.m_PeakUsedSize == AlignUp(16384 * sizeof(u32), 1));
		}
		else
		{
			CHECK(heapTracker.m_Stats.m_LiveCount == 0);
			CHECK(heapTracker.m_Stats.m_AllocationCount > 1); // the heap copies on growth
		}
	}

	DestroyArena(arena);
}

TEST_CASE("SetCountTakesAFillValueThatLivesInTheArray")
{
	// Never resizes in place and overwrites every freed block, so a reference into the old block reads the pattern.
	const AllocatorFunctions overwritingFunctions =
	{
		.m_Allocate =
			[](void*, u64 size, u64 alignment)
		{
			return Allocate(CrtHeapAllocator(), size, alignment);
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
			Free(CrtHeapAllocator(), memory, size, alignment);
		},
	};

	Array<u32> values(Allocator{ .m_Context = nullptr, .m_Functions = &overwritingFunctions });
	REQUIRE(Reserve(values, 1));
	REQUIRE(Push(values, 7));
	REQUIRE(SetCount(values, 16, values[0])); // grows, so the block holding the fill value is freed
	CHECK(values[15] == 7);
}

TEST_CASE("PushReservedFillsTheReservedRoomWithoutAllocating")
{
	constexpr u32 RESERVED_COUNT = 3;
	AllocationTracker tracker{ .m_Parent = CrtHeapAllocator() };
	{
		Array<u32> values(TrackingAllocator(tracker));
		REQUIRE(Reserve(values, RESERVED_COUNT));
		const u32* reservedItems = values.m_Items;

		for (u32 i = 0; i < RESERVED_COUNT; ++i)
		{
			PushReserved(values, i);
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
	const u64 pageSize = GetPageSize();
	GuardedMapping mapping;
	// One byte more than three pages: the usable part rounds up to four.
	REQUIRE(MapGuardedMemory(3 * pageSize + 1, GUARD_PAGE_COUNT, mapping));
	CHECK(mapping.m_GuardSize == GUARD_PAGE_COUNT * pageSize);
	CHECK(mapping.m_UsableSize == 4 * pageSize);
	CHECK(mapping.m_SizeBytes == mapping.m_GuardSize + mapping.m_UsableSize);
	CHECK(mapping.m_Usable == mapping.m_Base + mapping.m_GuardSize);
	mapping.m_Usable[0] = 1;
	mapping.m_Usable[mapping.m_UsableSize - 1] = 2;
	CHECK((mapping.m_Usable[0] == 1 && mapping.m_Usable[mapping.m_UsableSize - 1] == 2));
	UnmapGuardedMemory(mapping);
	CHECK((mapping.m_Base == nullptr && mapping.m_SizeBytes == 0));
	UnmapGuardedMemory(mapping); // an empty mapping is ignored
}

TEST_CASE("StdAllocatorDrivesStdContainers")
{
	Arena arena = CreateArena(HeapAllocator(), 1 << 20);
	{
		StdUnorderedMap<u64, u32> seen
		(
			16,
			std::hash<u64>{},
			std::equal_to<u64>{},
			StdAllocator<std::pair<const u64, u32>>(ArenaAllocator(arena))
		);

		for (u32 i = 0; i < 100; ++i)
		{
			seen.emplace(static_cast<u64>(i) * 7919, i);
		}

		CHECK(seen.at(7919 * 42) == 42);
		StdString text{ StdAllocator<char>(ArenaAllocator(arena)) };
		text.assign(200, 'x');
		CHECK(text.size() == 200);
		CHECK(arena.m_UsedSize > 0);
	}
	AllocationTracker tracker{ .m_Parent = HeapAllocator() };
	{
		StdVector<u64> values{ StdAllocator<u64>(TrackingAllocator(tracker)) };
		values.resize(1000);
	}
	CHECK(tracker.m_Stats.m_LiveCount == 0);
	CHECK(tracker.m_Stats.m_AllocationCount >= 1);
	DestroyArena(arena);
}

TEST_CASE("VirtualMemoryReserveCommitRelease")
{
	const u64 size = 8 * GetPageSize();
	u8* base = static_cast<u8*>(ReserveVirtualMemory(size));
	REQUIRE(base);
	REQUIRE(CommitVirtualMemory(base, GetPageSize()));
	base[0] = 42;
	CHECK(base[0] == 42);
	CHECK(DecommitVirtualMemory(base, GetPageSize()));
	CHECK(ReleaseVirtualMemory(base, size));
}

namespace
{
	constexpr u32 HEAP_STRESS_BLOCKS = 4000;
	constexpr u32 HEAP_STRESS_ROUNDS = 3;
	// past BINNED_HEAP_LARGEST_CLASS, so the large path runs too
	constexpr u64 HEAP_STRESS_MAX_SIZE = 70000;

	// Allocates blocks of varied sizes and alignments, fills each with its own byte, frees every other one, reallocates,
	// and checks every byte before each free: overlapping blocks or a broken free list show up as a wrong byte.
	void CheckHeap(Allocator heap)
	{
		struct Block
		{
			u8* m_Memory;
			u64 m_Size;
			u64 m_Alignment;
		};
		Block* blocks = AllocateArray<Block>(CrtHeapAllocator(), HEAP_STRESS_BLOCKS);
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
			u8* memory = static_cast<u8*>(Allocate(heap, size, alignment));
			REQUIRE(memory != nullptr);
			CHECK(IsAligned(memory, alignment));
			std::memset(memory, static_cast<int>(i & 0xff), static_cast<size_t>(size));
			blocks[i] = Block{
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

			Free(heap, blocks[i].m_Memory, blocks[i].m_Size, blocks[i].m_Alignment);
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

		FreeArray(CrtHeapAllocator(), blocks, HEAP_STRESS_BLOCKS);

		// Growth through Reallocate keeps the contents (in place or copied).
		u8* grown = static_cast<u8*>(Allocate(heap, 24, 16));
		REQUIRE(grown);
		std::memset(grown, 0x3C, 24);
		u64 size = 24;

		for (u64 next = 40; next < 300000; next = next * 3 / 2)
		{
			grown = static_cast<u8*>(Reallocate(heap, grown, size, next, 16));
			REQUIRE(grown);
			CHECK((grown[0] == 0x3C && grown[23] == 0x3C));
			size = next;
		}

		Free(heap, grown, size, 16);
	}
} // namespace

TEST_CASE("EveryHeapPassesTheSameTests")
{
	BinnedHeap binned;
	InitBinnedHeap(binned);
	const struct
	{
		const char* m_Name;
		Allocator m_Heap;
	} heaps[] =
	{
		{ .m_Name = "crt", .m_Heap = CrtHeapAllocator() },
		{ .m_Name = "mimalloc", .m_Heap = MimallocHeapAllocator() },
		{ .m_Name = "binned", .m_Heap = BinnedHeapAllocator(binned) },
		{ .m_Name = HeapAllocatorName(), .m_Heap = HeapAllocator() },
	};

	for (const auto& heap : heaps)
	{
		CAPTURE(heap.m_Name);
		CheckAlignments(heap.m_Heap);
		CheckHeap(heap.m_Heap);
	}

	for (const BinnedHeapClass& sizeClass : binned.m_Classes)
	{
		CHECK(sizeClass.m_UsedCount == 0); // every block came back
	}

	CHECK(binned.m_LargeBytes.load() == 0);
	DestroyBinnedHeap(binned);
}

TEST_CASE("BinnedHeapClassTable")
{
	CHECK(GetBinnedHeapClassSize(0) == 16);
	CHECK(GetBinnedHeapClassSize(7) == 128);
	CHECK(GetBinnedHeapClassSize(8) == 160);
	CHECK(GetBinnedHeapClassSize(BINNED_HEAP_CLASS_COUNT - 1) == BINNED_HEAP_LARGEST_CLASS);
	u64 previous = 0;

	for (u32 i = 0; i < BINNED_HEAP_CLASS_COUNT; ++i)
	{
		const u64 classSize = GetBinnedHeapClassSize(i);
		CHECK(classSize > previous); // strictly increasing
		CHECK(classSize % 16 == 0);
		CHECK(GetBinnedHeapClass(classSize, 1) == i); // a class's own size maps to it
		// and so does the smallest size above the previous class
		CHECK(GetBinnedHeapClass(previous + 1, 1) == i);

		previous = classSize;
	}

	CHECK(GetBinnedHeapClass(BINNED_HEAP_LARGEST_CLASS + 1, 1) == BINNED_HEAP_CLASS_COUNT);
	// no power of two holds it: still returns
	CHECK(GetBinnedHeapClass(~0ull, 64) == BINNED_HEAP_CLASS_COUNT);

	// aligned requests round up to a power of two
	CHECK(GetBinnedHeapClassSize(GetBinnedHeapClass(24, 64)) == 64);

	CHECK(GetBinnedHeapClassSize(GetBinnedHeapClass(3000, 1024)) == 4096);
}

TEST_CASE("BinnedHeapCountsALargeBlockResizedInPlace")
{
	BinnedHeap binned;
	InitBinnedHeap(binned);
	const Allocator heap = BinnedHeapAllocator(binned);
	// Both sizes take the same number of pages, with 4 KB and with 16 KB pages, so the block stays where it is.
	constexpr u64 FIRST_SIZE = 40000;
	constexpr u64 RESIZED_SIZE = 40960;
	void* block = Allocate(heap, FIRST_SIZE);
	REQUIRE(block);
	REQUIRE(Resize(heap, block, FIRST_SIZE, RESIZED_SIZE));
	CHECK(binned.m_LargeBytes.load() == RESIZED_SIZE);
	Free(heap, block, RESIZED_SIZE);
	CHECK(binned.m_LargeBytes.load() == 0);
	DestroyBinnedHeap(binned);
}

TEST_CASE("UnsizedBlocksRememberTheirSize")
{
	Arena arena = CreateArena(HeapAllocator(), 1 << 20);

	for (Allocator allocator : { HeapAllocator(), CrtHeapAllocator(), ArenaAllocator(arena) })
	{
		u8* block = static_cast<u8*>(AllocateUnsized(allocator, 100, 64));
		REQUIRE(block);
		CHECK(IsAligned(block, 64));
		CHECK(GetUnsizedAllocationSize(block) == 100);
		std::memset(block, 0x42, 100);
		block = static_cast<u8*>(ReallocateUnsized(allocator, block, 5000, 64));
		REQUIRE(block);
		CHECK(IsAligned(block, 64));
		CHECK((block[0] == 0x42 && block[99] == 0x42));
		CHECK(GetUnsizedAllocationSize(block) == 5000);
		CHECK(ReallocateUnsized(allocator, block, 0, 64) == nullptr); // size 0 frees
		FreeUnsized(allocator, nullptr);
	}

	ResetArena(arena);

	// Tracked parent: every library-style block comes back, sizes match (the tracker asserts sized frees).
	AllocationTracker tracker{ .m_Parent = HeapAllocator() };
	LibraryAllocator adaptor{ .m_Allocator = TrackingAllocator(tracker) };
	void* cgltf = CgltfAllocate(&adaptor, 300);
	void* imgui = ImGuiAllocate(40, &adaptor);
	void* miniz = MinizAllocate(&adaptor, 10, 24);
	REQUIRE((cgltf && imgui && miniz));
	CHECK(GetUnsizedAllocationSize(miniz) == 240);
	miniz = MinizReallocate(&adaptor, miniz, 100, 24);
	REQUIRE(miniz);
	CHECK(MinizAllocate(&adaptor, ~static_cast<size_t>(0), 2) == nullptr); // items * size overflows
	void* c = CallbackRealloc(&adaptor, nullptr, 16); // realloc(nullptr) allocates
	REQUIRE(c);
	CHECK(tracker.m_Stats.m_LiveCount == 4);
	CgltfFree(&adaptor, cgltf);
	ImGuiFree(imgui, &adaptor);
	MinizFree(&adaptor, miniz);
	CallbackFree(&adaptor, c);
	CHECK(tracker.m_Stats.m_LiveCount == 0);
	CHECK(ReportLeaks(tracker, false) == 0);
	DestroyArena(arena);
}

TEST_CASE("MimallocScratchScopeFreesEverythingAtTheEnd")
{
	{
		MimallocScratchScope scratch;
		REQUIRE(IsValid(scratch.m_Allocator));

		if (HasMimalloc())
		{
			CHECK(scratch.m_Heap.m_Heap != nullptr);
			CheckAlignments(scratch.m_Allocator);

			for (u32 i = 0; i < 1000; ++i)
			{
				// not freed: the scope end releases them
				CHECK(Allocate(scratch.m_Allocator, 64 + i, 16) != nullptr);
			}
		}
		else
		{
			// falls back to the C runtime heap, so nothing is left unfreed here
			CHECK(scratch.m_Heap.m_Heap == nullptr);
			CHECK(scratch.m_Allocator.m_Functions == CrtHeapAllocator().m_Functions);
		}

		Array<u32> values(scratch.m_Allocator);

		for (u32 i = 0; i < 5000; ++i)
		{
			REQUIRE(Push(values, i));
		}

		CHECK(values[4999] == 4999);
	}
	MimallocHeap heap = CreateMimallocHeap();
	CHECK(IsValid(MimallocLocalHeapAllocator(heap)) == HasMimalloc());
	DestroyMimallocHeap(heap);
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
	BlockPool pool = CreateBlockPool(32, 16, 4, HeapAllocator());
	void* first = AllocateBlock(pool);
	void* second = AllocateBlock(pool);
	REQUIRE((first && second));
	FreeBlock(pool, first);
	g_FailedAssertCount = 0;
	const AssertHandler previous = SetAssertHandler(CountFailedAsserts);
	FreeBlock(pool, first); // the block is already free
	SetAssertHandler(previous);
#if CORE_ASSERTS_ENABLED
	CHECK(g_FailedAssertCount == 1); // debug builds report it
#endif
	// Either way the free list must not hold the block twice: two allocations never return the same block.
	CHECK(pool.m_UsedCount == 1);
	void* thirdBlock = AllocateBlock(pool);
	void* fourthBlock = AllocateBlock(pool);
	CHECK(thirdBlock != fourthBlock);
	CHECK(pool.m_UsedCount == 3);
	DestroyBlockPool(pool);
}

TEST_CASE("StackBackEndPopsAfterAlignedBlocks")
{
	StackAllocator stack = CreateStackAllocator(1024, HeapAllocator());
	REQUIRE(stack.m_Base);
	Allocator back = StackBackAllocator(stack);
	void* small = Allocate(back, 10, 1);
	void* aligned = Allocate(back, 10, 64); // aligning down leaves padding between the two blocks
	REQUIRE((small && aligned));
	CHECK(IsAligned(aligned, 64));
	Free(back, aligned, 10, 64);
	Free(back, small, 10, 1);
	CHECK(stack.m_BackSize == 0); // the padding was given back with the blocks
	void* again = Allocate(back, 10, 64);
	CHECK(again != nullptr);
	Free(back, again, 10, 64);
	CHECK(stack.m_BackSize == 0);
	DestroyStackAllocator(stack);
}

TEST_CASE("PageAllocatorResizeSucceedsOnlyWithTheSamePageCount")
{
	const u64 pageSize = GetPageSize();
	Allocator pages = PageAllocator();
	void* memory = Allocate(pages, pageSize * 3, 1);
	REQUIRE(memory);
	// Shrinking by whole pages must report false: the page free later unmaps the size it is given, and POSIX would
	// leak the pages beyond it if the block silently kept its old extent.
	CHECK(!Resize(pages, memory, pageSize * 3, pageSize, 1));
	CHECK(Resize(pages, memory, pageSize * 3, pageSize * 2 + 1, 1)); // same three pages
	Free(pages, memory, pageSize * 3, 1);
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

	constexpr AllocatorFunctions PROBE_PLAIN_FUNCTIONS =
	{
		.m_Allocate = ProbeAllocate,
		.m_Resize = ProbeResize,
		.m_Free = ProbeFree,
	};

	constexpr AllocatorFunctions PROBE_ZEROED_FUNCTIONS =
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
	const Allocator zeroed{ .m_Context = &withEntry, .m_Functions = &PROBE_ZEROED_FUNCTIONS };
	u32* items = AllocateZeroedArray<u32>(zeroed, 8);
	REQUIRE(items);
	CHECK(withEntry.m_AllocateZeroedCount == 1);
	CHECK(withEntry.m_AllocateCount == 0);

	// Without one: Allocate plus a memset, and the dirty marker is gone.
	ZeroedProbe withoutEntry;
	const Allocator plain{ .m_Context = &withoutEntry, .m_Functions = &PROBE_PLAIN_FUNCTIONS };
	u32* cleared = AllocateZeroedArray<u32>(plain, 8);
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
	const Allocator heaps[] =
	{ HeapAllocator(),
								CrtHeapAllocator(),
								MimallocHeapAllocator(),
								PageAllocator() };

	constexpr u64 SIZE = 4096;

	for (const Allocator heap : heaps)
	{
		for (const u64 alignment : { 1ull, 16ull, 64ull })
		{
			// Dirty a block first so a recycled block would show a missing clear.
			u8* dirty = static_cast<u8*>(Allocate(heap, SIZE, alignment));
			REQUIRE(dirty);
			std::memset(dirty, 0xCD, SIZE);
			Free(heap, dirty, SIZE, alignment);

			u8* zeroed = static_cast<u8*>(AllocateZeroed(heap, SIZE, alignment));
			REQUIRE(zeroed);
			CHECK(IsAligned(zeroed, alignment));
			bool isAllZero = true;

			for (u64 i = 0; i < SIZE; ++i)
			{
				isAllZero = isAllZero && zeroed[i] == 0;
			}

			CHECK(isAllZero);
			Free(heap, zeroed, SIZE, alignment);
		}
	}
}
