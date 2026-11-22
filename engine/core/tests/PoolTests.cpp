// engine/core/tests/PoolTests.cpp
// Pool<T>: allocate until full, free, reuse, double free and invalid index.
#include "doctest/doctest.h"

#include "core/study/Pool.h"
#include "core/study/TrackingAllocator.h"

using namespace core;

namespace
{
struct Item
{
    i32 m_Value = 7;
};
}  // namespace

TEST_CASE("PoolAllocateFreeAndReuseSlot")
{
    Pool<Item> pool = CreatePool<Item>(3, HeapAllocator());
    const u32 firstIndex = AllocatePoolSlot(pool);
    const u32 secondIndex = AllocatePoolSlot(pool);
    const u32 thirdIndex = AllocatePoolSlot(pool);
    CHECK(pool.m_Count == 3);
    CHECK((firstIndex != secondIndex && secondIndex != thirdIndex && firstIndex != thirdIndex));
    CHECK(AllocatePoolSlot(pool) == INVALID_POOL_INDEX);
    CHECK(GetPoolItem(pool, secondIndex).m_Value == 7);  // value-initialised by the default member initialiser
    GetPoolItem(pool, secondIndex).m_Value = 99;
    CHECK(FreePoolSlot(pool, secondIndex));
    CHECK(!FreePoolSlot(pool, secondIndex));  // double free is refused
    CHECK(!IsPoolSlotUsed(pool, secondIndex));
    const u32 reusedIndex = AllocatePoolSlot(pool);
    CHECK((reusedIndex == secondIndex && GetPoolItem(pool, reusedIndex).m_Value == 7));  // slot reused and reset
    CHECK(!FreePoolSlot(pool, 100));
    DestroyPool(pool);
}

TEST_CASE("PoolZeroCapacity")
{
    Pool<Item> pool = CreatePool<Item>(0, HeapAllocator());
    CHECK(AllocatePoolSlot(pool) == INVALID_POOL_INDEX);
    DestroyPool(pool);
}

TEST_CASE("PoolConstGetItemReadsTheSlot")
{
    // Instantiates the const overload of GetPoolItem, which did not compile while nothing used it.
    Pool<Item> pool = CreatePool<Item>(2, HeapAllocator());
    const u32 index = AllocatePoolSlot(pool);
    GetPoolItem(pool, index).m_Value = 41;
    const Pool<Item>& constPool = pool;
    CHECK(GetPoolItem(constPool, index).m_Value == 41);
    DestroyPool(pool);
}

TEST_CASE("PoolCreationFailureReturnsEmptyPool")
{
    // 4 billion slots of 1 KiB is 4 TiB, above POOL_MAXIMUM_CAPACITY: refused before any allocation (a heap that hands out huge
    // blocks lazily, mimalloc on Linux, would otherwise be filled with zeros until the machine ran out of memory).
    struct Large
    {
        u8 m_Bytes[1024];
    };
    AllocationTracker tracker{ .m_Parent = HeapAllocator(), .m_Name = "pool refusal test" };
    Pool<Large> pool = CreatePool<Large>(0xffffffffu, TrackingAllocator(tracker));
    CHECK(GetAllocationStats(tracker).m_AllocationCount == 0);
    CHECK(pool.m_Items == nullptr);
    CHECK(pool.m_Capacity == 0);
    CHECK(AllocatePoolSlot(pool) == INVALID_POOL_INDEX);  // an empty pool behaves as a full one
    DestroyPool(pool);
}

TEST_CASE("PoolTakesEveryByteFromItsAllocator")
{
    AllocationTracker tracker{ .m_Parent = HeapAllocator(), .m_Name = "pool test" };
    Pool<Item> pool = CreatePool<Item>(10, TrackingAllocator(tracker));
    const u64 expectedBytes = 10 * (sizeof(Item) + sizeof(u32) + sizeof(u8));
    CHECK(GetAllocationStats(tracker).m_AllocationCount == 3);  // items, free links, in-use flags
    CHECK(GetAllocationStats(tracker).m_LiveBytes == expectedBytes);
    CHECK(AllocatePoolSlot(pool) != INVALID_POOL_INDEX);
    DestroyPool(pool);
    CHECK(GetAllocationStats(tracker).m_LiveBytes == 0);
    CHECK(GetAllocationStats(tracker).m_FreeCount == 3);
    CHECK(ReportLeaks(tracker, false) == 0);
}

TEST_CASE("PoolOutOfMemoryFromItsAllocatorGivesAnEmptyPool")
{
    // A parent that refuses everything: creation must hand back the empty pool, with nothing leaked.
    constexpr AllocatorFunctions REFUSE = {
        .m_Allocate = [](void*, u64, u64) -> void* { return nullptr; },
        .m_Resize = [](void*, void*, u64, u64, u64) { return false; },
        .m_Free = [](void*, void*, u64, u64) {},
    };
    Pool<Item> pool = CreatePool<Item>(4, Allocator{ .m_Context = nullptr, .m_Functions = &REFUSE });
    CHECK(pool.m_Items == nullptr);
    CHECK(pool.m_Capacity == 0);
    CHECK(AllocatePoolSlot(pool) == INVALID_POOL_INDEX);
    DestroyPool(pool);
}
