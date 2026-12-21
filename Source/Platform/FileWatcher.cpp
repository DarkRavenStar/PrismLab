// Source/Platform/FileWatcher.cpp
// File change notification without a thread of its own.
// Windows: one overlapped ReadDirectoryChangesW is always outstanding; a poll checks it with GetOverlappedResult
// (no wait), converts the finished buffer and issues the next read. The kernel keeps queueing changes in between.
// Linux, Android, HarmonyOS: a non-blocking inotify descriptor; a poll reads until EAGAIN. inotify is not recursive, so
// every directory has its own watch and new directories are added as their creation is reported.

#include "Platform/FileWatcher.h"

#include <cstring>
#include <memory>
#include <new>
#include <string>
#include <utility>
#include <vector>

#include "Core/Array.h"
#include "Platform/WidePath.h"

#if PLATFORM_IS_WINDOWS
#include <windows.h>
#elif PLATFORM_HAS_LINUX_KERNEL
#include <cerrno>
#include <cstdio>

#include <dirent.h>
#include <fcntl.h>
#include <limits.h>
#include <sys/inotify.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace
{
	constexpr u32 PATH_TEXT_INITIAL_BYTES = 4096;
	constexpr u32 MINIMUM_EVENT_BUFFER_BYTES = 4096;
	// enough for FILE_NOTIFY_INFORMATION and inotify_event records
	constexpr u64 EVENT_BUFFER_ALIGNMENT = alignof(u64);

	// A path being collected for this poll: an offset, because the text block may move while it grows.
	struct PendingChange
	{
		u32 m_TextOffset = 0;
		u32 m_PathLength = 0;
		platform::FileChangeType m_Type = platform::FileChangeType::MODIFIED;
	};

	bool IsSamePath(const platform::FileChange& a, const platform::FileChange& b)
	{
		if (a.m_PathLength != b.m_PathLength)
		{
			return false;
		}

		return std::memcmp(a.m_RelativePath, b.m_RelativePath, a.m_PathLength) == 0;
	}

#if PLATFORM_IS_WINDOWS
	constexpr DWORD WATCH_FILTER = FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_DIR_NAME | FILE_NOTIFY_CHANGE_LAST_WRITE |
		FILE_NOTIFY_CHANGE_SIZE | FILE_NOTIFY_CHANGE_CREATION;
	constexpr int UTF8_BYTES_PER_WCHAR = 3; // the most one UTF-16 unit can need
	constexpr u32 ROOT_PATH_CAPACITY = 1024;

	platform::PlatformStatus GetStatusFromLastError()
	{
		switch (GetLastError())
		{
			case ERROR_FILE_NOT_FOUND:
			case ERROR_PATH_NOT_FOUND: return platform::PlatformStatus::NOT_FOUND;
			case ERROR_ACCESS_DENIED: return platform::PlatformStatus::PERMISSION_DENIED;
			case ERROR_NOT_ENOUGH_MEMORY:
			case ERROR_OUTOFMEMORY: return platform::PlatformStatus::OUT_OF_MEMORY;
			default: return platform::PlatformStatus::IO_ERROR;
		}
	}
#elif PLATFORM_HAS_LINUX_KERNEL
	constexpr u32 WATCH_MASK = IN_CREATE | IN_DELETE | IN_MODIFY | IN_MOVED_FROM | IN_MOVED_TO | IN_DELETE_SELF | IN_ATTRIB;
	constexpr int INVALID_DESCRIPTOR = -1;

	platform::PlatformStatus GetStatusFromErrno()
	{
		switch (errno)
		{
			case ENOENT:
			case ENOTDIR: return platform::PlatformStatus::NOT_FOUND;
			case EACCES:
			case EPERM: return platform::PlatformStatus::PERMISSION_DENIED;
			case ENOMEM:
			case ENOSPC:  // inotify's per-user watch limit
			case EMFILE: return platform::PlatformStatus::OUT_OF_MEMORY;
			default: return platform::PlatformStatus::IO_ERROR;
		}
	}

	// One watched directory. m_DirectoryOffset and m_DirectoryLength select its path (relative to the root) in m_DirectoryText.
	struct WatchRow
	{
		i32 m_WatchDescriptor = -1;
		u32 m_DirectoryOffset = 0;
		u32 m_DirectoryLength = 0;
		bool m_IsSeen = true; // false during a rescan until the scan finds the directory
	};
#endif
} // namespace

namespace platform
{
	struct FileWatcherNative
	{
		explicit FileWatcherNative(core::Allocator allocator)
			: m_Allocator(allocator)
			, m_Text(allocator)
			, m_Pending(allocator)
			, m_Changes(allocator)
#if PLATFORM_HAS_LINUX_KERNEL
			, m_Watches(allocator)
			, m_DirectoryText(allocator)
#endif
		{}

