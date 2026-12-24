// Source/Platform/FileLock.cpp
// See FileLock.h.

#include "Platform/FileLock.h"

#include <chrono>
#include <cstdint>
#include <thread>

#include "Platform/PlatformConfig.h"

#if PLATFORM_IS_WINDOWS
#include <windows.h>

#include "Platform/WidePath.h"
#else
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace
{
	constexpr i64 NO_FILE = -1;
	constexpr std::chrono::milliseconds RETRY_INTERVAL(2);

#if !PLATFORM_IS_WINDOWS
	// True when the open file is still the one its path names: the last holder removes the file before it lets the lock go.
	bool IsFileAtPath(int file, const char* path)
	{
		struct stat opened = {};
		struct stat named = {};

		if (fstat(file, &opened) != 0)
		{
			return false;
		}

		if (stat(path, &named) != 0)
		{
			return false;
		}

		return opened.st_ino == named.st_ino && opened.st_dev == named.st_dev;
	}
#endif

	// One try; NO_FILE when another program holds the lock or the file cannot be made.
	i64 TryLockFile(const std::string& lockPath)
	{
#if PLATFORM_IS_WINDOWS
		std::wstring widePath;

		if (!platform::detail::ConvertUTF8ToWidePath(lockPath.c_str(), widePath))
		{
			return NO_FILE;
		}

		constexpr DWORD NO_SHARING = 0;
		const HANDLE file = CreateFileW
		(
			widePath.c_str(),
			GENERIC_WRITE | DELETE,
			NO_SHARING,
			nullptr,
			OPEN_ALWAYS,
			FILE_ATTRIBUTE_NORMAL | FILE_FLAG_DELETE_ON_CLOSE,
			nullptr
		);

		return file == INVALID_HANDLE_VALUE ? NO_FILE : static_cast<i64>(reinterpret_cast<std::intptr_t>(file));
#else
		constexpr int OWNER_ONLY = 0600;
		const int file = open(lockPath.c_str(), O_CREAT | O_RDWR | O_CLOEXEC, OWNER_ONLY);

		if (file < 0)
		{
			return NO_FILE;
		}

		const bool isLocked = flock(file, LOCK_EX | LOCK_NB) == 0;
		const bool isCurrent = isLocked && IsFileAtPath(file, lockPath.c_str());

		if (!isCurrent)
		{
			close(file);

			return NO_FILE;
		}

		return file;
#endif
	}
} // namespace

namespace platform
{
	FileLock AcquireFileLock(const std::string& path, u32 waitMilliseconds)
	{
		FileLock lock = { .m_LockPath = path + ".lock" };
		const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(waitMilliseconds);
		lock.m_File = TryLockFile(lock.m_LockPath);

		while (lock.m_File == NO_FILE)
		{
			if (std::chrono::steady_clock::now() >= end)
			{
				break;
			}

			std::this_thread::sleep_for(RETRY_INTERVAL);
			lock.m_File = TryLockFile(lock.m_LockPath);
		}

		return lock;
	}

	bool IsFileLockHeld(const FileLock& lock)
	{
		return lock.m_File != NO_FILE;
	}

	void ReleaseFileLock(FileLock& lock)
	{
		if (lock.m_File == NO_FILE)
		{
			return;
		}

#if PLATFORM_IS_WINDOWS
		CloseHandle(reinterpret_cast<HANDLE>(static_cast<std::intptr_t>(lock.m_File)));
#else
		const int file = static_cast<int>(lock.m_File);
		unlink(lock.m_LockPath.c_str());
		close(file);
#endif
		lock.m_File = NO_FILE;
	}
} // namespace platform
