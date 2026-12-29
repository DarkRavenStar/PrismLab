// Tools/Common/FastRead.h
// Reads a whole file into a caller-owned (reusable) buffer with one size query and one read.
//
// How it works:
//   - No stdio buffer and no per-chunk append, so a worker that keeps its buffer between files allocates once.
//   - Windows: CreateFile / ReadFile with the sequential hint. Elsewhere: open / fstat / read.
//   - The path is UTF-8.
//     On Windows it is converted to UTF-16 for CreateFileW, so a name outside the ANSI code page opens as it is written.
//   - Header-only.

#pragma once

#include <algorithm>
#include <cstddef>
#include <string>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace toolscommon
{
#ifdef _WIN32
	// The UTF-16 text of a UTF-8 path; empty when it is not valid UTF-8 (the open then fails).
	inline std::wstring UTF8ToWide(const std::string& text)
	{
		if (text.empty())
		{
			return {};
		}

		const int size =
			MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(), static_cast<int>(text.size()), nullptr, 0);

		if (size <= 0)
		{
			return {};
		}

		std::wstring wide(static_cast<std::size_t>(size), L'\0');
		MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(), static_cast<int>(text.size()), wide.data(), size);

		return wide;
	}

	// The UTF-8 text of UTF-16 characters.
	inline std::string WideToUTF8(const wchar_t* text, std::size_t count)
	{
		if (count == 0)
		{
			return {};
		}

		const int size = WideCharToMultiByte(CP_UTF8, 0, text, static_cast<int>(count), nullptr, 0, nullptr, nullptr);

		std::string utf8(static_cast<std::size_t>(std::max(size, 0)), '\0');
		WideCharToMultiByte(CP_UTF8, 0, text, static_cast<int>(count), utf8.data(), size, nullptr, nullptr);

		return utf8;
	}
#endif

	// Replaces the bytes of `out` by the file's; false when the file cannot be opened or read (out is then empty).
	inline bool ReadFileInto(const std::string& path, std::string& out)
	{
		out.clear();
#ifdef _WIN32
		const std::wstring widePath = UTF8ToWide(path);

		if (widePath.empty())
		{
			return false;
		}

		const HANDLE file = CreateFileW
		(
			widePath.c_str(),
			GENERIC_READ,
			FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
			nullptr,
			OPEN_EXISTING,
			FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN,
			nullptr
		);

		if (file == INVALID_HANDLE_VALUE)
		{
			return false;
		}

		LARGE_INTEGER size = {};
		const bool hasSize = GetFileSizeEx(file, &size) != 0;
		bool isRead = hasSize && size.QuadPart >= 0;
		std::size_t total = 0;

		if (isRead)
		{
			out.resize(static_cast<std::size_t>(size.QuadPart));

			while (total < out.size())
			{
				const DWORD wanted = static_cast<DWORD>(std::min<std::size_t>(out.size() - total, 1u << 30));

				DWORD got = 0;

				const bool isChunkRead = ReadFile(file, out.data() + total, wanted, &got, nullptr) != 0;

				if (!isChunkRead || got == 0)
				{
					break;
				}

				total += got;
			}

			// a file that shrank while it was read is no complete read
			isRead = total == out.size();
		}

		CloseHandle(file);
#else
		const int file = open(path.c_str(), O_RDONLY);

		if (file < 0)
		{
			return false;
		}

		struct stat info = {};
		const bool isStatted = fstat(file, &info) == 0;
		bool isRead = isStatted ? S_ISREG(info.st_mode) != 0 : false;
		std::size_t total = 0;

		if (isRead)
		{
			out.resize(static_cast<std::size_t>(info.st_size));

			while (total < out.size())
			{
				const ssize_t got = read(file, out.data() + total, out.size() - total);

				if (got <= 0)
				{
					break;
				}

				total += static_cast<std::size_t>(got);
			}

			isRead = total == out.size();
		}

		close(file);
#endif
		if (!isRead)
		{
			out.clear();
		}

		return isRead;
	}
} // namespace toolscommon
