// engine/core/tests/HandlePoolTests.cpp
// HandlePool<T>: stale handles fail after free, generations advance, full pool returns a null handle.
#include <core/HandlePool.h>
#include <doctest/doctest.h>

using namespace core;

namespace
{
struct Thing
{
    i32 m_Id = 0;
};
}  // namespace

TEST_CASE("HandleLifecycle")
{
    HandlePool<Thing> pool = CreateHandlePool<Thing>(2);
    Handle<Thing> firstHandle = AllocateHandle(pool, Thing{ .m_Id = 11 });
    REQUIRE(!IsInvalidHandle(firstHandle));
    CHECK(FindHandlePoolItem(pool, firstHandle)->m_Id == 11);
    CHECK(FreeHandle(pool, firstHandle));
    CHECK(FindHandlePoolItem(pool, firstHandle) == nullptr);  // stale
    CHECK(!FreeHandle(pool, firstHandle));
    Handle<Thing> secondHandle = AllocateHandle(pool, Thing{ .m_Id = 22 });
    CHECK((secondHandle.m_Index == firstHandle.m_Index && secondHandle.m_Generation == firstHandle.m_Generation + 1));
    CHECK((FindHandlePoolItem(pool, firstHandle) == nullptr && FindHandlePoolItem(pool, secondHandle)->m_Id == 22));
    DestroyHandlePool(pool);
}

TEST_CASE("HandlePoolFullReturnsInvalidHandle")
{
    HandlePool<Thing> pool = CreateHandlePool<Thing>(1);
    CHECK(IsInvalidHandle(Handle<Thing>{}));
    CHECK(FindHandlePoolItem(pool, Handle<Thing>{}) == nullptr);
    Handle<Thing> a = AllocateHandle(pool);
    CHECK(!IsInvalidHandle(a));
    CHECK(IsInvalidHandle(AllocateHandle(pool)));
    CHECK(pool.m_Count == 1);
    DestroyHandlePool(pool);
}

TEST_CASE("HandleGenerationWrapSkipsZero")
{
    HandlePool<Thing> pool = CreateHandlePool<Thing>(1);
    pool.m_Generations[0] = 0xffffffffu;
    Handle<Thing> a = AllocateHandle(pool);
    CHECK(FreeHandle(pool, a));
    CHECK(pool.m_Generations[0] == 1);  // wrapped past 0, which means "null"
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
    HandlePool<Large> pool = CreateHandlePool<Large>(0xffffffffu);  // 4 TiB: the allocation fails
    CHECK(pool.m_Items == nullptr);
    CHECK(pool.m_Capacity == 0);
    CHECK(IsInvalidHandle(AllocateHandle(pool)));
    DestroyHandlePool(pool);
}
