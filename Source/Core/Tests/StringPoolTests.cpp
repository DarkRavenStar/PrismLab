// Source/Core/Tests/StringPoolTests.cpp
// StringPool: dedupe, stable ids across growth, find without insert, empty string.
#include <cstring>
#include <ostream> // doctest prints a string_view operand through std::ostream; MSVC needs the full type
#include <string>
#include <vector>

#include "doctest/doctest.h"

#include "Core/Study/StringPool.h"
#include "Core/Study/TrackingAllocator.h"

using namespace core;

namespace
{
	// An allocator that never resizes in place and overwrites memory before freeing it, so a read of a buffer that has
	// moved gives visibly wrong bytes.
	constexpr int FREED_MEMORY_BYTE = 0xAA;

	void* AllocateFromHeap(void*, u64 size, u64 alignment)
	{
		return Allocate(HeapAllocator(), size, alignment);
	}

	bool RefuseResize(void*, void*, u64, u64, u64)
	{
		return false;
	}

	void OverwriteAndFree(void*, void* memory, u64 size, u64 alignment)
	{
		std::memset(memory, FREED_MEMORY_BYTE, static_cast<size_t>(size));
		Free(HeapAllocator(), memory, size, alignment);
	}

	constexpr AllocatorFunctions MOVING_FUNCTIONS =
	{
		.m_Allocate = AllocateFromHeap,
		.m_Resize = RefuseResize,
		.m_Free = OverwriteAndFree,
	};
} // namespace

TEST_CASE("StringPoolInternsEqualTextOnce")
{
	StringPool pool = CreateStringPool(4096, HeapAllocator());
	const StringPoolID alphaId = InternString(pool, "alpha");
	const StringPoolID betaId = InternString(pool, "beta");
	CHECK((alphaId.m_Value != 0 && alphaId != betaId));
	CHECK(InternString(pool, "alpha") == alphaId);
	CHECK(GetStringView(pool, betaId) == "beta");
	CHECK(pool.m_StringCount == 2);
	CHECK(FindString(pool, "gamma").m_Value == 0);
	CHECK(FindString(pool, "beta") == betaId);
	CHECK(pool.m_StringCount == 2); // find never adds
	DestroyStringPool(pool);
}

TEST_CASE("StringPoolEmptyString")
{
	StringPool pool = CreateStringPool(4096, HeapAllocator());
	const StringPoolID emptyId = InternString(pool, "");
	CHECK(emptyId.m_Value == 0);
	CHECK(GetStringView(pool, emptyId).empty());
	DestroyStringPool(pool);
}

TEST_CASE("StringPoolGrowsAndKeepsIds")
{
	StringPool pool = CreateStringPool(16, HeapAllocator());
	constexpr int STRING_COUNT = 2000;
	std::vector<StringPoolID> ids;

	for (int i = 0; i < STRING_COUNT; ++i)
	{
		ids.push_back(InternString(pool, "name_" + std::to_string(i)));
	}

	bool allMatch = true;

	for (int i = 0; i < STRING_COUNT; ++i)
	{
		allMatch = allMatch && GetStringView(pool, ids[i]) == "name_" + std::to_string(i);
		allMatch = allMatch && InternString(pool, "name_" + std::to_string(i)) == ids[i];
	}

	CHECK(allMatch);
	CHECK(pool.m_StringCount == STRING_COUNT);
	DestroyStringPool(pool);
}

TEST_CASE("StringPoolInternsTextWithEmbeddedNulOnce")
{
	StringPool pool = CreateStringPool(4096, HeapAllocator());
	const std::string_view text("a\0b", 3);
	const StringPoolID first = InternString(pool, text);
	const StringPoolID second = InternString(pool, text);
	CHECK(first == second);
	CHECK(pool.m_StringCount == 1);
	CHECK(GetStringView(pool, first) == text);
	// "a" is a prefix of "a\0b" up to the NUL: it must stay a different string.
	const StringPoolID prefix = InternString(pool, "a");
	CHECK(prefix != first);
	CHECK(GetStringView(pool, prefix) == "a");
	DestroyStringPool(pool);
}

TEST_CASE("StringPoolInternsAViewOfItsOwnTextWhileGrowing")
{
	StringPool pool =
		CreateStringPool(16, Allocator{ .m_Context = nullptr, .m_Functions = &MOVING_FUNCTIONS });

	const StringPoolID whole = InternString(pool, "abcdefghij"); // fills the 16 bytes exactly
	REQUIRE(pool.m_UsedCharacterCount == pool.m_CharacterCapacity);
	const StringPoolID tail = InternString(pool, GetStringView(pool, whole).substr(1));
	CHECK(GetStringView(pool, tail) == "bcdefghij");
	CHECK(GetStringView(pool, whole) == "abcdefghij");
	CHECK(FindString(pool, "bcdefghij") == tail);
	DestroyStringPool(pool);
}

TEST_CASE("StringPoolRefusesTextTooLongForItsOffsets")
{
	if constexpr (sizeof(size_t) > 4)
	{
		StringPool pool = CreateStringPool(4096, HeapAllocator());
		char dummy = 'x';
		// Never read: the size check comes before hashing. Offsets are 32 bits, so 4 GiB cannot be stored.
		const std::string_view tooLong(&dummy, static_cast<size_t>(0x100000000ull));
		CHECK(InternString(pool, tooLong) == StringPoolID{});
		CHECK(FindString(pool, tooLong) == StringPoolID{});
		CHECK(pool.m_StringCount == 0);
		DestroyStringPool(pool);
	}
}

TEST_CASE("StringPoolGrowsAndFreesThroughItsAllocator")
{
	AllocationTracker tracker{ .m_Parent = HeapAllocator(), .m_Name = "string pool test" };
	StringPool pool = CreateStringPool(16, TrackingAllocator(tracker));

	for (u32 i = 0; i < 500; ++i) // forces both the character buffer and the slot table to grow
	{
		const std::string text = "string number " + std::to_string(i);
		CHECK(InternString(pool, text).m_Value != 0);
	}
	CHECK(pool.m_StringCount == 500);
	// one character buffer, one slot table, nothing else
	CHECK(GetAllocationStats(tracker).m_LiveCount == 2);

	DestroyStringPool(pool);
	CHECK(GetAllocationStats(tracker).m_LiveBytes == 0);
	CHECK(ReportLeaks(tracker, false) == 0);
}
