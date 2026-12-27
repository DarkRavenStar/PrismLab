// Source/Platform/ProcessNumber.h
// The number the system knows this process by. It keeps the names of temporary files apart when several editors run, and a
// recovery record names the run that wrote it.
// Who calls it: FileWrite.cpp, the editor's documents and their recovery, tests.

#pragma once

#include "Core/BasicTypes.h"

namespace platform
{
	u32 CurrentProcessNumber();
} // namespace platform
