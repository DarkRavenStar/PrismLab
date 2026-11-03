// engine/core/tests/StringPoolTests.cpp
// StringPool: dedupe, stable ids across growth, find without insert, empty string.
#include <ostream>  // doctest prints a string_view operand through std::ostream; MSVC needs the full type
#include <string>
#include <vector>

#include <core/StringPool.h>
#include <doctest/doctest.h>

using namespace core;

TEST_CASE("StringPoolInternsEqualTextOnce")
{
    StringPool pool = CreateStringPool();
    const StringId alphaId = InternString(pool, "alpha");
    const StringId betaId = InternString(pool, "beta");
    CHECK((alphaId.m_Value != 0 && alphaId != betaId));
    CHECK(InternString(pool, "alpha") == alphaId);
    CHECK(GetStringView(pool, betaId) == "beta");
    CHECK(pool.m_StringCount == 2);
    CHECK(FindString(pool, "gamma").m_Value == 0);
    CHECK(FindString(pool, "beta") == betaId);
    CHECK(pool.m_StringCount == 2);  // find never adds
    DestroyStringPool(pool);
}

TEST_CASE("StringPoolEmptyString")
{
    StringPool pool = CreateStringPool();
    const StringId emptyId = InternString(pool, "");
    CHECK(emptyId.m_Value == 0);
    CHECK(GetStringView(pool, emptyId).empty());
    DestroyStringPool(pool);
}

TEST_CASE("StringPoolGrowsAndKeepsIds")
{
    StringPool pool = CreateStringPool(16);
    constexpr int STRING_COUNT = 2000;
    std::vector<StringId> ids;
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
