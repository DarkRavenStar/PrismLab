// Source/Platform/FileWrite.h
// Filesystem writes use a temporary file in the same folder and replace the target in one step.
// One free function, no state.
// Why: opening the target with "wb" truncates it at once, so a crash, a full disk or a power cut in the middle of a save
// leaves the user with half a file and no old one. With a temporary file the target is either the old or the new content.
// Who calls it: document, settings, MaterialX and scene saving in Source/Editor and Source/Scene.

#pragma once

#include <span>
#include <string_view>

#include "Core/BasicTypes.h"
#include "Platform/PlatformConfig.h"

namespace platform
{
	// Suffix of the temporary file written next to the target.
	inline constexpr const char* ATOMIC_WRITE_TEMPORARY_SUFFIX = ".tmp";

	// What happens to the temporary file when the final rename is refused.
	enum class FailedReplaceOp : u8
	{
		KEEP_TEMPORARY, // it may hold the only copy of new content (documents)
		REMOVE_TEMPORARY, // the content can be made again (caches), so no file piles up
	};

	// Writes `bytes` to `<path>.<process id>-<sequence>.tmp`, a name of its own for every call, flushes it to the disk,
	// then renames it over `path` (Windows: MoveFileExW with REPLACE_EXISTING and WRITE_THROUGH; elsewhere rename).
	// A symbolic link to a file is followed: the file it names is replaced and the link stays.
	// Writers of one path therefore never mix their bytes: the target holds what one of them wrote. On Windows a rename
	// can be refused while another writer replaces the same target. `path` is UTF-8. Returns:
	//   OK                the target holds the new bytes;
	//   INVALID_ARGUMENT  empty path;
	//   NOT_FOUND         the folder does not exist;
	//   PERMISSION_DENIED the temporary file or the replace was refused (read-only target, another program holds it open
	//                     without share-delete, e.g. an editor or a virus scanner);
	//   IO_ERROR          write, flush or close failed (disk full), or symbolic links that loop or are more than 40 deep.
	// A pipe or a device (/dev/null, NUL) is written to directly and stays what it is.
	// For content:// paths, the registered handler performs the write; atomicity depends on the handler. After a write
	// that fails, the content read before it is written back.
	// For filesystem paths, failure before replacement leaves the target untouched; temporary-file cleanup is best effort.
	// If replacement fails, the target is untouched; `failedReplace` says whether to keep the temporary file or try to remove it.
	// By default it stays, preserving the new content; each failed attempt leaves one file of its own.
	// Elsewhere than Windows a chain of symbolic links is followed to its end (at most 40 deep), a file without write
	// permission is refused, and the new file keeps the permissions of the file it replaces, where the file system
	// allows it,
	// and the folder is flushed after the rename so the replacement itself survives a power cut (also as far as the file
	// system allows: a refused folder flush is not reported).
	[[nodiscard]] PlatformStatus WriteFileAtomically
	(
		const char* path,
		std::span<const u8> bytes,
		FailedReplaceOp failedReplace = FailedReplaceOp::KEEP_TEMPORARY
	);

	// The same for text: no copy into a byte vector first.
	[[nodiscard]] PlatformStatus WriteFileAtomically(const char* path, std::string_view text);

	// What WriteFileAtomicallyWithBackup did.
	struct BackupWriteResult
	{
		PlatformStatus m_Status = PlatformStatus::OK;
		bool m_HasBackup = false; // this call put a file at the backup path, also when the write then failed
		bool m_IsBackupRefused = false; // m_Status is about the backup: the target is as it was
	};

	// WriteFileAtomically that keeps what the file held at `backupPath`, in place of a file there. The path of the file
	// names the old or the new content at every moment.
	// Linux and Android: renameat2 with RENAME_EXCHANGE swaps the two files, so the backup is the replaced file itself and
	// holds what any other program wrote there until that moment.
	// Windows: no other program can open the file for writing while it is copied to the backup and renamed over. A program
	// that replaces it by a rename of its own in that time is not seen.
	// Elsewhere, and where the system refuses (some file systems, two volumes), the content is copied to `backupPath` right
	// before the rename: a write between the two is in neither file.
	// With no file at `path` it only writes. A failed write of the target keeps the temporary file.
	[[nodiscard]] BackupWriteResult WriteFileAtomicallyWithBackup
	(
		const char* path,
		std::span<const u8> bytes,
		const char* backupPath
	);
} // namespace platform
