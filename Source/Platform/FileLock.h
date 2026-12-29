// Source/Platform/FileLock.h
// One program at a time for a file that several running copies read, change and write again (the settings file).
//
// How it works:
//   - The lock is an empty file beside it, "<path>.lock", held open.
//   - The system lets it go when the program ends, however it ends.
//   - Free functions, no state. Paths are UTF-8.
//
// Limits:
//   - Only programs that ask for the lock are kept apart.
//   - Reading and writing the file itself is not blocked.
//
// Who calls it: the editor's settings (Editor/Settings.cpp).

#pragma once

#include <string>

#include "Core/BasicTypes.h"

namespace platform
{
	struct FileLock
	{
		std::string m_LockPath;
		i64 m_File = -1; // HANDLE on Windows, a file descriptor elsewhere; -1: not held
	};

	// Waits at most `waitMilliseconds` for the lock of the file at `path`. The returned lock is not held when the time runs out
	// or the folder cannot be written; the caller decides whether to continue without it.
	FileLock AcquireFileLock(const std::string& path, u32 waitMilliseconds);

	bool IsFileLockHeld(const FileLock& lock);

	// Lets the lock go and removes its file. Nothing for a lock that is not held.
	void ReleaseFileLock(FileLock& lock);
} // namespace platform