		core::Allocator m_Allocator;
		u8* m_EventBuffer = nullptr;
		u32 m_EventBufferBytes = 0;
		bool m_IsRecursive = true;
		bool m_ReportOverflow = false;
		core::Array<char> m_Text; // zero-terminated relative paths of the current batch
		core::Array<PendingChange> m_Pending;
		core::Array<FileChange> m_Changes;

#if PLATFORM_IS_WINDOWS
		HANDLE m_Directory = INVALID_HANDLE_VALUE;
		HANDLE m_Event = nullptr;
		OVERLAPPED m_Overlapped = {};
		bool m_IsReadPending = false;
#elif PLATFORM_HAS_LINUX_KERNEL
		int m_InotifyDescriptor = -1;
		// events were dropped by a failed poll, perhaps the creation of directories
		bool m_NeedsRescan = false;
		core::Array<WatchRow> m_Watches;
		core::Array<char> m_DirectoryText;
		char m_RootPath[PATH_MAX] = {};
		u32 m_RootPathLength = 0;
#endif
	};
} // namespace platform

namespace
{

	// Appends `first` + `second` plus a terminator to this batch. False when out of memory.
	bool AppendChange(
		platform::FileWatcherNative& native,
		platform::FileChangeType type,
		const char* first,
		u32 firstLength,
		const char* second,
		u32 secondLength
	)
	{
		PendingChange pending;
		pending.m_TextOffset = static_cast<u32>(native.m_Text.m_Count);
		pending.m_PathLength = firstLength + secondLength;
		pending.m_Type = type;
		const u64 newCount = native.m_Text.m_Count + firstLength + secondLength + 1;

		if (newCount > native.m_Text.m_Capacity)
		{
			u64 capacity = native.m_Text.m_Capacity * 2;
			capacity = capacity < PATH_TEXT_INITIAL_BYTES ? PATH_TEXT_INITIAL_BYTES : capacity;
			capacity = capacity < newCount ? newCount : capacity;

			if (!core::Reserve(native.m_Text, capacity))
			{
				return false;
			}
		}

		char* target = native.m_Text.m_Items + native.m_Text.m_Count;

		if (firstLength > 0)
		{
			std::memcpy(target, first, firstLength);
		}

		if (secondLength > 0)
		{
			std::memcpy(target + firstLength, second, secondLength);
		}

		target[firstLength + secondLength] = '\0';
		native.m_Text.m_Count = newCount;

		return core::Push(native.m_Pending, pending);
	}

	platform::PlatformStatus FinishBatch(platform::FileWatcherNative& native, platform::FileChangeBatch& batch)
	{
		core::Clear(native.m_Changes);

		if (!core::Reserve(native.m_Changes, native.m_Pending.m_Count))
		{
			return platform::PlatformStatus::OUT_OF_MEMORY;
		}

		for (const PendingChange& pending : native.m_Pending)
		{
			platform::FileChange change;
			change.m_RelativePath = native.m_Text.m_Items + pending.m_TextOffset;
			change.m_PathLength = pending.m_PathLength;
			change.m_Type = pending.m_Type;
			core::PushReserved(native.m_Changes, change);
		}

		batch.m_Changes = native.m_Changes.m_Items;
		batch.m_Count = static_cast<u32>(native.m_Changes.m_Count);

		return platform::PlatformStatus::OK;
	}

#if PLATFORM_IS_WINDOWS
	platform::PlatformStatus IssueRead(platform::FileWatcherNative& native)
	{
		ResetEvent(native.m_Event);
		native.m_Overlapped = {};
		native.m_Overlapped.hEvent = native.m_Event;
		const BOOL isIssued = ReadDirectoryChangesW
		(
			native.m_Directory,
			native.m_EventBuffer,
			native.m_EventBufferBytes,
			native.m_IsRecursive ? TRUE : FALSE,
			WATCH_FILTER,
			nullptr,
			&native.m_Overlapped,
			nullptr
		);

		if (!isIssued)
		{
			native.m_IsReadPending = false;

			return GetStatusFromLastError();
		}

		native.m_IsReadPending = true;

		return platform::PlatformStatus::OK;
	}

	platform::FileChangeType GetTypeFromAction(DWORD action)
	{
		switch (action)
		{
			case FILE_ACTION_ADDED: return platform::FileChangeType::ADDED;
			case FILE_ACTION_REMOVED: return platform::FileChangeType::REMOVED;
			case FILE_ACTION_RENAMED_OLD_NAME: return platform::FileChangeType::RENAMED_FROM;
			case FILE_ACTION_RENAMED_NEW_NAME: return platform::FileChangeType::RENAMED_TO;
			default: return platform::FileChangeType::MODIFIED;
		}
	}

	// Reports one Windows notification as a change; false when it could not be stored.
	bool AppendNotifyEvent(platform::FileWatcherNative& native, const FILE_NOTIFY_INFORMATION& event)
	{
		char path[ROOT_PATH_CAPACITY * UTF8_BYTES_PER_WCHAR];
		const int wideLength = static_cast<int>(event.FileNameLength / sizeof(WCHAR));
		const int length =
			WideCharToMultiByte(CP_UTF8, 0, event.FileName, wideLength, path, static_cast<int>(sizeof(path)), nullptr, nullptr);

		if (length <= 0)
		{
			// a name longer than our buffer
			const bool isOverflowAppended = AppendChange(native, platform::FileChangeType::OVERFLOWED, nullptr, 0, nullptr, 0);

			return isOverflowAppended;
		}

		for (int i = 0; i < length; ++i)
		{
			path[i] = path[i] == '\\' ? '/' : path[i];
		}

		const bool isAppended =
			AppendChange(native, GetTypeFromAction(event.Action), path, static_cast<u32>(length), nullptr, 0);

		return isAppended;
	}

