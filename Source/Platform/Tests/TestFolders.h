// Source/Platform/Tests/TestFolders.h
// Unique temporary paths for platform tests.

#pragma once

#include <atomic>
#include <chrono>
#include <filesystem>
#include <string>

#if defined(_WIN32)
#include <process.h>
#else
#include <unistd.h>
#endif

namespace platform_test
{
	inline std::filesystem::path MakeUniqueTemporaryFolder(const char* name)
	{
		static std::atomic<unsigned long long> counter{ 0 };
		const auto clockValue = std::chrono::steady_clock::now().time_since_epoch().count();
		const auto value = counter.fetch_add(1, std::memory_order_relaxed);
#if defined(_WIN32)
		const auto processNumber = _getpid();
#else
		const auto processNumber = getpid();
#endif
		const std::string folderName = std::string(name) + "_" + std::to_string(processNumber) + "_" +
			std::to_string(clockValue) + "_" + std::to_string(value);

		// `name` is UTF-8: a narrow string would be read in the system code page on Windows.
		return std::filesystem::temp_directory_path() /
			std::filesystem::path(std::u8string(reinterpret_cast<const char8_t*>(folderName.c_str())));
	}
} // namespace platform_test
