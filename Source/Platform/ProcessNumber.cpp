// Source/Platform/ProcessNumber.cpp
// See ProcessNumber.h.

#include "Platform/ProcessNumber.h"

#include "Platform/PlatformConfig.h"

#if PLATFORM_IS_WINDOWS
#include <windows.h>
#else
#include <unistd.h>
#endif

namespace platform
{
	u32 CurrentProcessNumber()
	{
#if PLATFORM_IS_WINDOWS
		return static_cast<u32>(GetCurrentProcessId());
#else
		return static_cast<u32>(getpid());
#endif
	}
} // namespace platform
