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

	std::string MakePathText(const std::filesystem::path& path)
	{
		const std::u8string text = path.u8string();

		return std::string(reinterpret_cast<const char*>(text.data()), text.size());
	}

	bool RenameFile(const std::string& from, const std::string& to)
	{
		std::error_code error;
		std::filesystem::rename(MakeFilePath(from), MakeFilePath(to), error);

		return !error;
	}

	bool ListFolder(const std::filesystem::path& folder, std::vector<std::filesystem::path>& entries)
	{
		entries.clear();
#if PLATFORM_IS_WINDOWS
		std::wstring pattern = (folder / L"*").make_preferred().native();
		detail::AllowLongPath(pattern);
		WIN32_FIND_DATAW entry;
		const HANDLE search = FindFirstFileW(pattern.c_str(), &entry);

		if (search == INVALID_HANDLE_VALUE)
		{
			return false;
		}

		do
		{
			const std::wstring_view name = entry.cFileName;

			if (name != L"." && name != L"..")
			{
				entries.push_back(folder / name);
			}
		} while (FindNextFileW(search, &entry) != 0);

		const bool isComplete = GetLastError() == ERROR_NO_MORE_FILES;
		FindClose(search);

		return isComplete;
#else
		std::error_code error;
		std::filesystem::directory_iterator entry(folder, error);

		for (; !error && entry != std::filesystem::directory_iterator(); entry.increment(error))
		{
			entries.push_back(entry->path());
		}

		return !error;
#endif
	}
} // namespace platform
