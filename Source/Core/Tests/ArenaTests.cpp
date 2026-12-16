// Source/Core/Tests/ArenaTests.cpp
// Arena: alignment, zeroing, exhaustion, mark/rewind, wrapped buffers and string copies.

#include <cstring>

#include "doctest/doctest.h"

#include "Core/Arena.h"


TEST_CASE("AllocateFromArenaAlignsAndZeroes")
{
	core::Arena arena = core::CreateArena(core::HeapAllocator(), 256);
	u8* bytes = static_cast<u8*>(core::AllocateFromArena(arena, 3, 1));
	u32* words = core::AllocateArrayFromArena<u32>(arena, 4);
	REQUIRE((bytes && words));
	CHECK(reinterpret_cast<u64>(words) % alignof(u32) == 0);
	CHECK((words[0] == 0 && words[3] == 0));
	core::DestroyArena(arena);
	CHECK(arena.m_Base == nullptr);
}

TEST_CASE("ArenaReturnsNullWhenFull")
{
	core::Arena arena = core::CreateArena(core::HeapAllocator(), 64);
	CHECK(core::AllocateFromArena(arena, 64, 1) != nullptr);
	CHECK(core::AllocateFromArena(arena, 1, 1) == nullptr);
	CHECK(core::AllocateFromArena(arena, ~0ull, 1) == nullptr);
	core::DestroyArena(arena);
}

TEST_CASE("ArenaRewindAndReset")
{
	core::Arena arena = core::CreateArena(core::HeapAllocator(), 128);
	REQUIRE(core::AllocateFromArena(arena, 16, 1) != nullptr);
	const u64 mark = core::GetArenaMark(arena);
	u8* scratch = static_cast<u8*>(core::AllocateFromArena(arena, 32, 1));
	std::memset(scratch, 0xAB, 32);
	core::RewindArena(arena, mark);
	CHECK(arena.m_UsedSize == mark);
	u8* reused = static_cast<u8*>(core::AllocateFromArena(arena, 32, 1));
	CHECK((reused == scratch && reused[0] == 0));  // reused and re-zeroed
	core::ResetArena(arena);
	CHECK((arena.m_UsedSize == 0 && core::GetArenaRemainingSize(arena) == 128));
	core::DestroyArena(arena);
}

TEST_CASE("ArenaFromBufferAndCopyString")
{
	alignas(16) u8 buffer[64];
	core::Arena arena = core::CreateArenaFromBuffer(buffer, sizeof(buffer));
	char* copy = core::CopyStringToArena(arena, "hello world", 5);
	REQUIRE(copy);
	CHECK(std::strcmp(copy, "hello") == 0);
	core::DestroyArena(arena);  // does not free the stack buffer
	CHECK(arena.m_Base == nullptr);
}

TEST_CASE("AllocateArrayFromArenaRefusesOverflowingCount")
{
	core::Arena arena = core::CreateArena(core::HeapAllocator(), 256);
	// 8 bytes per element: this count makes sizeof(T) * count wrap around to 16, a size the arena can serve.
	// Without the overflow check the caller would get 16 bytes for 2^61 + 2 elements.
	const u64 wrappingCount = (~0ull / sizeof(u64)) + 2;
	CHECK(core::AllocateArrayFromArena<u64>(arena, wrappingCount) == nullptr);
	CHECK(arena.m_UsedSize == 0); // the refused request took nothing
	core::DestroyArena(arena);
}
