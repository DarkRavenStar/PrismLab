// engine/core/tests/ArenaTests.cpp
// Arena: alignment, zeroing, exhaustion, mark/rewind, wrapped buffers and string copies.
#include <cstring>

#include "doctest/doctest.h"

#include "core/Arena.h"

using namespace core;

TEST_CASE("AllocateFromArenaAlignsAndZeroes")
{
    Arena arena = CreateArena(HeapAllocator(), 256);
    u8* bytes = static_cast<u8*>(AllocateFromArena(arena, 3, 1));
    u32* words = AllocateArrayFromArena<u32>(arena, 4);
    REQUIRE((bytes && words));
    CHECK(reinterpret_cast<u64>(words) % alignof(u32) == 0);
    CHECK((words[0] == 0 && words[3] == 0));
    DestroyArena(arena);
    CHECK(arena.m_Base == nullptr);
}

TEST_CASE("ArenaReturnsNullWhenFull")
{
    Arena arena = CreateArena(HeapAllocator(), 64);
    CHECK(AllocateFromArena(arena, 64, 1) != nullptr);
    CHECK(AllocateFromArena(arena, 1, 1) == nullptr);
    CHECK(AllocateFromArena(arena, ~0ull, 1) == nullptr);
    DestroyArena(arena);
}

TEST_CASE("ArenaRewindAndReset")
{
    Arena arena = CreateArena(HeapAllocator(), 128);
    AllocateFromArena(arena, 16, 1);
    const u64 mark = GetArenaMark(arena);
    u8* scratch = static_cast<u8*>(AllocateFromArena(arena, 32, 1));
    std::memset(scratch, 0xAB, 32);
    RewindArena(arena, mark);
    CHECK(arena.m_UsedSize == mark);
    u8* reused = static_cast<u8*>(AllocateFromArena(arena, 32, 1));
    CHECK((reused == scratch && reused[0] == 0));  // reused and re-zeroed
    ResetArena(arena);
    CHECK((arena.m_UsedSize == 0 && GetArenaRemainingSize(arena) == 128));
    DestroyArena(arena);
}

TEST_CASE("ArenaFromBufferAndCopyString")
{
    alignas(16) u8 buffer[64];
    Arena arena = CreateArenaFromBuffer(buffer, sizeof(buffer));
    char* copy = CopyStringToArena(arena, "hello world", 5);
    REQUIRE(copy);
    CHECK(std::strcmp(copy, "hello") == 0);
    DestroyArena(arena);  // does not free the stack buffer
    CHECK(arena.m_Base == nullptr);
}

TEST_CASE("AllocateArrayFromArenaRefusesOverflowingCount")
{
    Arena arena = CreateArena(HeapAllocator(), 256);
    // 8 bytes per element: this count makes sizeof(T) * count wrap around to 16, a size the arena can serve.
    // Without the overflow check the caller would get 16 bytes for 2^61 + 2 elements.
    const u64 wrappingCount = (~0ull / sizeof(u64)) + 2;
    CHECK(AllocateArrayFromArena<u64>(arena, wrappingCount) == nullptr);
    CHECK(arena.m_UsedSize == 0);  // the refused request took nothing
    DestroyArena(arena);
}
