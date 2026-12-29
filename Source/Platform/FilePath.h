// Source/Platform/FilePath.h
// Paths for std::filesystem calls on the files that FileRead.h and FileWrite.h open by their UTF-8 path.
//
// Why:
//   - Windows takes a plain path only up to 259 characters.
//   - FileRead.h and FileWrite.h take longer ones by using the long form of the path.
//   - So a call that checks or renames such a file needs that form too.
//   - It is only for these calls: it is not shown or stored.
//
// Who calls it:
//   - The editor's documents (Editor/DocumentSave.cpp).
//   - File lists (Editor/FileHandling.cpp).
//   - The Outliner's scene file (Editor/OutlinerPanel.cpp).

#pragma once

#include <filesystem>
#include <string>
#include <vector>

namespace platform
{
	std::filesystem::path MakeFilePath(const std::string& path);

	// A path as UTF-8 text.
	std::string MakePathText(const std::filesystem::path& path);

	// Renames the file `from` to `to`; a file already at `to` is replaced.
	bool RenameFile(const std::string& from, const std::string& to);

	// The paths of the files and folders in `folder`, in no order; false when it cannot be listed. For a folder whose path may
	// be long: std::filesystem of MinGW lists the working folder in place of one above 259 characters, prefix or not.
	bool ListFolder(const std::filesystem::path& folder, std::vector<std::filesystem::path>& entries);
} // namespace platform
