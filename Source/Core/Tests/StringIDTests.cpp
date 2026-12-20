// Source/Core/Tests/StringIDTests.cpp
// StringID / StringTable: equal text interns once, find never adds, views survive growth, hash collisions resolve to the
// right text, long texts, embedded NULs and clearing.

#include <cstring>
#include <ostream> // doctest prints a string_view operand through std::ostream; MSVC needs the full type
#include <string>
#include <vector>

#include "doctest/doctest.h"

#include "Core/Assert.h"
#include "Core/Hash.h"
#include "Core/StringID.h"
#include "Core/TrackingAllocator.h"

TEST_CASE("StringIDInternsEqualTextOnce")
{
	core::StringTable table;
	const core::StringID alpha = core::InternStringID(table, "alpha");
	const core::StringID beta = core::InternStringID(table, "beta");
	CHECK(!core::IsNullStringID(alpha));
	CHECK(alpha != beta);
	// Text from a different buffer: equal content, same id.
	const std::string alphaCopy = "alpha";
	CHECK(core::InternStringID(table, alphaCopy) == alpha);
	CHECK(core::GetStringIDText(table, beta) == "beta");
	CHECK(core::GetStringIDCount(table) == 2);
	CHECK(sizeof(core::StringID) == 4);
}

TEST_CASE("StringIDFindNeverAdds")
{
	core::StringTable table;
	const core::StringID beta = core::InternStringID(table, "beta");
	CHECK(core::IsNullStringID(core::FindStringID(table, "gamma")));
	CHECK(core::FindStringID(table, "beta") == beta);
	CHECK(core::GetStringIDCount(table) == 1);
}

TEST_CASE("StringIDEmptyAndUnknownIds")
{
	core::StringTable table;
	CHECK(core::IsNullStringID(core::InternStringID(table, "")));
	CHECK(core::IsNullStringID(core::FindStringID(table, "")));
	CHECK(core::GetStringIDText(table, {}).empty());
	CHECK(core::GetStringIDText(table, { 12345 }).empty());
	CHECK(core::GetStringIDText(table, {}).data()[0] == '\0'); // still a C string
	CHECK(core::GetStringIDCount(table) == 0);
}

TEST_CASE("StringIDViewsStayValidWhileTheTableGrows")
{
	// Far more text than one arena chunk: earlier views must still read their text, NUL-terminated.
	constexpr u32 COUNT = 20000;
	core::StringTable table;
	const core::StringID first = core::InternStringID(table, "first name");
	const std::string_view firstView = core::GetStringIDText(table, first);
	std::vector<core::StringID> ids;

	for (u32 i = 0; i < COUNT; ++i)
	{
		ids.push_back(core::InternStringID(table, "node_" + std::to_string(i)));
	}

	CHECK(firstView == "first name");
	CHECK(std::strcmp(firstView.data(), "first name") == 0);
	CHECK(table.m_Chunks.size() > 1);

	for (u32 i = 0; i < COUNT; ++i)
	{
		const std::string expected = "node_" + std::to_string(i);
		REQUIRE(core::GetStringIDText(table, ids[i]) == expected);
		REQUIRE(core::FindStringID(table, expected) == ids[i]);
	}

	CHECK(core::GetStringIDCount(table) == COUNT + 1);
}

TEST_CASE("StringIDLongTextAndEmbeddedNul")
{
	core::StringTable table;
	const std::string longText(core::STRING_TABLE_CHUNK_BYTES * 2 + 7, 'x');
	const core::StringID longId = core::InternStringID(table, longText);
	CHECK(core::GetStringIDText(table, longId) == longText);
	const std::string_view withNul("a\0b", 3);
	const core::StringID nulId = core::InternStringID(table, withNul);
	CHECK(nulId != core::InternStringID(table, "a"));
	CHECK(core::GetStringIDText(table, nulId) == withNul);
	CHECK(core::InternStringID(table, longText) == longId);
}

TEST_CASE("StringIDResolvesHashCollisions")
{
	// A real 64-bit collision is not at hand, so one is planted: the key of "beta" already names "alpha". Interning "beta"
	// must notice the different text, take the next probe key, and find must follow the same path.
	core::StringTable table;
	const core::StringID alpha = core::InternStringID(table, "alpha");
	table.m_IdsByKey.FindOrInsert(core::HashBytes64("beta", 4)) = alpha.m_Value;
	const core::StringID beta = core::InternStringID(table, "beta");
	CHECK(beta != alpha);
	CHECK(core::GetStringIDText(table, beta) == "beta");
	CHECK(core::FindStringID(table, "beta") == beta);
	CHECK(core::FindStringID(table, "alpha") == alpha);
	CHECK(core::InternStringID(table, "beta") == beta);
}

TEST_CASE("StringIDClearDropsEverything")
{
	core::StringTable table;

	for (u32 i = 0; i < 5000; ++i)
	{
		MARK_UNUSED(core::InternStringID(table, "name_" + std::to_string(i) + std::string(40, 'p')));
	}

	core::ClearStringTable(table);
	CHECK(core::GetStringIDCount(table) == 0);
	CHECK(core::IsNullStringID(core::FindStringID(table, "name_1")));
	CHECK(table.m_Chunks.size() == 1);
	const core::StringID again = core::InternStringID(table, "name_1");
	CHECK(again.m_Value == 1);
	CHECK(core::GetStringIDText(table, again) == "name_1");
}

// the table's arrays, chunks and map come from the allocator passed and all go back to it.
TEST_CASE("StringTableTakesAllItsMemoryFromTheAllocatorPassed")
{
	core::AllocationTracker tracker
	{
		.m_Parent = core::HeapAllocator(),
		.m_Name = "string table",
		.m_GuardSize = 16,
	};

	{
		core::StringTable table(core::TrackingAllocator(tracker));
		const u64 baseline = core::GetAllocationStats(tracker).m_AllocationCount; // a debug STL may allocate a container proxy

		for (u32 i = 0; i < 5000; ++i)
		{
			const std::string name = "name_" + std::to_string(i);
			CHECK(!core::IsNullStringID(core::InternStringID(table, name)));
		}

		const std::string longText(core::STRING_TABLE_CHUNK_BYTES * 2, 'x'); // a chunk of its own
		const core::StringID longId = core::InternStringID(table, longText);
		CHECK(core::GetStringIDText(table, longId).size() == longText.size());
		CHECK(core::GetStringIDCount(table) == 5001);
		CHECK(core::GetAllocationStats(tracker).m_AllocationCount >= baseline + 3); // texts, chunks and map

		core::ClearStringTable(table);
		CHECK(core::GetStringIDCount(table) == 0);
		const core::StringID again = core::InternStringID(table, "name_1");
		CHECK(core::GetStringIDText(table, again) == "name_1");
	}

	const core::AllocationStats finished = core::GetAllocationStats(tracker);
	CHECK(finished.m_LiveCount == 0);
	CHECK(finished.m_FreeCount == finished.m_AllocationCount);
	CHECK(core::CheckGuards(tracker) == 0);
}
