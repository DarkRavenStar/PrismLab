// engine/core/tests/HandlePoolTests.cpp
// HandlePool<T>: stale handles fail after free, generations advance, full pool returns a null handle.
#include <core/HandlePool.h>
#include <core/TrackingAllocator.h>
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
    REQUIRE(!IsNullHandle(firstHandle));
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
    CHECK(IsNullHandle(Handle<Thing>{}));
    CHECK(FindHandlePoolItem(pool, Handle<Thing>{}) == nullptr);
    Handle<Thing> a = AllocateHandle(pool);
    CHECK(!IsNullHandle(a));
    CHECK(IsNullHandle(AllocateHandle(pool)));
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
    CHECK(IsNullHandle(AllocateHandle(pool)));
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
    CHECK(GetAllocationStats(tracker).m_AllocationCount == 4);  // items, generations, free links, in-use flags
    CHECK(GetAllocationStats(tracker).m_LiveBytes == 8 * (sizeof(Row) + 2 * sizeof(u32) + sizeof(u8)));
    const Handle<Row> handle = AllocateHandle(pool, Row{ .m_Value = 5 });
    CHECK(FindHandlePoolItem(pool, handle)->m_Value == 5);
    DestroyHandlePool(pool);
    CHECK(GetAllocationStats(tracker).m_LiveBytes == 0);
    CHECK(ReportLeaks(tracker, false) == 0);
}
