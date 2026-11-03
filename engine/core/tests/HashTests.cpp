// engine/core/tests/HashTests.cpp
// FNV-1a known vectors (32 and 64 bit), constexpr use and the raw-bytes overload.
#include <core/Hash.h>
#include <doctest/doctest.h>

using namespace core;

TEST_CASE("Fnv1a32KnownVectors")
{
    CHECK(Fnv1a32("") == 0x811c9dc5u);
    CHECK(Fnv1a32("a") == 0xe40c292cu);
    CHECK(Fnv1a32("foobar") == 0xbf9cf968u);
}

TEST_CASE("Fnv1a64KnownVectors")
{
    CHECK(Fnv1a64("") == 0xcbf29ce484222325ull);
    CHECK(Fnv1a64("a") == 0xaf63dc4c8601ec8cull);
    CHECK(Fnv1a64("foobar") == 0x85944171f73967e8ull);
}

TEST_CASE("Fnv1aIsConstexprAndBytesMatch")
{
    constexpr u32 compileTimeHash = Fnv1a32("foobar");
    static_assert(compileTimeHash == 0xbf9cf968u);
    const char bytes[] = { 'f', 'o', 'o', 'b', 'a', 'r' };
    CHECK(Fnv1a32(bytes, sizeof(bytes)) == compileTimeHash);
    CHECK(Fnv1a64(bytes, sizeof(bytes)) == Fnv1a64("foobar"));
}
