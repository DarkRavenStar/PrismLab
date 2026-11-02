// engine/core/tests/handle_pool_tests.cpp
// HandlePool<T>: stale handles fail after free, generations advance, full pool returns a null handle.
#include <core/handle_pool.h>
#include <doctest/doctest.h>

using namespace core;

namespace
{
struct Thing
{
    i32 id = 0;
};
}  // namespace

TEST_CASE("HandleLifecycle")
{
    HandlePool<Thing> pool = HandlePoolCreate<Thing>(2);
    Handle<Thing> a = HandleAlloc(pool, Thing{ .id = 11 });
    REQUIRE(!HandleIsNull(a));
    CHECK(HandleGet(pool, a)->id == 11);
    CHECK(HandleFree(pool, a));
    CHECK(HandleGet(pool, a) == nullptr);  // stale
    CHECK(!HandleFree(pool, a));
    Handle<Thing> b = HandleAlloc(pool, Thing{ .id = 22 });
    CHECK((b.index == a.index && b.generation == a.generation + 1));
    CHECK((HandleGet(pool, a) == nullptr && HandleGet(pool, b)->id == 22));
    HandlePoolDestroy(pool);
}

TEST_CASE("HandleFullAndNull")
{
    HandlePool<Thing> pool = HandlePoolCreate<Thing>(1);
    CHECK(HandleIsNull(Handle<Thing>{}));
    CHECK(HandleGet(pool, Handle<Thing>{}) == nullptr);
    Handle<Thing> a = HandleAlloc(pool);
    CHECK(!HandleIsNull(a));
    CHECK(HandleIsNull(HandleAlloc(pool)));
    CHECK(pool.count == 1);
    HandlePoolDestroy(pool);
}

TEST_CASE("HandleGenerationWrapSkipsZero")
{
    HandlePool<Thing> pool = HandlePoolCreate<Thing>(1);
    pool.generations[0] = 0xffffffffu;
    Handle<Thing> a = HandleAlloc(pool);
    CHECK(HandleFree(pool, a));
    CHECK(pool.generations[0] == 1);  // wrapped past 0, which means "null"
    HandlePoolDestroy(pool);
}

TEST_CASE("HandleIsEightBytes")
{
    static_assert(sizeof(Handle<Thing>) == 8);
    CHECK(sizeof(Handle<Thing>) == 8);
}
