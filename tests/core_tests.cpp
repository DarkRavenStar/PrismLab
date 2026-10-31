// tests/core_tests.cpp
// Version string format.
#include <cstring>

#include "kit/test/test.h"
#include "prismlab/version.h"

KIT_TEST(VersionIsDottedTriple)
{
    const char* version = prismlab::Version();
    int dots = 0;
    for (const char* c = version; *c; ++c)
    {
        dots += *c == '.';
    }
    KIT_CHECK(dots == 2);
    KIT_CHECK(std::strlen(version) >= 5);
}