	bool ConvertEvents(platform::FileWatcherNative& native, DWORD byteCount)
	{
		const u8* cursor = native.m_EventBuffer;
		const u8* end = cursor + byteCount;

		while (cursor + sizeof(FILE_NOTIFY_INFORMATION) <= end)
		{
			const FILE_NOTIFY_INFORMATION* event = reinterpret_cast<const FILE_NOTIFY_INFORMATION*>(cursor);
			const bool isAppended = AppendNotifyEvent(native, *event);

			if (!isAppended)
			{
				return false;
			}

			if (event->NextEntryOffset == 0)
			{
				break;
			}

			cursor += event->NextEntryOffset;
		}

		return true;
	}

	platform::PlatformStatus CreateNative(const platform::FileWatcherDesc& desc, platform::FileWatcherNative& native)
	{
		WCHAR widePath[ROOT_PATH_CAPACITY];

		if (!platform::detail::ConvertUTF8ToWidePath(desc.m_RootDirectory, widePath, ROOT_PATH_CAPACITY))
		{
			return platform::PlatformStatus::INVALID_ARGUMENT;
		}

		native.m_Directory = CreateFileW
		(
			widePath,
			FILE_LIST_DIRECTORY,
			FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
			nullptr,
			OPEN_EXISTING,
			FILE_FLAG_BACKUP_SEMANTICS |
				FILE_FLAG_OVERLAPPED, // BACKUP_SEMANTICS is what lets CreateFile open a folder
			nullptr
		);

		if (native.m_Directory == INVALID_HANDLE_VALUE)
		{
			return GetStatusFromLastError();
		}

		native.m_Event = CreateEventW(nullptr, TRUE, FALSE, nullptr);

		if (native.m_Event == nullptr)
		{
			return GetStatusFromLastError();
		}

		return IssueRead(native);
	}

	void DestroyNative(platform::FileWatcherNative& native)
	{
		if (native.m_IsReadPending)
		{
			// The kernel writes into m_EventBuffer until the read ends, so it must end before the buffer is freed.
			DWORD ignoredBytes = 0;
			CancelIoEx(native.m_Directory, &native.m_Overlapped);
			GetOverlappedResult(native.m_Directory, &native.m_Overlapped, &ignoredBytes, TRUE);
		}

		if (native.m_Directory != INVALID_HANDLE_VALUE)
		{
			CloseHandle(native.m_Directory);
		}

		if (native.m_Event != nullptr)
		{
			CloseHandle(native.m_Event);
		}
	}

	platform::PlatformStatus PollNative(platform::FileWatcherNative& native)
	{
		if (!native.m_IsReadPending)
		{
			const platform::PlatformStatus status = IssueRead(native);

			if (status != platform::PlatformStatus::OK)
			{
				return status;
			}
		}

		DWORD byteCount = 0;

		if (!GetOverlappedResult(native.m_Directory, &native.m_Overlapped, &byteCount, FALSE))
		{
			const DWORD error = GetLastError();

			if (error == ERROR_IO_INCOMPLETE)
			{
				return platform::PlatformStatus::OK;
			}

			native.m_IsReadPending = false;

			// ABORTED: the read was cancelled, for example because the thread that issued it ended. Issue it again.
			if (error != ERROR_OPERATION_ABORTED && error != ERROR_NOTIFY_ENUM_DIR)
			{
				return error == ERROR_ACCESS_DENIED ? platform::PlatformStatus::PERMISSION_DENIED
													: platform::PlatformStatus::IO_ERROR;
			}

			if (!AppendChange(native, platform::FileChangeType::OVERFLOWED, nullptr, 0, nullptr, 0))
			{
				return platform::PlatformStatus::OUT_OF_MEMORY;
			}

			return IssueRead(native);
		}

		native.m_IsReadPending = false;
		const bool isConverted = byteCount == 0 ? AppendChange(
													  native,
													  platform::FileChangeType::OVERFLOWED,
													  nullptr,
													  0,
													  nullptr,
													  0
												  ) // the kernel's queue overflowed
												: ConvertEvents(native, byteCount);

		if (!isConverted)
		{
			return platform::PlatformStatus::OUT_OF_MEMORY;
		}

		return IssueRead(native);
	}

#elif PLATFORM_HAS_LINUX_KERNEL
	// True when `row` watches the directory `relative` (same length, same text).
	bool IsWatchOfPath(const platform::FileWatcherNative& native, const WatchRow& row, const char* relative, u32 relativeLength)
	{
		if (row.m_DirectoryLength != relativeLength)
		{
			return false;
		}

		return std::memcmp(native.m_DirectoryText.m_Items + row.m_DirectoryOffset, relative, relativeLength) == 0;
	}

