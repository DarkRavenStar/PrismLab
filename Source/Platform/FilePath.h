// Source/Platform/FilePath.h
// The path that the calls of std::filesystem take for a file the module reads and writes by its UTF-8 text.
// Why: Windows gives a plain path up to 259 characters. FileRead.h and FileWrite.h take longer ones, so a question about such
// a file, or its new name, has to use the same form of the path. That form is for the calls alone: it is not shown or stored.
// Who calls it: the editor's documents (Editor/DocumentFile.cpp), file lists (Editor/FileHandling.cpp) and the Outliner's
// scene file (Editor/OutlinerPanel.cpp).

#pragma once

#include <filesystem>
#include <string>

namespace platform
{
	std::filesystem::path MakeFilePath(const std::string& path);
} // namespace platform
