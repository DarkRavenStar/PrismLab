// Source/Core/Tests/HandlePoolTests.cpp
// HandlePool<T>: stale handles fail after free, generations advance, full pool returns a null handle.
#include "doctest/doctest.h"

#include "Core/HandlePool.h"
#include "Core/TrackingAllocator.h"

using namespace core;

namespace
{
	struct Thing
	{
		i32 m_Id = 0;
	};
} // namespace

TEST_CASE("HandleLifecycle")
{
	HandlePool<Thing> pool = CreateHandlePool<Thing>(2, HeapAllocator());
	Handle<Thing> firstHandle = AllocateHandle(pool, Thing{ .m_Id = 11 });
	REQUIRE(!IsNullHandle(firstHandle));
	CHECK(FindHandlePoolItem(pool, firstHandle)->m_Id == 11);
	CHECK(FreeHandle(pool, firstHandle));
	CHECK(FindHandlePoolItem(pool, firstHandle) == nullptr); // stale
	CHECK(!FreeHandle(pool, firstHandle));
	Handle<Thing> secondHandle = AllocateHandle(pool, Thing{ .m_Id = 22 });
	CHECK
	(
		(secondHandle.m_Index == firstHandle.m_Index &&
		 secondHandle.m_Generation == firstHandle.m_Generation + 1)
	);

	CHECK
	(
		(FindHandlePoolItem(pool, firstHandle) == nullptr &&
		 FindHandlePoolItem(pool, secondHandle)->m_Id == 22)
	);

	DestroyHandlePool(pool);
}

TEST_CASE("HandlePoolFullReturnsInvalidHandle")
{
	HandlePool<Thing> pool = CreateHandlePool<Thing>(1, HeapAllocator());
	CHECK(IsNullHandle(Handle<Thing>{}));
	CHECK(FindHandlePoolItem(pool, Handle<Thing>{}) == nullptr);
	Handle<Thing> a = AllocateHandle(pool);
	CHECK(!IsNullHandle(a));
	CHECK(IsNullHandle(AllocateHandle(pool)));
	CHECK(pool.m_Slots.m_Count == 1);
	DestroyHandlePool(pool);
}

TEST_CASE("HandleGenerationWrapPermanentlyRetiresSlot")
{
	HandlePool<Thing> pool = CreateHandlePool<Thing>(1, HeapAllocator());
	pool.m_Slots.m_Rows[0].m_Generation = 0xffffffffu;
	Handle<Thing> a = AllocateHandle(pool);
	CHECK(FreeHandle(pool, a));
	CHECK(pool.m_Slots.m_Rows[0].m_Generation == 0);
	CHECK(pool.m_Slots.m_Rows[0].m_NextFreeOrState == SLOT_STATE_EXHAUSTED);
	CHECK(IsNullHandle(AllocateHandle(pool)));
	CHECK(!IsSlotLive(pool.m_Slots, a.m_Index, a.m_Generation));
	DestroyHandlePool(pool);
}

TEST_CASE("HandleIsEightBytes")
{
	static_assert(sizeof(Handle<Thing>) == 8);
	CHECK(sizeof(Handle<Thing>) == 8);
}

TEST_CASE("HandlePoolCreationFailureReturnsEmptyPool")
{
	struct Large
	{
		u8 m_Bytes[1024];
	};
	// 0xffffffff rows of 1 KiB would be 4 TiB. The capacity is above SLOT_MAXIMUM_CAPACITY, so nothing is allocated at all: with
	// an allocator that hands out huge blocks lazily (mimalloc on Linux) the zero fill would otherwise touch the whole block.
	AllocationTracker tracker{ .m_Parent = HeapAllocator(), .m_Name = "handle pool refusal test" };
	HandlePool<Large> pool = CreateHandlePool<Large>(0xffffffffu, TrackingAllocator(tracker));
	CHECK(GetAllocationStats(tracker).m_AllocationCount == 0);
	CHECK(pool.m_Items == nullptr);
	CHECK(pool.m_Slots.m_Capacity == 0);
	CHECK(IsNullHandle(AllocateHandle(pool)));
	DestroyHandlePool(pool);
}

TEST_CASE("HandlePoolGrowRefusesCapacityAboveTheLimitBeforeAllocating")
{
	// One byte per item keeps the refused request at 4 GiB, which a lazily committing allocator grants: without the early
	// refusal the tracker would see that allocation (and the test would hold 4 GiB for a moment).
	struct Small
	{
		u8 m_Byte;
	};
	AllocationTracker tracker{ .m_Parent = HeapAllocator(), .m_Name = "handle pool grow test" };
	HandlePool<Small> pool = CreateHandlePool<Small>(4, TrackingAllocator(tracker));
	const u64 allocationsBefore = GetAllocationStats(tracker).m_AllocationCount;
	CHECK_FALSE(GrowHandlePoolCapacity(pool, 0xffffffffu));
	// no 4 GiB request reached the allocator
	CHECK(GetAllocationStats(tracker).m_AllocationCount == allocationsBefore);

	CHECK(pool.m_Slots.m_Capacity == 4);
	DestroyHandlePool(pool);
}

TEST_CASE("HandlePoolAndSlotTableWithoutAnAllocatorRefuseToGrow")
{
	// What a failed creation returns: empty, behaving as full.
	HandlePool<u32> pool;
	CHECK_FALSE(GrowHandlePoolCapacity(pool, 4));
	CHECK(pool.m_Slots.m_Capacity == 0);
	CHECK_FALSE(GrowSlotTable(pool.m_Slots, 4));
	DestroyHandlePool(pool);
}

TEST_CASE("HandlePoolTakesEveryByteFromItsAllocator")
{
	struct Row
	{
		i32 m_Value = 0;
	};
	AllocationTracker tracker{ .m_Parent = HeapAllocator(), .m_Name = "handle pool test" };
	HandlePool<Row> pool = CreateHandlePool<Row>(8, TrackingAllocator(tracker));
	// the items, the slot table rows and the slot table's live bitset
	CHECK(GetAllocationStats(tracker).m_AllocationCount == 3);
	CHECK
	(
		GetAllocationStats(tracker).m_LiveBytes ==
		8 * (sizeof(Row) + sizeof(SlotRow)) + GetSlotBitsetAllocationWords(8) * sizeof(u64)
	);

	const Handle<Row> handle = AllocateHandle(pool, Row{ .m_Value = 5 });
	CHECK(FindHandlePoolItem(pool, handle)->m_Value == 5);
	DestroyHandlePool(pool);
	CHECK(GetAllocationStats(tracker).m_LiveBytes == 0);
	CHECK(ReportLeaks(tracker, false) == 0);
}
