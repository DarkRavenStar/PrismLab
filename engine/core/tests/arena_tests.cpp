// engine/core/tests/arena_tests.cpp
// Arena: alignment, zeroing, exhaustion, mark/rewind, wrapped buffers and string copies.
#include <cstring>

#include <core/arena.h>
#include <doctest/doctest.h>

using namespace core;

TEST_CASE("ArenaAllocAlignsAndZeroes")
{
    Arena arena = ArenaCreate(256);
    u8* a = static_cast<u8*>(ArenaAlloc(arena, 3, 1));
    u32* b = ArenaAllocArray<u32>(arena, 4);
    REQUIRE((a && b));
    CHECK(reinterpret_cast<u64>(b) % alignof(u32) == 0);
    CHECK((b[0] == 0 && b[3] == 0));
    ArenaDestroy(arena);
    CHECK(arena.base == nullptr);
}

TEST_CASE("ArenaReturnsNullWhenFull")
{
    Arena arena = ArenaCreate(64);
    CHECK(ArenaAlloc(arena, 64, 1) != nullptr);
    CHECK(ArenaAlloc(arena, 1, 1) == nullptr);
    CHECK(ArenaAlloc(arena, ~0ull, 1) == nullptr);
    ArenaDestroy(arena);
}

TEST_CASE("ArenaRewindAndReset")
{
    Arena arena = ArenaCreate(128);
    ArenaAlloc(arena, 16, 1);
    const u64 mark = ArenaMark(arena);
    u8* scratch = static_cast<u8*>(ArenaAlloc(arena, 32, 1));
    std::memset(scratch, 0xAB, 32);
    ArenaRewind(arena, mark);
    CHECK(arena.used == mark);
    u8* again = static_cast<u8*>(ArenaAlloc(arena, 32, 1));
    CHECK((again == scratch && again[0] == 0));  // reused and re-zeroed
    ArenaReset(arena);
    CHECK((arena.used == 0 && ArenaRemaining(arena) == 128));
    ArenaDestroy(arena);
}

TEST_CASE("ArenaFromBufferAndCopyString")
{
    alignas(16) u8 buffer[64];
    Arena arena = ArenaFromBuffer(buffer, sizeof(buffer));
    char* copy = ArenaCopyString(arena, "hello world", 5);
    REQUIRE(copy);
    CHECK(std::strcmp(copy, "hello") == 0);
    ArenaDestroy(arena);  // does not free the stack buffer
    CHECK(arena.base == nullptr);
}
