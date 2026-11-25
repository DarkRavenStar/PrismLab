// Source/App/Version.cpp
// Returns the version compiled in by CMake (PRISMLAB_VERSION_STRING).
#include "App/Version.h"

namespace app
{
	const char* Version()
	{
		return PRISMLAB_VERSION_STRING;
	}
}  // namespace app