	platform::PlatformStatus AddWatch(platform::FileWatcherNative& native, const char* relativeDirectory, u32 relativeLength)
	{
		char fullPath[PATH_MAX];

		if (native.m_RootPathLength + 1 + relativeLength + 1 > sizeof(fullPath))
		{
			return platform::PlatformStatus::INVALID_ARGUMENT;
		}

		std::memcpy(fullPath, native.m_RootPath, native.m_RootPathLength);
		fullPath[native.m_RootPathLength] = '/';
		std::memcpy(fullPath + native.m_RootPathLength + 1, relativeDirectory, relativeLength);
		fullPath[native.m_RootPathLength + 1 + relativeLength] = '\0';

		const int descriptor = inotify_add_watch(native.m_InotifyDescriptor, fullPath, WATCH_MASK);

		if (descriptor < 0)
		{
			return GetStatusFromErrno();
		}

		// inotify returns the same descriptor for a directory it already watches.
		WatchRow* watched = nullptr;

		for (WatchRow& row : native.m_Watches)
		{
			if (row.m_WatchDescriptor == descriptor)
			{
				watched = &row;
				break;
			}
		}

		if (watched != nullptr)
		{
			watched->m_IsSeen = true;
		}

		// An unchanged path is not stored again, so that repeated scans do not grow the text block.
		if (watched != nullptr)
		{
			const bool isUnchanged = IsWatchOfPath(native, *watched, relativeDirectory, relativeLength);

			if (isUnchanged)
			{
				return platform::PlatformStatus::OK;
			}
		}

		const u32 offset = static_cast<u32>(native.m_DirectoryText.m_Count);

		if (!core::SetCount(native.m_DirectoryText, offset + relativeLength + 1))
		{
			return platform::PlatformStatus::OUT_OF_MEMORY;
		}

		if (relativeLength > 0)
		{
			std::memcpy(native.m_DirectoryText.m_Items + offset, relativeDirectory, relativeLength);
		}

		native.m_DirectoryText.m_Items[offset + relativeLength] = '\0';

		if (watched != nullptr) // the directory moved: its row takes the new path
		{
			watched->m_DirectoryOffset = offset;
			watched->m_DirectoryLength = relativeLength;

			return platform::PlatformStatus::OK;
		}

		WatchRow row;
		row.m_WatchDescriptor = descriptor;
		row.m_DirectoryOffset = offset;
		row.m_DirectoryLength = relativeLength;

		return core::Push(native.m_Watches, row) ? platform::PlatformStatus::OK
			: platform::PlatformStatus::OUT_OF_MEMORY;
	}

	bool IsDotEntry(const char* name)
	{
		return name[0] == '.' && (name[1] == '\0' || (name[1] == '.' && name[2] == '\0'));
	}

	// Handles one directory entry of AddSubtreeWatches: a directory gets a watch and is queued for descent, a file is
	// reported as ADDED when `reportFiles` is set. Returns the status that decides whether the scan goes on.
	platform::PlatformStatus WatchSubtreeChild(
		platform::FileWatcherNative& native,
		const char* childRelative,
		u32 childLength,
		bool isDirectory,
		bool reportFiles,
		std::vector<std::string>& directories
	)
	{
		if (!isDirectory)
		{
			if (!reportFiles)
			{
				return platform::PlatformStatus::OK;
			}

			const bool isAppended =
				AppendChange(native, platform::FileChangeType::ADDED, childRelative, childLength, nullptr, 0);

			if (!isAppended)
			{
				return platform::PlatformStatus::OUT_OF_MEMORY;
			}

			return platform::PlatformStatus::OK;
		}

		platform::PlatformStatus result = AddWatch(native, childRelative, childLength);

		if (result == platform::PlatformStatus::OK)
		{
			directories.emplace_back(childRelative, childLength);
		}

		// A child that this user may not read, or one removed between lstat and its watch, is skipped: its
		// siblings still need their watches.
		if (result == platform::PlatformStatus::NOT_FOUND ||
			result == platform::PlatformStatus::PERMISSION_DENIED)
		{
			result = platform::PlatformStatus::OK;
		}

		return result;
	}

	// Handles one entry found in `current`: dot entries, names too long and entries that cannot be examined are skipped
	// (status OK); a directory gets a watch and is queued, a file is reported when `reportFiles` is set.
	static platform::PlatformStatus ScanSubtreeEntry(
		platform::FileWatcherNative& native,
		const std::string& current,
		const char* entryName,
		bool reportFiles,
		std::vector<std::string>& directories
	)
	{
		if (IsDotEntry(entryName))
		{
			return platform::PlatformStatus::OK;
		}

		char childRelative[PATH_MAX];
		const u32 nameLength = static_cast<u32>(std::strlen(entryName));
		const u32 separatorLength = current.size() > 0 ? 1 : 0;

		if (current.size() + separatorLength + nameLength + 1 > sizeof(childRelative))
		{
			return platform::PlatformStatus::OK;
		}

		std::memcpy(childRelative, current.data(), current.size());
		childRelative[current.size()] = '/';
		std::memcpy(childRelative + current.size() + separatorLength, entryName, nameLength + 1);

		const u32 childLength = static_cast<u32>(current.size()) + separatorLength + nameLength;

		struct stat information;
		char childFull[PATH_MAX];
		const int written = std::snprintf(childFull, sizeof(childFull), "%s/%s", native.m_RootPath, childRelative);

		const bool isPathFitting = written > 0 && written < static_cast<int>(sizeof(childFull));

		if (!isPathFitting)
		{
			return platform::PlatformStatus::OK;
		}

		const int statResult = lstat(childFull, &information);

		if (statResult != 0)
		{
			return platform::PlatformStatus::OK;
		}

		return WatchSubtreeChild(native, childRelative, childLength, S_ISDIR(information.st_mode), reportFiles, directories);
	}

