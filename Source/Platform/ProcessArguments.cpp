// Source/Platform/ProcessArguments.cpp

#include "Platform/ProcessArguments.h"

#include "Platform/PlatformConfig.h"

#if PLATFORM_IS_WINDOWS
#include <windows.h>
#include <shellapi.h>

namespace
{
	// An unpaired surrogate, which a Windows file name may hold, becomes the replacement character.
	std::string ConvertWideToUTF8(const wchar_t* wide)
	{
		const int length = WideCharToMultiByte(CP_UTF8, 0, wide, -1, nullptr, 0, nullptr, nullptr);

		if (length <= 0)
		{
			return {};
		}

		std::string text(static_cast<size_t>(length), '\0');
		WideCharToMultiByte(CP_UTF8, 0, wide, -1, text.data(), length, nullptr, nullptr);
		text.resize(static_cast<size_t>(length) - 1); // drop the terminator the conversion wrote

		return text;
	}
} // namespace
#endif

namespace platform
{
	std::vector<std::string> ReadUTF8Arguments(int argc, const char* const* argv)
	{
#if PLATFORM_IS_WINDOWS
		int wideCount = 0;
		wchar_t** const wideArguments = CommandLineToArgvW(GetCommandLineW(), &wideCount);

		if (wideArguments != nullptr)
		{
			std::vector<std::string> arguments;

			for (int i = 0; i < wideCount; ++i)
			{
				arguments.push_back(ConvertWideToUTF8(wideArguments[i]));
			}

			LocalFree(wideArguments);

			return arguments;
		}
#endif

		return std::vector<std::string>(argv, argv + argc);
	}
} // namespace platform
