// Source/Platform/FilePath.cpp
// See FilePath.h.

#include "Platform/FilePath.h"

#include "Platform/WidePath.h"

namespace platform
{
	std::filesystem::path MakeFilePath(const std::string& path)
	{
#if PLATFORM_IS_WINDOWS
		std::wstring wide;

		if (detail::ConvertUTF8ToWidePath(path.c_str(), wide))
		{
			return std::filesystem::path(wide);
		}
#endif

		return std::filesystem::path(reinterpret_cast<const char8_t*>(path.c_str()));
	}
} // namespace platform
