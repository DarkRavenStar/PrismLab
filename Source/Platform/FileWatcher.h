// Source/Platform/FileWatcher.h
// Reports file changes under one directory, meant for shader and asset hot reload.
//
// Status:
//   - Not used by the application yet. Only tests use it.
//   - It builds as engine::platform_study.
//   - A watcher is a plain record owned by the caller. The calls are free functions.
//
// Threads:
//   - No thread is started here.
//   - PollFileWatcher never blocks and is meant to be called from the frame loop or a job.
//   - One caller at a time.
//   - The operating system queues changes between polls.
//
// Backends:
//   - Windows: ReadDirectoryChangesW with OVERLAPPED I/O on one directory handle. The poll checks the completed read.
//   - Linux, Android, OpenHarmony/HarmonyOS: a non-blocking inotify descriptor with one watch per directory.
//
// USAGE:
//   platform::FileWatcher watcher;
//   const platform::FileWatcherDesc desc{ .m_RootDirectory = "shaders", .m_Allocator = allocator };
//   if (platform::CreateFileWatcher(desc, watcher) != platform::PlatformStatus::OK) { return; }
//   platform::FileChangeBatch batch;
//   if (platform::PollFileWatcher(watcher, batch) == platform::PlatformStatus::OK)
//   {
//       platform::CollapseFileChanges(batch);
//       for (u32 i = 0; i < batch.m_Count; ++i) { Reload(batch.m_Changes[i].m_RelativePath); }
//   }
//   platform::DestroyFileWatcher(watcher);

#pragma once

#include "Core/Allocator.h"
#include "Platform/PlatformConfig.h"

namespace platform
{
	inline constexpr u32 FILE_WATCHER_DEFAULT_BUFFER_BYTES = 64 * 1024;

	enum class FileChangeType : u8
	{
		ADDED,
		REMOVED,
		MODIFIED,
		RENAMED_FROM, // the old name; RENAMED_TO follows when the new name is inside the watched folder
		RENAMED_TO,
		OVERFLOWED, // the system dropped changes: treat every file as changed. m_RelativePath is empty.
	};

	struct FileChange
	{
		// UTF-8, '/' separated, relative to the root, zero terminated
		const char* m_RelativePath = "";
		u32 m_PathLength = 0;
		FileChangeType m_Type = FileChangeType::MODIFIED;
	};

	// The changes found by one poll. The pointers stay valid until the next poll or until the watcher is destroyed.
	struct FileChangeBatch
	{
		FileChange* m_Changes = nullptr;
		u32 m_Count = 0;
	};

	struct FileWatcherDesc
	{
		const char* m_RootDirectory = nullptr; // must exist; UTF-8
		bool m_IsRecursive = true;
		// larger = fewer OVERFLOWED events in bursts
		u32 m_EventBufferBytes = FILE_WATCHER_DEFAULT_BUFFER_BYTES;
		// owns all the watcher's memory until destroyed
		core::Allocator m_Allocator = core::HeapAllocator();
	};

	struct FileWatcherNative;

	struct FileWatcher
	{
		FileWatcherNative* m_Native = nullptr;
	};

	// NOT_FOUND when the root does not exist; NOT_SUPPORTED on a platform with no watcher.
	[[nodiscard]] PlatformStatus CreateFileWatcher(const FileWatcherDesc& desc, FileWatcher& watcher);

	void DestroyFileWatcher(FileWatcher& watcher);

	// Collects what happened since the last poll into `batch` (m_Count 0 when nothing did). Never blocks.
	[[nodiscard]] PlatformStatus PollFileWatcher(FileWatcher& watcher, FileChangeBatch& batch);

	// Removes repeats in place: one save usually reports several MODIFIED events. Keeps the first change of each
	// (path, kind) pair and the order of the rest. Pure.
	void CollapseFileChanges(FileChangeBatch& batch);
} // namespace platform