	// The status of an opendir that failed (errno still holds the reason). A directory removed again already is no failure.
	// One below the start directory that may not be read is skipped: its siblings still need their watches. The caller
	// hears about the start directory itself.
	platform::PlatformStatus GetFailedOpenStatus(bool isStartDirectory)
	{
		const platform::PlatformStatus status = errno == ENOENT ? platform::PlatformStatus::OK : GetStatusFromErrno();

		const bool isSkipped = status == platform::PlatformStatus::OK ||
			(!isStartDirectory &&
			 (status == platform::PlatformStatus::NOT_FOUND ||
			 	status == platform::PlatformStatus::PERMISSION_DENIED));

		return isSkipped ? platform::PlatformStatus::OK : status;
	}

	// Handles every entry of the open `directory` until one fails; that status is returned (OK when all went well).
	platform::PlatformStatus ScanDirectoryEntries(
		platform::FileWatcherNative& native,
		const std::string& current,
		DIR* directory,
		bool reportFiles,
		std::vector<std::string>& directories
	)
	{
		platform::PlatformStatus result = platform::PlatformStatus::OK;

		while (result == platform::PlatformStatus::OK)
		{
			const dirent* entry = readdir(directory);

			if (entry == nullptr)
			{
				break;
			}

			result = ScanSubtreeEntry(native, current, entry->d_name, reportFiles, directories);
		}

		return result;
	}

	// Watches every directory below `relativeDirectory`. With `reportFiles`, files found are reported as ADDED: they
	// were created before the new directory's watch existed, so no event for them will come.
	platform::PlatformStatus AddSubtreeWatches(
		platform::FileWatcherNative& native,
		const char* relativeDirectory,
		u32 relativeLength,
		bool reportFiles
	)
	{
		std::vector<std::string> directories;
		directories.emplace_back(relativeDirectory, relativeLength);
		bool isFirst = true;

		while (!directories.empty())
		{
			const std::string current = std::move(directories.back());
			directories.pop_back();
			const bool isStartDirectory = isFirst;
			isFirst = false;
			char fullPath[PATH_MAX];

			if (native.m_RootPathLength + 1 + current.size() + 1 > sizeof(fullPath))
			{
				return platform::PlatformStatus::INVALID_ARGUMENT;
			}

			std::memcpy(fullPath, native.m_RootPath, native.m_RootPathLength);
			fullPath[native.m_RootPathLength] = '/';
			std::memcpy(fullPath + native.m_RootPathLength + 1, current.data(), current.size());
			fullPath[native.m_RootPathLength + 1 + current.size()] = '\0';
			std::unique_ptr<DIR, int (*)(DIR*)> directoryHandle(opendir(fullPath), closedir);
			DIR* directory = directoryHandle.get();

			platform::PlatformStatus result = platform::PlatformStatus::OK;

			if (directory == nullptr)
			{
				result = GetFailedOpenStatus(isStartDirectory);
			}
			else
			{
				result = ScanDirectoryEntries(native, current, directory, reportFiles, directories);
			}

			if (result != platform::PlatformStatus::OK)
			{
				return result;
			}
		}

		return platform::PlatformStatus::OK;
	}

	bool HasWatchForPath(const platform::FileWatcherNative& native, const char* relative, u32 relativeLength)
	{
		for (const WatchRow& row : native.m_Watches)
		{
			const bool isSamePath = IsWatchOfPath(native, row, relative, relativeLength);

			if (isSamePath)
			{
				return true;
			}
		}

		return false;
	}

	const WatchRow* FindWatch(const platform::FileWatcherNative& native, int descriptor)
	{
		for (const WatchRow& row : native.m_Watches)
		{
			if (row.m_WatchDescriptor == descriptor)
			{
				return &row;
			}
		}

		return nullptr;
	}

	void RemoveWatchRow(platform::FileWatcherNative& native, int descriptor)
	{
		for (u64 i = 0; i < native.m_Watches.m_Count; ++i)
		{
			if (native.m_Watches.m_Items[i].m_WatchDescriptor == descriptor)
			{
				native.m_Watches.m_Items[i] = native.m_Watches.m_Items[native.m_Watches.m_Count - 1];
				--native.m_Watches.m_Count;

				return;
			}
		}
	}

	// Ends the watch of one row. The last row takes its place.
	void EndWatch(platform::FileWatcherNative& native, u64 index)
	{
		inotify_rm_watch(native.m_InotifyDescriptor, native.m_Watches.m_Items[index].m_WatchDescriptor);

		native.m_Watches.m_Items[index] = native.m_Watches.m_Items[native.m_Watches.m_Count - 1];
		--native.m_Watches.m_Count;
	}

	// Scans the whole tree again, because dropped events may have hidden new and moved directories. A watch whose
	// directory the scan does not find (moved out of the root, or no longer readable) ends: it would report under a path
	// that is no longer its own. Only those watches end, since each ending queues an event of its own, and ending all of
	// them could overflow the queue again.
	platform::PlatformStatus RescanWatches(platform::FileWatcherNative& native)
	{
		for (WatchRow& row : native.m_Watches)
		{
			// the root, which the scan starts from and does not add
			row.m_IsSeen = row.m_DirectoryLength == 0;
		}

		const platform::PlatformStatus status = AddSubtreeWatches(native, "", 0, false);

		if (status != platform::PlatformStatus::OK)
		{
			return status; // an unfinished scan says nothing about the directories it did not reach
		}

		u64 index = 0;

		while (index < native.m_Watches.m_Count)
		{
			if (native.m_Watches.m_Items[index].m_IsSeen)
			{
				++index;
			}
			else
			{
				EndWatch(native, index);
			}
		}

		return platform::PlatformStatus::OK;
	}

