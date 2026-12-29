// Source/Platform/WidePath.h
// Private to Source/Platform (not installed, not included by other modules): the path conversions between UTF-8 and UTF-16.
//
// Why:
//   - Every path in the engine is UTF-8 (SDL hands out UTF-8).
//   - The Windows C runtime reads a plain `char*` path in the ANSI code page.
//   - So a folder named with a non-ASCII character is only reachable through the wide API.
//   - Keep this the single conversion so every caller uses the same flags.
//
// Windows only. Other platforms open UTF-8 paths directly.

#pragma once

#include "Platform/PlatformConfig.h"

#if PLATFORM_IS_WINDOWS
#include <string>

#include <windows.h>

namespace platform::detail
{
	// Converts into a caller-owned buffer, with no allocation (the crash handler needs that). False when the path is null,
	// is not valid UTF-8 or does not fit `capacity` wide characters including the terminator.
	[[nodiscard]] inline bool ConvertUTF8ToWidePath(const char* path, wchar_t* wide, int capacity)
	{
		if (path == nullptr)
		{
			return false;
		}

		return MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1, wide, capacity) > 0;
	}

	// From this length on a path gets the prefix below: CreateDirectory stops at 248 characters, the others at 260.
	inline constexpr size_t LONG_PATH_LENGTH = 248;
	inline constexpr const wchar_t* LONG_PATH_PREFIX = L"\\\\?\\"; // Windows then takes up to 32767 characters
	inline constexpr const wchar_t* LONG_NETWORK_PATH_PREFIX = L"\\\\?\\UNC\\"; // in place of the two backslashes of \\server

	// Puts the prefix in front of a long path. The prefix switches off the reading of `/`, `.` and `..`, so the path is made
	// absolute first. That is also the length Windows counts: a short name in a deep folder is a long path. A short path, and
	// one that has a prefix, stays as it is.
	inline void AllowLongPath(std::wstring& wide)
	{
		const DWORD capacity = GetFullPathNameW(wide.c_str(), 0, nullptr, nullptr); // with the terminator, 0 when it fails
		const bool isShort = capacity <= LONG_PATH_LENGTH;
		const bool hasPrefix = wide.starts_with(LONG_PATH_PREFIX);

		if (isShort || hasPrefix)
		{
			return;
		}

		std::wstring absolute(capacity, L'\0');
		const DWORD length = GetFullPathNameW(wide.c_str(), capacity, absolute.data(), nullptr);

		if (length == 0 || length >= capacity)
		{
			return;
		}

		absolute.resize(length);
		const bool isNetworkPath = absolute.starts_with(L"\\\\");
		wide = isNetworkPath ? LONG_NETWORK_PATH_PREFIX + absolute.substr(2) : LONG_PATH_PREFIX + absolute;
	}

	// Converts into a string of any length that every file call takes (AllowLongPath); false when the path is not valid UTF-8.
	[[nodiscard]] inline bool ConvertUTF8ToWidePath(const char* path, std::wstring& wide)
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
		wide.resize(static_cast<size_t>(length) - 1); // drop the terminator the conversion wrote
		AllowLongPath(wide);

		return true;
	}

	// The way back, for a path Windows hands out; false when it is not valid UTF-16.
	[[nodiscard]] inline bool ConvertWidePathToUTF8(const std::wstring& wide, std::string& path)
	{
		const int wideLength = static_cast<int>(wide.size());
		const int length =
			WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, wide.data(), wideLength, nullptr, 0, nullptr, nullptr);

		if (length <= 0)
		{
			return false;
		}

		path.assign(static_cast<size_t>(length), '\0');
		WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, wide.data(), wideLength, path.data(), length, nullptr, nullptr);

		return true;
	}
} // namespace platform::detail
#endif
