// engine/core/tests/pool_tests.cpp
// Pool<T>: allocate until full, free, reuse, double free and invalid index.
#include <core/pool.h>
#include <doctest/doctest.h>

using namespace core;

namespace
{
struct Item
{
    i32 value = 7;
};
}  // namespace

TEST_CASE("PoolAllocFreeReuse")
{
    Pool<Item> pool = PoolCreate<Item>(3);
    const u32 a = PoolAlloc(pool);
    const u32 b = PoolAlloc(pool);
    const u32 c = PoolAlloc(pool);
    CHECK(pool.count == 3);
    CHECK((a != b && b != c && a != c));
    CHECK(PoolAlloc(pool) == POOL_INVALID_INDEX);
    CHECK(PoolAt(pool, b).value == 7);  // value-initialised by the default member initialiser
    PoolAt(pool, b).value = 99;
    CHECK(PoolFree(pool, b));
    CHECK(!PoolFree(pool, b));  // double free is refused
    CHECK(!PoolIsUsed(pool, b));
    const u32 d = PoolAlloc(pool);
    CHECK((d == b && PoolAt(pool, d).value == 7));  // slot reused and reset
    CHECK(!PoolFree(pool, 100));
    PoolDestroy(pool);
}

TEST_CASE("PoolZeroCapacity")
{
    Pool<Item> pool = PoolCreate<Item>(0);
    CHECK(PoolAlloc(pool) == POOL_INVALID_INDEX);
    PoolDestroy(pool);
}