	// After a directory is moved away its watches would keep reporting under the old path, so they end here.
	// If it moved within the root, the IN_MOVED_TO that follows adds new watches.
	void RemoveWatchesUnder(platform::FileWatcherNative& native, const char* relative, u32 relativeLength)
	{
		u64 index = 0;

		while (index < native.m_Watches.m_Count)
		{
			const WatchRow row = native.m_Watches.m_Items[index];
			const char* directory = native.m_DirectoryText.m_Items + row.m_DirectoryOffset;
			const bool isLongEnough = row.m_DirectoryLength >= relativeLength;
			const bool isPrefix = isLongEnough ? std::memcmp(directory, relative, relativeLength) == 0 : false;
			const bool isUnder = isPrefix &&
				(row.m_DirectoryLength == relativeLength || directory[relativeLength] == '/');

			if (isUnder)
			{
				EndWatch(native, index);
				continue;
			}

			++index;
		}
	}

	platform::FileChangeType GetTypeFromMask(u32 mask)
	{
		if ((mask & IN_CREATE) != 0)
		{
			return platform::FileChangeType::ADDED;
		}

		if ((mask & IN_DELETE) != 0)
		{
			return platform::FileChangeType::REMOVED;
		}

		if ((mask & IN_MOVED_FROM) != 0)
		{
			return platform::FileChangeType::RENAMED_FROM;
		}

		if ((mask & IN_MOVED_TO) != 0)
		{
			return platform::FileChangeType::RENAMED_TO;
		}

		return platform::FileChangeType::MODIFIED;
	}

	// IN_Q_OVERFLOW: reports it, and in a recursive watch scans the tree again.
	static platform::PlatformStatus HandleOverflow(platform::FileWatcherNative& native)
	{
		if (!AppendChange(native, platform::FileChangeType::OVERFLOWED, nullptr, 0, nullptr, 0))
		{
			return platform::PlatformStatus::OUT_OF_MEMORY;
		}

		if (!native.m_IsRecursive)
		{
			return platform::PlatformStatus::OK;
		}

		// The dropped events may include the creation or the move of directories. A directory that vanished or may no
		// longer be read is skipped, as for a new directory below.
		const platform::PlatformStatus status = RescanWatches(native);
		const bool isSkipped =
			status == platform::PlatformStatus::NOT_FOUND || status == platform::PlatformStatus::PERMISSION_DENIED;

		return isSkipped ? platform::PlatformStatus::OK : status;
	}

	// A directory was created or moved in, or got readable: watches it and everything below it.
	static platform::PlatformStatus WatchNewDirectory(
		platform::FileWatcherNative& native,
		const char* relative,
		u32 relativeLength
	)
	{
		platform::PlatformStatus status = AddWatch(native, relative, relativeLength);

		if (status == platform::PlatformStatus::OK)
		{
			status = AddSubtreeWatches(native, relative, relativeLength, true);
		}

		// A directory that vanished between the event and the scan, or that this user may not read, stays unwatched.
		// Any other failure ends the poll.
		const bool isSkipped =
			status == platform::PlatformStatus::NOT_FOUND || status == platform::PlatformStatus::PERMISSION_DENIED;

		return isSkipped ? platform::PlatformStatus::OK : status;
	}

	platform::PlatformStatus HandleInotifyEvent(platform::FileWatcherNative& native, const inotify_event& event)
	{
		if ((event.mask & IN_Q_OVERFLOW) != 0)
		{
			return HandleOverflow(native);
		}

		if ((event.mask & IN_IGNORED) != 0) // the kernel dropped the watch: its directory went away
		{
			RemoveWatchRow(native, event.wd);

			return platform::PlatformStatus::OK;
		}

		if ((event.mask & IN_DELETE_SELF) != 0)
		{
			// the parent's IN_DELETE reports it; the root has no parent and simply goes quiet
			return platform::PlatformStatus::OK;
		}

		const WatchRow* row = FindWatch(native, event.wd);

		if (row == nullptr || event.len == 0)
		{
			return platform::PlatformStatus::OK;
		}

		// The relative path is built first: the calls below may move the tables that `row` and its text live in.
		char relative[PATH_MAX];
		const u32 nameLength = static_cast<u32>(std::strlen(event.name));
		const u32 directoryLength = row->m_DirectoryLength;
		const u32 separatorLength = directoryLength > 0 ? 1 : 0;

		if (directoryLength + separatorLength + nameLength + 1 > sizeof(relative))
		{
			return platform::PlatformStatus::OK;
		}

		if (directoryLength > 0)
		{
			std::memcpy(relative, native.m_DirectoryText.m_Items + row->m_DirectoryOffset, directoryLength);

			relative[directoryLength] = '/';
		}

		std::memcpy(relative + directoryLength + separatorLength, event.name, nameLength + 1);
		const u32 relativeLength = directoryLength + separatorLength + nameLength;

		if (!AppendChange(native, GetTypeFromMask(event.mask), relative, relativeLength, nullptr, 0))
		{
			return platform::PlatformStatus::OUT_OF_MEMORY;
		}

		if ((event.mask & IN_ISDIR) != 0 && (event.mask & IN_MOVED_FROM) != 0)
		{
			RemoveWatchesUnder(native, relative, relativeLength);

			return platform::PlatformStatus::OK;
		}

		const bool isDirectory = (event.mask & IN_ISDIR) != 0;
		const bool isNewDirectory = isDirectory && (event.mask & (IN_CREATE | IN_MOVED_TO)) != 0;
		// A directory skipped because it could not be read gets its watch when its attributes change. One that has a
		// watch is left alone, so that later changes of its attributes do not report its files again.
		const bool hasAttributeChange = isDirectory && (event.mask & IN_ATTRIB) != 0;
		const bool isUnwatchedDirectory = hasAttributeChange ? !HasWatchForPath(native, relative, relativeLength) : false;

		if ((isNewDirectory || isUnwatchedDirectory) && native.m_IsRecursive)
		{
			return WatchNewDirectory(native, relative, relativeLength);
		}

		return platform::PlatformStatus::OK;
	}

