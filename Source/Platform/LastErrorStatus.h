// Source/Platform/LastErrorStatus.h
// Private to Source/Platform (not included by other modules): the PlatformStatus of the last Windows call that failed.
// Who calls it: FileWatcher.cpp and VirtualMemory.cpp.

#pragma once

#include "Platform/PlatformConfig.h"

#if PLATFORM_IS_WINDOWS
#include <windows.h>

namespace platform::detail
{
	[[nodiscard]] inline PlatformStatus LastErrorStatus()
	{
		switch (GetLastError())
		{
			case ERROR_FILE_NOT_FOUND:
			case ERROR_PATH_NOT_FOUND: return PlatformStatus::NOT_FOUND;
			case ERROR_ACCESS_DENIED: return PlatformStatus::PERMISSION_DENIED;
			case ERROR_NOT_ENOUGH_MEMORY:
			case ERROR_OUTOFMEMORY: return PlatformStatus::OUT_OF_MEMORY;
			default: return PlatformStatus::IO_ERROR;
		}
	}
} // namespace platform::detail
#endif
