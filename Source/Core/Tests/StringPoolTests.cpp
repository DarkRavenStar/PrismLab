// Source/Core/Tests/StringPoolTests.cpp
// StringPool: dedupe, stable ids across growth, find without insert, empty string.

#include <cstring>
#include <ostream> // IWYU pragma: keep, doctest prints a string_view operand through std::ostream; MSVC needs the full type
#include <string>
#include <vector>

#include "doctest/doctest.h"

#include "Core/Study/StringPool.h"
#include "Core/TrackingAllocator.h"

namespace
{
	// An allocator that never resizes in place and overwrites memory before freeing it, so a read of a buffer that has
	// moved gives visibly wrong bytes.
	constexpr int FREED_MEMORY_BYTE = 0xAA;

	void* AllocateFromHeap(void*, u64 size, u64 alignment)
	{
		return core::Allocate(core::HeapAllocator(), size, alignment);
	}

	bool RefuseResize(void*, void*, u64, u64, u64)
	{
		return false;
	}

	void OverwriteAndFree(void*, void* memory, u64 size, u64 alignment)
	{
		std::memset(memory, FREED_MEMORY_BYTE, static_cast<size_t>(size));
		core::Free(core::HeapAllocator(), memory, size, alignment);
	}

	constexpr core::AllocatorFunctions MOVING_FUNCTIONS =
	{
		.m_Allocate = AllocateFromHeap,
		.m_Resize = RefuseResize,
		.m_Free = OverwriteAndFree,
	};
} // namespace

TEST_CASE("StringPoolInternsEqualTextOnce")
{
	core::StringPool pool = core::CreateStringPool(4096, core::HeapAllocator());
	const core::StringPoolID alphaId = core::InternString(pool, "alpha");
	const core::StringPoolID betaId = core::InternString(pool, "beta");
	CHECK((alphaId.m_Value != 0 && alphaId != betaId));
	CHECK(core::InternString(pool, "alpha") == alphaId);
	CHECK(core::GetStringView(pool, betaId) == "beta");
	CHECK(pool.m_StringCount == 2);
	CHECK(core::FindString(pool, "gamma").m_Value == 0);
	CHECK(core::FindString(pool, "beta") == betaId);
	CHECK(pool.m_StringCount == 2); // find never adds
	core::DestroyStringPool(pool);
}

TEST_CASE("StringPoolEmptyString")
{
	core::StringPool pool = core::CreateStringPool(4096, core::HeapAllocator());
	const core::StringPoolID emptyId = core::InternString(pool, "");
	CHECK(emptyId.m_Value == 0);
	CHECK(core::GetStringView(pool, emptyId).empty());
	core::DestroyStringPool(pool);
}

TEST_CASE("StringPoolGrowsAndKeepsIds")
{
	core::StringPool pool = core::CreateStringPool(16, core::HeapAllocator());
	constexpr int STRING_COUNT = 2000;
	std::vector<core::StringPoolID> ids;

	for (int i = 0; i < STRING_COUNT; ++i)
	{
		ids.push_back(core::InternString(pool, "name_" + std::to_string(i)));
	}

	bool allMatch = true;

	for (int i = 0; i < STRING_COUNT; ++i)
	{
		allMatch = allMatch && core::GetStringView(pool, ids[i]) == "name_" + std::to_string(i);
		allMatch = allMatch && core::InternString(pool, "name_" + std::to_string(i)) == ids[i];
	}

	CHECK(allMatch);
	CHECK(pool.m_StringCount == STRING_COUNT);
	core::DestroyStringPool(pool);
}

TEST_CASE("StringPoolInternsTextWithEmbeddedNulOnce")
{
	core::StringPool pool = core::CreateStringPool(4096, core::HeapAllocator());
	const std::string_view text("a\0b", 3);
	const core::StringPoolID first = core::InternString(pool, text);
	const core::StringPoolID second = core::InternString(pool, text);
	CHECK(first == second);
	CHECK(pool.m_StringCount == 1);
	CHECK(core::GetStringView(pool, first) == text);
	// "a" is a prefix of "a\0b" up to the NUL: it must stay a different string.
	const core::StringPoolID prefix = core::InternString(pool, "a");
	CHECK(prefix != first);
	CHECK(core::GetStringView(pool, prefix) == "a");
	core::DestroyStringPool(pool);
}

TEST_CASE("StringPoolInternsAViewOfItsOwnTextWhileGrowing")
{
	core::StringPool pool =
		core::CreateStringPool(16, core::Allocator{ .m_Context = nullptr, .m_Functions = &MOVING_FUNCTIONS });

	const core::StringPoolID whole = core::InternString(pool, "abcdefghij"); // fills the 16 bytes exactly
	REQUIRE(pool.m_UsedCharacterCount == pool.m_CharacterCapacity);
	const core::StringPoolID tail = core::InternString(pool, core::GetStringView(pool, whole).substr(1));
	CHECK(core::GetStringView(pool, tail) == "bcdefghij");
	CHECK(core::GetStringView(pool, whole) == "abcdefghij");
	CHECK(core::FindString(pool, "bcdefghij") == tail);
	core::DestroyStringPool(pool);
}

TEST_CASE("StringPoolRefusesTextTooLongForItsOffsets")
{
	if constexpr (sizeof(size_t) > 4)
	{
		core::StringPool pool = core::CreateStringPool(4096, core::HeapAllocator());
		char dummy = 'x';
		// Never read: the size check comes before hashing. Offsets are 32 bits, so 4 GiB cannot be stored.
		const std::string_view tooLong(&dummy, static_cast<size_t>(0x100000000ull));
		CHECK(core::InternString(pool, tooLong) == core::StringPoolID{});
		CHECK(core::FindString(pool, tooLong) == core::StringPoolID{});
		CHECK(pool.m_StringCount == 0);
		core::DestroyStringPool(pool);
	}
}

TEST_CASE("StringPoolGrowsAndFreesThroughItsAllocator")
{
	core::AllocationTracker tracker{ .m_Parent = core::HeapAllocator(), .m_Name = "string pool test" };
	core::StringPool pool = core::CreateStringPool(16, core::TrackingAllocator(tracker));

	for (u32 i = 0; i < 500; ++i) // forces both the character buffer and the slot table to grow
	{
		const std::string text = "string number " + std::to_string(i);
		CHECK(core::InternString(pool, text).m_Value != 0);
	}
	CHECK(pool.m_StringCount == 500);
	// one character buffer, one slot table, nothing else
	CHECK(core::GetAllocationStats(tracker).m_LiveCount == 2);

	core::DestroyStringPool(pool);
	CHECK(core::GetAllocationStats(tracker).m_LiveBytes == 0);
	CHECK(core::ReportLeaks(tracker, false) == 0);
}
