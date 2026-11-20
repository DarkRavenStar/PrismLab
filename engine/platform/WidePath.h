// engine/platform/WidePath.h
// Private to engine/platform (not installed, not included by other modules): the one UTF-8 to UTF-16 path conversion.
// Why: every path in the engine is UTF-8 (SDL hands out UTF-8), but the Windows C runtime reads a plain `char*` path in the
// ANSI code page, so a folder named with a non-ASCII character is only reachable through the wide API. Five files used to
// convert on their own with slightly different flags; this is the single copy.
// Windows only; other platforms open UTF-8 paths directly.
#pragma once

#include <platform/PlatformConfig.h>

#if PLATFORM_IS_WINDOWS
#include <string>

#include <windows.h>

namespace platform::detail
{
    // Converts into a caller-owned buffer, with no allocation (the crash handler needs that). False when the path is null,
    // is not valid UTF-8 or does not fit `capacity` wide characters including the terminator.
    inline bool ConvertUtf8ToWidePath(const char* path, wchar_t* wide, int capacity)
    {
        if (path == nullptr)
        {
            return false;
        }
        return MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1, wide, capacity) > 0;
    }

    // Converts into a string of any length; false when the path is not valid UTF-8.
    inline bool ConvertUtf8ToWidePath(const char* path, std::wstring& wide)
    {
        if (path == nullptr)
        {
            return false;
        }
        const int length = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1, nullptr, 0);
        if (length <= 0)
        {
            return false;
        }
        wide.assign(static_cast<size_t>(length), L'\0');
        MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1, wide.data(), length);
        wide.resize(static_cast<size_t>(length) - 1);  // drop the terminator the conversion wrote
        return true;
    }
}  // namespace platform::detail
#endif
