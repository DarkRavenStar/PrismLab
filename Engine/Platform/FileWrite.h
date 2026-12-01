// Engine/Platform/FileWrite.h
// Crash-safe file writing: the bytes go to a temporary file in the same folder and replace the target in one step.
// Paradigm: DOD. One free function, no state.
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
	constexpr const char* ATOMIC_WRITE_TEMPORARY_SUFFIX = ".tmp";

	// What happens to the temporary file when the final rename is refused.
	enum class FailedReplaceOp : u8
	{
		KEEP_TEMPORARY, // it may hold the only copy of new content (documents)
		REMOVE_TEMPORARY, // the content can be made again (caches), so no file piles up
	};

	// Writes `bytes` to `<path>.<process id>-<sequence>.tmp`, a name of its own for every call, flushes it to the disk,
	// then renames it over `path` (Windows: MoveFileExW with REPLACE_EXISTING and WRITE_THROUGH; elsewhere rename).
	// Writers of one path therefore never mix their bytes: the target holds what one of them wrote. On Windows a rename
	// can be refused while another writer replaces the same target. `path` is UTF-8. Returns:
	//   OK                the target holds the new bytes;
	//   INVALID_ARGUMENT  empty path;
	//   NOT_FOUND         the folder does not exist;
	//   PERMISSION_DENIED the temporary file or the replace was refused (read-only target, another program holds it open
	//                     without share-delete, e.g. an editor or a virus scanner);
	//   IO_ERROR          write, flush or close failed (disk full).
	// On any failure before the replace the temporary file is removed and the target is untouched. When only the replace
	// fails the old target is untouched and `failedReplace` decides: by default the temporary file stays, so the new content
	// is not lost (each such failed attempt leaves one file of its own).
	// Elsewhere than Windows the new file keeps the permissions of the file it replaces, where the file system allows it,
	// and the folder is flushed after the rename so the replacement itself survives a power cut (also as far as the file
	// system allows: a refused folder flush is not reported).
	[[nodiscard]] PlatformStatus WriteFileAtomically(
		const char* path,
		std::span<const u8> bytes,
		FailedReplaceOp failedReplace = FailedReplaceOp::KEEP_TEMPORARY
	);

	// The same for text: no copy into a byte vector first.
	[[nodiscard]] PlatformStatus WriteFileAtomically(const char* path, std::string_view text);
} // namespace platform
