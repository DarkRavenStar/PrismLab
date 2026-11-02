// engine/core/tests/string_pool_tests.cpp
// StringPool: dedupe, stable ids across growth, find without insert, empty string.
#include <ostream>  // doctest prints a string_view operand through std::ostream; MSVC needs the full type
#include <string>
#include <vector>

#include <core/string_pool.h>
#include <doctest/doctest.h>

using namespace core;

TEST_CASE("StringPoolDedupes")
{
    StringPool pool = StringPoolCreate();
    const StringId a = StringIntern(pool, "alpha");
    const StringId b = StringIntern(pool, "beta");
    CHECK((a.value != 0 && a != b));
    CHECK(StringIntern(pool, "alpha") == a);
    CHECK(StringView(pool, b) == "beta");
    CHECK(pool.stringCount == 2);
    CHECK(StringFind(pool, "gamma").value == 0);
    CHECK(StringFind(pool, "beta") == b);
    CHECK(pool.stringCount == 2);  // find never adds
    StringPoolDestroy(pool);
}

TEST_CASE("StringPoolEmptyString")
{
    StringPool pool = StringPoolCreate();
    const StringId empty = StringIntern(pool, "");
    CHECK(empty.value == 0);
    CHECK(StringView(pool, empty).empty());
    StringPoolDestroy(pool);
}

TEST_CASE("StringPoolGrowsAndKeepsIds")
{
    StringPool pool = StringPoolCreate(16);
    constexpr int COUNT = 2000;
    std::vector<StringId> ids;
    for (int i = 0; i < COUNT; ++i)
    {
        ids.push_back(StringIntern(pool, "name_" + std::to_string(i)));
    }
    bool allMatch = true;
    for (int i = 0; i < COUNT; ++i)
    {
        allMatch = allMatch && StringView(pool, ids[i]) == "name_" + std::to_string(i);
        allMatch = allMatch && StringIntern(pool, "name_" + std::to_string(i)) == ids[i];
    }
    CHECK(allMatch);
    CHECK(pool.stringCount == COUNT);
    StringPoolDestroy(pool);
}
