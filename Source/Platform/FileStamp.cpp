// Source/Platform/FileStamp.cpp
// See FileStamp.h.

#include "Platform/FileStamp.h"

#include <string>

#include "Core/Hash.h"
#include "Platform/FileRead.h"

namespace platform
{
	FileStamp MakeFileStamp(std::string_view content)
	{
		return
		{
			.m_Hash = core::HashBytes64(content.data(), content.size()),
			.m_Size = content.size(),
			.m_IsKnown = true,
		};
	}

	bool HasFileChanged(const char* path, const FileStamp& last)
	{
		std::string content;

		if (!TryReadWholeFile(path, content))
		{
			return false;
		}

		const FileStamp now = MakeFileStamp(content);

		return !last.m_IsKnown || now.m_Size != last.m_Size || now.m_Hash != last.m_Hash;
	}
} // namespace platform
