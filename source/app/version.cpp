// source/app/version.cpp
// Returns the version compiled in by CMake (PRISMLAB_VERSION_STRING).
#include <app/version.h>

namespace app
{
const char* Version()
{
    return PRISMLAB_VERSION_STRING;
}
}  // namespace app
