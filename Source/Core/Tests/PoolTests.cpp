// Source/Core/Tests/PoolTests.cpp
// Pool<T>: allocate until full, free, reuse, double free and invalid index.

#include "doctest/doctest.h"

#include "Core/Study/Pool.h"
#include "Core/TrackingAllocator.h"

namespace
{
	struct Item
	{
		i32 m_Value = 7;
	};
}  // namespace

TEST_CASE("PoolAllocateFreeAndReuseSlot")
{
	core::Pool<Item> pool = core::CreatePool<Item>(3, core::HeapAllocator());
	const u32 firstIndex = core::AllocatePoolSlot(pool);
	const u32 secondIndex = core::AllocatePoolSlot(pool);
	const u32 thirdIndex = core::AllocatePoolSlot(pool);
	CHECK(pool.m_Count == 3);
	CHECK((firstIndex != secondIndex && secondIndex != thirdIndex && firstIndex != thirdIndex));
	CHECK(core::AllocatePoolSlot(pool) == core::INVALID_POOL_INDEX);
	// value-initialised by the default member initialiser
	CHECK(core::GetPoolItem(pool, secondIndex).m_Value == 7);

	core::GetPoolItem(pool, secondIndex).m_Value = 99;
	CHECK(core::FreePoolSlot(pool, secondIndex));
	CHECK(!core::FreePoolSlot(pool, secondIndex));  // double free is refused
	CHECK(!core::IsPoolSlotUsed(pool, secondIndex));
	const u32 reusedIndex = core::AllocatePoolSlot(pool);
	// slot reused and reset
	CHECK((reusedIndex == secondIndex && core::GetPoolItem(pool, reusedIndex).m_Value == 7));

	CHECK(!core::FreePoolSlot(pool, 100));
	core::DestroyPool(pool);
}

TEST_CASE("PoolZeroCapacity")
{
	core::Pool<Item> pool = core::CreatePool<Item>(0, core::HeapAllocator());
	CHECK(core::AllocatePoolSlot(pool) == core::INVALID_POOL_INDEX);
	core::DestroyPool(pool);
}

TEST_CASE("PoolConstGetItemReadsTheSlot")
{
	// Instantiates the const overload of GetPoolItem, which did not compile while nothing used it.
	core::Pool<Item> pool = core::CreatePool<Item>(2, core::HeapAllocator());
	const u32 index = core::AllocatePoolSlot(pool);
	core::GetPoolItem(pool, index).m_Value = 41;
	const core::Pool<Item>& constPool = pool;
	CHECK(core::GetPoolItem(constPool, index).m_Value == 41);
	core::DestroyPool(pool);
}

TEST_CASE("PoolCreationFailureReturnsEmptyPool")
{
	// 4 billion slots of 1 KiB is 4 TiB, above POOL_MAXIMUM_CAPACITY: refused before any allocation (a heap that hands out huge
	// blocks lazily, mimalloc on Linux, would otherwise be filled with zeros until the machine ran out of memory).
	struct Large
	{
		u8 m_Bytes[1024];
	};

	core::AllocationTracker tracker{ .m_Parent = core::HeapAllocator(), .m_Name = "pool refusal test" };
	core::Pool<Large> pool = core::CreatePool<Large>(0xffffffffu, core::TrackingAllocator(tracker));
	CHECK(core::GetAllocationStats(tracker).m_AllocationCount == 0);
	CHECK(pool.m_Items == nullptr);
	CHECK(pool.m_Capacity == 0);
	CHECK(core::AllocatePoolSlot(pool) == core::INVALID_POOL_INDEX); // an empty pool behaves as a full one
	core::DestroyPool(pool);
}

TEST_CASE("PoolTakesEveryByteFromItsAllocator")
{
	core::AllocationTracker tracker{ .m_Parent = core::HeapAllocator(), .m_Name = "pool test" };
	core::Pool<Item> pool = core::CreatePool<Item>(10, core::TrackingAllocator(tracker));
	const u64 expectedBytes = 10 * (sizeof(Item) + sizeof(u32) + sizeof(u8));
	CHECK(core::GetAllocationStats(tracker).m_AllocationCount == 3); // items, free links, in-use flags
	CHECK(core::GetAllocationStats(tracker).m_LiveBytes == expectedBytes);
	CHECK(core::AllocatePoolSlot(pool) != core::INVALID_POOL_INDEX);
	core::DestroyPool(pool);
	CHECK(core::GetAllocationStats(tracker).m_LiveBytes == 0);
	CHECK(core::GetAllocationStats(tracker).m_FreeCount == 3);
	CHECK(core::ReportLeaks(tracker, false) == 0);
}

TEST_CASE("PoolOutOfMemoryFromItsAllocatorGivesAnEmptyPool")
{
	// A parent that refuses everything: creation must hand back the empty pool, with nothing leaked.
	constexpr core::AllocatorFunctions REFUSE =
	{
		.m_Allocate = [](void*, u64, u64) -> void*
		{
			return nullptr;
		},
		.m_Resize =
			[](void*, void*, u64, u64, u64)
		{
			return false;
		},
		.m_Free =
			[](void*, void*, u64, u64)
		{
		},
	};

	core::Pool<Item> pool = core::CreatePool<Item>(4, core::Allocator{ .m_Context = nullptr, .m_Functions = &REFUSE });

	CHECK(pool.m_Items == nullptr);
	CHECK(pool.m_Capacity == 0);
	CHECK(core::AllocatePoolSlot(pool) == core::INVALID_POOL_INDEX);
	core::DestroyPool(pool);
}
