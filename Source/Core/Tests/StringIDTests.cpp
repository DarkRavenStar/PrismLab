// Source/Core/Tests/StringIDTests.cpp
// StringID / StringTable: equal text interns once, find never adds, views survive growth, hash collisions resolve to the
// right text, long texts, embedded NULs and clearing.
#include <cstring>
#include <ostream> // doctest prints a string_view operand through std::ostream; MSVC needs the full type
#include <string>
#include <vector>

#include "doctest/doctest.h"

#include "Core/Hash.h"
#include "Core/StringID.h"

using namespace core;

TEST_CASE("StringIDInternsEqualTextOnce")
{
	StringTable table;
	const StringID alpha = InternStringID(table, "alpha");
	const StringID beta = InternStringID(table, "beta");
	CHECK(!IsNullStringID(alpha));
	CHECK(alpha != beta);
	// Text from a different buffer: equal content, same id.
	const std::string alphaCopy = "alpha";
	CHECK(InternStringID(table, alphaCopy) == alpha);
	CHECK(GetStringIDText(table, beta) == "beta");
	CHECK(GetStringIDCount(table) == 2);
	CHECK(sizeof(StringID) == 4);
}

TEST_CASE("StringIDFindNeverAdds")
{
	StringTable table;
	const StringID beta = InternStringID(table, "beta");
	CHECK(IsNullStringID(FindStringID(table, "gamma")));
	CHECK(FindStringID(table, "beta") == beta);
	CHECK(GetStringIDCount(table) == 1);
}

TEST_CASE("StringIDEmptyAndUnknownIds")
{
	StringTable table;
	CHECK(IsNullStringID(InternStringID(table, "")));
	CHECK(IsNullStringID(FindStringID(table, "")));
	CHECK(GetStringIDText(table, {}).empty());
	CHECK(GetStringIDText(table, { 12345 }).empty());
	CHECK(GetStringIDText(table, {}).data()[0] == '\0'); // still a C string
	CHECK(GetStringIDCount(table) == 0);
}

TEST_CASE("StringIDViewsStayValidWhileTheTableGrows")
{
	// Far more text than one arena chunk: earlier views must still read their text, NUL-terminated.
	constexpr u32 COUNT = 20000;
	StringTable table;
	const StringID first = InternStringID(table, "first name");
	const std::string_view firstView = GetStringIDText(table, first);
	std::vector<StringID> ids;

	for (u32 i = 0; i < COUNT; ++i)
	{
		ids.push_back(InternStringID(table, "node_" + std::to_string(i)));
	}

	CHECK(firstView == "first name");
	CHECK(std::strcmp(firstView.data(), "first name") == 0);
	CHECK(table.m_Chunks.size() > 1);

	for (u32 i = 0; i < COUNT; ++i)
	{
		const std::string expected = "node_" + std::to_string(i);
		REQUIRE(GetStringIDText(table, ids[i]) == expected);
		REQUIRE(FindStringID(table, expected) == ids[i]);
	}

	CHECK(GetStringIDCount(table) == COUNT + 1);
}

TEST_CASE("StringIDLongTextAndEmbeddedNul")
{
	StringTable table;
	const std::string longText(STRING_TABLE_CHUNK_BYTES * 2 + 7, 'x');
	const StringID longId = InternStringID(table, longText);
	CHECK(GetStringIDText(table, longId) == longText);
	const std::string_view withNul("a\0b", 3);
	const StringID nulId = InternStringID(table, withNul);
	CHECK(nulId != InternStringID(table, "a"));
	CHECK(GetStringIDText(table, nulId) == withNul);
	CHECK(InternStringID(table, longText) == longId);
}

TEST_CASE("StringIDResolvesHashCollisions")
{
	// A real 64-bit collision is not at hand, so one is planted: the key of "beta" already names "alpha". Interning "beta"
	// must notice the different text, take the next probe key, and find must follow the same path.
	StringTable table;
	const StringID alpha = InternStringID(table, "alpha");
	table.m_IdsByKey.FindOrInsert(HashBytes64("beta", 4)) = alpha.m_Value;
	const StringID beta = InternStringID(table, "beta");
	CHECK(beta != alpha);
	CHECK(GetStringIDText(table, beta) == "beta");
	CHECK(FindStringID(table, "beta") == beta);
	CHECK(FindStringID(table, "alpha") == alpha);
	CHECK(InternStringID(table, "beta") == beta);
}

TEST_CASE("StringIDClearDropsEverything")
{
	StringTable table;

	for (u32 i = 0; i < 5000; ++i)
	{
		(void)InternStringID(table, "name_" + std::to_string(i) + std::string(40, 'p'));
	}

	ClearStringTable(table);
	CHECK(GetStringIDCount(table) == 0);
	CHECK(IsNullStringID(FindStringID(table, "name_1")));
	CHECK(table.m_Chunks.size() == 1);
	const StringID again = InternStringID(table, "name_1");
	CHECK(again.m_Value == 1);
	CHECK(GetStringIDText(table, again) == "name_1");
}
