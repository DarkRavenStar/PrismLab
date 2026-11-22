// tests/VersionTests.cpp
// Version string format.
#include <cstring>

#include "doctest/doctest.h"

#include "app/Version.h"

TEST_CASE("VersionIsDottedTriple")
{
    const char* version = app::Version();
    int dotCount = 0;
    for (const char* c = version; *c; ++c)
    {
        dotCount += *c == '.';
    }
    CHECK(dotCount == 2);
    CHECK(std::strlen(version) >= 5);
}
