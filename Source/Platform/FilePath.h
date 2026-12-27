// Source/Platform/FilePath.h
// The path that the calls of std::filesystem take for a file the module reads and writes by its UTF-8 text.
// Why: Windows gives a plain path up to 259 characters. FileRead.h and FileWrite.h take longer ones, so a question about such
// a file, or its new name, has to use the same form of the path. That form is for the calls alone: it is not shown or stored.
// Who calls it: the editor's documents (Editor/DocumentFile.cpp), file lists (Editor/FileHandling.cpp) and the Outliner's
// scene file (Editor/OutlinerPanel.cpp).

#pragma once

#include <filesystem>
#include <string>
#include <vector>

namespace platform
{
	std::filesystem::path MakeFilePath(const std::string& path);

	// A path as UTF-8 text.
	std::string MakePathText(const std::filesystem::path& path);

	// Gives the file at `from` the name `to`, in place of a file that has it.
	bool RenameFile(const std::string& from, const std::string& to);

	// The paths of the files and folders in `folder`, in no order; false when it cannot be listed. For a folder whose path may
	// be long: std::filesystem of MinGW lists the working folder in place of one above 259 characters, prefix or not.
	bool ListFolder(const std::filesystem::path& folder, std::vector<std::filesystem::path>& entries);
} // namespace platform
