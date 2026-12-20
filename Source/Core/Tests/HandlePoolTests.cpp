// Source/Core/Tests/HandlePoolTests.cpp
// HandlePool<T>: stale handles fail after free, generations advance, full pool returns a null handle.

#include "doctest/doctest.h"

#include "Core/HandlePool.h"
#include "Core/TrackingAllocator.h"

namespace
{
	struct Thing
	{
		i32 m_Id = 0;
	};
} // namespace

TEST_CASE("HandleLifecycle")
{
	core::HandlePool<Thing> pool = core::CreateHandlePool<Thing>(2, core::HeapAllocator());
	core::Handle<Thing> firstHandle = core::AllocateHandle(pool, Thing{ .m_Id = 11 });
	REQUIRE(!core::IsNullHandle(firstHandle));
	CHECK(core::FindHandlePoolItem(pool, firstHandle)->m_Id == 11);
	CHECK(core::FreeHandle(pool, firstHandle));
	CHECK(core::FindHandlePoolItem(pool, firstHandle) == nullptr); // stale
	CHECK(!core::FreeHandle(pool, firstHandle));
	core::Handle<Thing> secondHandle = core::AllocateHandle(pool, Thing{ .m_Id = 22 });
	CHECK((secondHandle.m_Index == firstHandle.m_Index && secondHandle.m_Generation == firstHandle.m_Generation + 1));

	CHECK((core::FindHandlePoolItem(pool, firstHandle) == nullptr &&
		core::FindHandlePoolItem(pool, secondHandle)->m_Id == 22));

	core::DestroyHandlePool(pool);
}

TEST_CASE("HandlePoolFullReturnsInvalidHandle")
{
	core::HandlePool<Thing> pool = core::CreateHandlePool<Thing>(1, core::HeapAllocator());
	CHECK(core::IsNullHandle(core::Handle<Thing>{}));
	CHECK(core::FindHandlePoolItem(pool, core::Handle<Thing>{}) == nullptr);
	core::Handle<Thing> a = core::AllocateHandle(pool);
	CHECK(!core::IsNullHandle(a));
	CHECK(core::IsNullHandle(core::AllocateHandle(pool)));
	CHECK(pool.m_Slots.m_Count == 1);
	core::DestroyHandlePool(pool);
}

TEST_CASE("HandleGenerationWrapPermanentlyRetiresSlot")
{
	core::HandlePool<Thing> pool = core::CreateHandlePool<Thing>(1, core::HeapAllocator());
	pool.m_Slots.m_Rows[0].m_Generation = 0xffffffffu;
	core::Handle<Thing> a = core::AllocateHandle(pool);
	CHECK(core::FreeHandle(pool, a));
	CHECK(pool.m_Slots.m_Rows[0].m_Generation == 0);
	CHECK(pool.m_Slots.m_Rows[0].m_NextFreeOrState == core::SLOT_STATE_EXHAUSTED);
	CHECK(core::IsNullHandle(core::AllocateHandle(pool)));
	CHECK(!core::IsSlotLive(pool.m_Slots, a.m_Index, a.m_Generation));
	core::DestroyHandlePool(pool);
}

TEST_CASE("HandleIsEightBytes")
{
	static_assert(sizeof(core::Handle<Thing>) == 8);
	CHECK(sizeof(core::Handle<Thing>) == 8);
}

TEST_CASE("HandlePoolCreationFailureReturnsEmptyPool")
{
	struct Large
	{
		u8 m_Bytes[1024];
	};

	// 0xffffffff rows of 1 KiB would be 4 TiB. The capacity is above SLOT_MAXIMUM_CAPACITY, so nothing is allocated at all: with
	// an allocator that hands out huge blocks lazily (mimalloc on Linux) the zero fill would otherwise touch the whole block.
	core::AllocationTracker tracker{ .m_Parent = core::HeapAllocator(), .m_Name = "handle pool refusal test" };
	core::HandlePool<Large> pool = core::CreateHandlePool<Large>(0xffffffffu, core::TrackingAllocator(tracker));
	CHECK(core::GetAllocationStats(tracker).m_AllocationCount == 0);
	CHECK(pool.m_Items == nullptr);
	CHECK(pool.m_Slots.m_Capacity == 0);
	CHECK(core::IsNullHandle(core::AllocateHandle(pool)));
	core::DestroyHandlePool(pool);
}

TEST_CASE("HandlePoolGrowRefusesCapacityAboveTheLimitBeforeAllocating")
{
	// One byte per item keeps the refused request at 4 GiB, which a lazily committing allocator grants: without the early
	// refusal the tracker would see that allocation (and the test would hold 4 GiB for a moment).
	struct Small
	{
		u8 m_Byte;
	};

	core::AllocationTracker tracker{ .m_Parent = core::HeapAllocator(), .m_Name = "handle pool grow test" };
	core::HandlePool<Small> pool = core::CreateHandlePool<Small>(4, core::TrackingAllocator(tracker));
	const u64 allocationsBefore = core::GetAllocationStats(tracker).m_AllocationCount;
	CHECK_FALSE(core::GrowHandlePoolCapacity(pool, 0xffffffffu));
	// no 4 GiB request reached the allocator
	CHECK(core::GetAllocationStats(tracker).m_AllocationCount == allocationsBefore);

	CHECK(pool.m_Slots.m_Capacity == 4);
	core::DestroyHandlePool(pool);
}

TEST_CASE("HandlePoolAndSlotTableWithoutAnAllocatorRefuseToGrow")
{
	// What a failed creation returns: empty, behaving as full.
	core::HandlePool<u32> pool;
	CHECK_FALSE(core::GrowHandlePoolCapacity(pool, 4));
	CHECK(pool.m_Slots.m_Capacity == 0);
	CHECK_FALSE(core::GrowSlotTable(pool.m_Slots, 4));
	core::DestroyHandlePool(pool);
}

TEST_CASE("HandlePoolTakesEveryByteFromItsAllocator")
{
	struct Row
	{
		i32 m_Value = 0;
	};

	core::AllocationTracker tracker{ .m_Parent = core::HeapAllocator(), .m_Name = "handle pool test" };
	core::HandlePool<Row> pool = core::CreateHandlePool<Row>(8, core::TrackingAllocator(tracker));
	// the items, the slot table rows and the slot table's live bitset
	CHECK(core::GetAllocationStats(tracker).m_AllocationCount == 3);
	CHECK
	(
		core::GetAllocationStats(tracker).m_LiveBytes ==
		8 * (sizeof(Row) + sizeof(core::SlotRow)) + core::GetSlotBitsetAllocationWords(8) * sizeof(u64)
	);

	const core::Handle<Row> handle = core::AllocateHandle(pool, Row{ .m_Value = 5 });
	CHECK(core::FindHandlePoolItem(pool, handle)->m_Value == 5);
	core::DestroyHandlePool(pool);
	CHECK(core::GetAllocationStats(tracker).m_LiveBytes == 0);
	CHECK(core::ReportLeaks(tracker, false) == 0);
}