	platform::PlatformStatus CreateNative(const platform::FileWatcherDesc& desc, platform::FileWatcherNative& native)
	{
		const size_t rootLength = std::strlen(desc.m_RootDirectory);

		if (rootLength == 0 || rootLength >= sizeof(native.m_RootPath))
		{
			return platform::PlatformStatus::INVALID_ARGUMENT;
		}

		std::memcpy(native.m_RootPath, desc.m_RootDirectory, rootLength + 1);
		native.m_RootPathLength = static_cast<u32>(rootLength);

		while (native.m_RootPathLength > 1 && native.m_RootPath[native.m_RootPathLength - 1] == '/')
		{
			native.m_RootPath[--native.m_RootPathLength] = '\0';
		}

		struct stat information;

		if (stat(native.m_RootPath, &information) != 0)
		{
			return GetStatusFromErrno();
		}

		if (!S_ISDIR(information.st_mode))
		{
			return platform::PlatformStatus::INVALID_ARGUMENT;
		}

		native.m_InotifyDescriptor = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);

		if (native.m_InotifyDescriptor < 0)
		{
			return GetStatusFromErrno();
		}

		const platform::PlatformStatus status = AddWatch(native, "", 0);

		if (status != platform::PlatformStatus::OK || !native.m_IsRecursive)
		{
			return status;
		}

		return AddSubtreeWatches(native, "", 0, false);
	}

	void DestroyNative(platform::FileWatcherNative& native)
	{
		if (native.m_InotifyDescriptor != INVALID_DESCRIPTOR)
		{
			close(native.m_InotifyDescriptor); // also removes every watch
		}
	}

	// What to do after a failed read of the inotify descriptor (errno still holds the reason): `isDone` stays false for an
	// interrupted call, which is simply tried again; otherwise the poll ends with the returned status.
	platform::PlatformStatus HandleInotifyReadFailure(platform::FileWatcherNative& native, bool& isDone)
	{
		if (errno == EINTR)
		{
			isDone = false;

			return platform::PlatformStatus::OK;
		}

		isDone = true;

		if (errno == EAGAIN || errno == EWOULDBLOCK)
		{
			return platform::PlatformStatus::OK;
		}

		if (native.m_Pending.m_Count > 0)
		{
			native.m_ReportOverflow = true;
		}

		return GetStatusFromErrno();
	}

	// Handles every record of the `byteCount` bytes just read; the first failing status ends it.
	platform::PlatformStatus HandleInotifyBuffer(platform::FileWatcherNative& native, ssize_t byteCount)
	{
		ssize_t position = 0;

		while (position < byteCount)
		{
			// The kernel aligns each record to inotify_event and the buffer is aligned for it; the name follows.
			const inotify_event* event = reinterpret_cast<const inotify_event*>(native.m_EventBuffer + position);

			const platform::PlatformStatus status = HandleInotifyEvent(native, *event);

			if (status != platform::PlatformStatus::OK)
			{
				// The rest of the buffer is lost.
				native.m_ReportOverflow = true;
				native.m_NeedsRescan = native.m_IsRecursive;

				return status;
			}

			position += static_cast<ssize_t>(sizeof(inotify_event) + event->len);
		}

		return platform::PlatformStatus::OK;
	}

	// One read of the descriptor and the handling of what it returned. `isDone` is true when the poll is over.
	platform::PlatformStatus ReadInotifyEvents(platform::FileWatcherNative& native, bool& isDone)
	{
		const ssize_t byteCount = read(native.m_InotifyDescriptor, native.m_EventBuffer, native.m_EventBufferBytes);

		if (byteCount < 0)
		{
			return HandleInotifyReadFailure(native, isDone);
		}

		if (byteCount == 0)
		{
			isDone = true;

			return platform::PlatformStatus::OK;
		}

		const platform::PlatformStatus status = HandleInotifyBuffer(native, byteCount);
		isDone = status != platform::PlatformStatus::OK;

		return status;
	}

	platform::PlatformStatus PollNative(platform::FileWatcherNative& native)
	{
		if (native.m_NeedsRescan)
		{
			// As after a queue overflow: a directory that vanished or may not be read is skipped.
			const platform::PlatformStatus status = RescanWatches(native);
			const bool isSkipped =
				status == platform::PlatformStatus::NOT_FOUND || status == platform::PlatformStatus::PERMISSION_DENIED;

			if (status != platform::PlatformStatus::OK && !isSkipped)
			{
				native.m_ReportOverflow = true;

				return status;
			}

			native.m_NeedsRescan = false;
		}

		for (;;)
		{
			bool isDone = false;
			const platform::PlatformStatus status = ReadInotifyEvents(native, isDone);

			if (isDone)
			{
				return status;
			}
		}
	}

