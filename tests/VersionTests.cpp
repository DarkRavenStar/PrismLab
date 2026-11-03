// tests/VersionTests.cpp
// Version string format.
#include <cstring>

#include <app/Version.h>
#include <test/TestFramework.h>

TEST_CASE(VersionIsDottedTriple)
{
    const char* version = app::Version();
    int dotCount = 0;
    for (const char* c = version; *c; ++c)
    {
        dotCount += *c == '.';
    }
    TEST_CHECK(dotCount == 2);
    TEST_CHECK(std::strlen(version) >= 5);
}
