// Source/App/Version.cpp

#include "App/Version.h"

// Source/App/CMakeLists.txt defines it from the project version; a build without it fails here with a clear message.
#ifndef PRISMLAB_VERSION_STRING
#error "PRISMLAB_VERSION_STRING must be defined by the build (Source/App/CMakeLists.txt)"
#endif

namespace app
{
	const char* Version()
	{
		return PRISMLAB_VERSION_STRING;
	}
}  // namespace app