#else
	platform::PlatformStatus CreateNative(const platform::FileWatcherDesc&, platform::FileWatcherNative&)
	{
		return platform::PlatformStatus::NOT_SUPPORTED;
	}

	void DestroyNative(platform::FileWatcherNative&) {}

	platform::PlatformStatus PollNative(platform::FileWatcherNative&)
	{
		return platform::PlatformStatus::NOT_SUPPORTED;
	}

#endif
} // namespace

namespace platform
{
	platform::PlatformStatus CreateFileWatcher(const FileWatcherDesc& desc, FileWatcher& watcher)
	{
		const bool isAllocatorValid = core::IsValid(desc.m_Allocator);

		if (desc.m_RootDirectory == nullptr || desc.m_RootDirectory[0] == '\0' || !isAllocatorValid)
		{
			return platform::PlatformStatus::INVALID_ARGUMENT;
		}

		const u32 bufferBytes =
			desc.m_EventBufferBytes < MINIMUM_EVENT_BUFFER_BYTES
			? MINIMUM_EVENT_BUFFER_BYTES
			: desc.m_EventBufferBytes;
		platform::FileWatcherNative* native = static_cast<platform::FileWatcherNative*>
		(
			core::Allocate(desc.m_Allocator, sizeof(platform::FileWatcherNative), alignof(platform::FileWatcherNative))
		);

		if (native == nullptr)
		{
			return platform::PlatformStatus::OUT_OF_MEMORY;
		}

		new (native) platform::FileWatcherNative(desc.m_Allocator);
		native->m_IsRecursive = desc.m_IsRecursive;
		native->m_EventBufferBytes = bufferBytes;
		native->m_EventBuffer = static_cast<u8*>(core::Allocate(desc.m_Allocator, bufferBytes, EVENT_BUFFER_ALIGNMENT));

		platform::PlatformStatus status =
			native->m_EventBuffer != nullptr ? platform::PlatformStatus::OK : platform::PlatformStatus::OUT_OF_MEMORY;

		if (status == platform::PlatformStatus::OK)
		{
			status = CreateNative(desc, *native);
		}

		watcher.m_Native = native;

		if (status != platform::PlatformStatus::OK)
		{
			DestroyFileWatcher(watcher);
		}

		return status;
	}

	void DestroyFileWatcher(FileWatcher& watcher)
	{
		if (watcher.m_Native == nullptr)
		{
			return;
		}

		platform::FileWatcherNative* native = watcher.m_Native;
		DestroyNative(*native);
		const core::Allocator allocator = native->m_Allocator;
		core::Free(allocator, native->m_EventBuffer, native->m_EventBufferBytes, EVENT_BUFFER_ALIGNMENT);

		native->~FileWatcherNative();
		core::Free(allocator, native, sizeof(platform::FileWatcherNative), alignof(platform::FileWatcherNative));
		watcher.m_Native = nullptr;
	}

	platform::PlatformStatus PollFileWatcher(FileWatcher& watcher, FileChangeBatch& batch)
	{
		batch.m_Changes = nullptr;
		batch.m_Count = 0;

		if (watcher.m_Native == nullptr)
		{
			return platform::PlatformStatus::INVALID_ARGUMENT;
		}

		platform::FileWatcherNative& native = *watcher.m_Native;
		core::Clear(native.m_Text);
		core::Clear(native.m_Pending);

		if (native.m_ReportOverflow)
		{
			if (!AppendChange(native, platform::FileChangeType::OVERFLOWED, nullptr, 0, nullptr, 0))
			{
				return platform::PlatformStatus::OUT_OF_MEMORY;
			}

			native.m_ReportOverflow = false;
		}

		const platform::PlatformStatus status = PollNative(native);

		if (status != platform::PlatformStatus::OK)
		{
			// PollNative may already have consumed events or a previous overflow notification.
			native.m_ReportOverflow = true;

			return status;
		}

		const platform::PlatformStatus finishStatus = FinishBatch(native, batch);

		if (finishStatus != platform::PlatformStatus::OK)
		{
			native.m_ReportOverflow = native.m_Pending.m_Count > 0 || native.m_ReportOverflow;
		}

		return finishStatus;
	}

	void CollapseFileChanges(FileChangeBatch& batch)
	{
		u32 keptCount = 0;

		for (u32 i = 0; i < batch.m_Count; ++i)
		{
			bool isRepeat = false;

			for (u32 k = 0; k < keptCount && !isRepeat; ++k)
			{
				isRepeat = batch.m_Changes[k].m_Type == batch.m_Changes[i].m_Type &&
					IsSamePath(batch.m_Changes[k], batch.m_Changes[i]);
			}

			if (!isRepeat)
			{
				batch.m_Changes[keptCount++] = batch.m_Changes[i];
			}
		}

		batch.m_Count = keptCount;
	}
} // namespace platform
