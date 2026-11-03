// engine/core/tests/PoolTests.cpp
// Pool<T>: allocate until full, free, reuse, double free and invalid index.
#include <core/Pool.h>
#include <doctest/doctest.h>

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
    Pool<Item> pool = CreatePool<Item>(3);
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
    Pool<Item> pool = CreatePool<Item>(0);
    CHECK(AllocatePoolSlot(pool) == INVALID_POOL_INDEX);
    DestroyPool(pool);
}
