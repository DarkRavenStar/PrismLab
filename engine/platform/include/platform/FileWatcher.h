// engine/platform/include/platform/FileWatcher.h
// Reports file changes under one directory, for shader and asset hot reload.
// Paradigm: DOD. A watcher is a plain record owned by the caller; the calls are free functions.
//
// No thread is started here. PollFileWatcher never blocks and is meant to be called from the frame loop or a job; one
// caller at a time. The operating system queues changes between polls.
//   Windows: ReadDirectoryChangesW with OVERLAPPED I/O on one directory handle; the poll checks the completed read.
//   Linux, Android, HarmonyOS: a non-blocking inotify descriptor with one watch per directory.
//
// USAGE:
//   platform::FileWatcher watcher;
//   platform::CreateFileWatcher({ .m_RootDirectory = "shaders", .m_Allocator = allocator }, watcher);
//   platform::FileChangeBatch batch;
//   if (platform::PollFileWatcher(watcher, batch) == platform::PlatformStatus::OK)
//   {
//       platform::CollapseFileChanges(batch);
//       for (u32 i = 0; i < batch.m_Count; ++i) { Reload(batch.m_Changes[i].m_RelativePath); }
//   }
//   platform::DestroyFileWatcher(watcher);
#pragma once

#include <core/Allocator.h>
#include <platform/PlatformConfig.h>

namespace platform
{
    constexpr u32 FILE_WATCHER_DEFAULT_BUFFER_BYTES = 64 * 1024;

    enum class FileChangeKind : u8
    {
        ADDED,
        REMOVED,
        MODIFIED,
        RENAMED_FROM,  // the old name; RENAMED_TO follows when the new name is inside the watched folder
        RENAMED_TO,
        OVERFLOWED,  // the system dropped changes: treat every file as changed. m_RelativePath is empty.
    };

    struct FileChange
    {
        const char* m_RelativePath = "";  // UTF-8, '/' separated, relative to the root, zero terminated
        u32 m_PathLength = 0;
        FileChangeKind m_Kind = FileChangeKind::MODIFIED;
    };

    // The changes found by one poll. The pointers stay valid until the next poll or until the watcher is destroyed.
    struct FileChangeBatch
    {
        FileChange* m_Changes = nullptr;
        u32 m_Count = 0;
    };

    struct FileWatcherDesc
    {
        const char* m_RootDirectory = nullptr;  // must exist; UTF-8
        bool m_IsRecursive = true;
        u32 m_EventBufferBytes = FILE_WATCHER_DEFAULT_BUFFER_BYTES;  // larger = fewer OVERFLOWED events in bursts
        core::Allocator m_Allocator = core::HeapAllocator();  // owns all the watcher's memory until destroyed
    };

    struct FileWatcherNative;

    struct FileWatcher
    {
        FileWatcherNative* m_Native = nullptr;
    };

    // NOT_FOUND when the root does not exist; NOT_SUPPORTED on a platform with no watcher.
    PlatformStatus CreateFileWatcher(const FileWatcherDesc& desc, FileWatcher& watcher);

    void DestroyFileWatcher(FileWatcher& watcher);

    // Collects what happened since the last poll into `batch` (m_Count 0 when nothing did). Never blocks.
    PlatformStatus PollFileWatcher(FileWatcher& watcher, FileChangeBatch& batch);

    // Removes repeats in place: one save usually reports several MODIFIED events. Keeps the first change of each
    // (path, kind) pair and the order of the rest. Pure.
    void CollapseFileChanges(FileChangeBatch& batch);
}  // namespace platform
