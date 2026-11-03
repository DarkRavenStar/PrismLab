// tests/core_tests.cpp
// Version string format.
#include <cstring>

#include <app/version.h>
#include <test/TestFramework.h>

TEST_CASE(VersionIsDottedTriple)
{
    const char* version = app::Version();
    int dots = 0;
    for (const char* c = version; *c; ++c)
    {
        dots += *c == '.';
    }
    TEST_CHECK(dots == 2);
    TEST_CHECK(std::strlen(version) >= 5);
}
