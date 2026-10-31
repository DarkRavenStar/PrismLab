// src/prismlab/version.cpp
// Returns the version compiled in by CMake (PRISMLAB_VERSION_STRING).
#include "prismlab/version.h"

namespace prismlab
{
const char* Version()
{
    return PRISMLAB_VERSION_STRING;
}
}  // namespace prismlab
