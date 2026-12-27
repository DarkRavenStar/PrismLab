// Source/Platform/FileStamp.h
// A stamp of the content a program last read from or wrote to a file, small enough to keep with the open document, and a
// check whether the file still holds that content. A save checks first, so that it does not replace a change another
// program made.
// The content decides, not the time of the last write: copy tools keep that time, some file systems round it, and a file
// that was only touched or checked out again has lost nothing.
// Free functions, no state. Paths are UTF-8 or content:// URIs, as in FileRead.h.
// Who calls it: the editor's documents (Editor/DocumentSave.cpp) and the Outliner's scene file (Editor/OutlinerPanel.cpp).

#pragma once

#include <string_view>

#include "Core/BasicTypes.h"

namespace platform
{
	struct FileStamp
	{
		u64 m_Hash = 0; // core::HashBytes64 of the content
		u64 m_Size = 0; // bytes
		bool m_IsKnown = false; // false: this program neither read nor wrote the file
	};

	FileStamp MakeFileStamp(std::string_view content);

	// True when the content of the file at `path` differs from `last`, the content this program last read or wrote, and always
	// when `last` is not known. Reads the whole file. False when there is no file or it cannot be read: the save that follows
	// reports why.
	bool HasFileChanged(const char* path, const FileStamp& last);
} // namespace platform
