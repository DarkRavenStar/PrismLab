// Source/Platform/ContentUri.cpp
// The registered content:// handler (see ContentUri.h).
#include "Platform/ContentUri.h"

#include <cstring>
#include <mutex>

namespace
{
	constexpr const char CONTENT_URI_PREFIX[] = "content://";
	// without the terminator
	constexpr size_t CONTENT_URI_PREFIX_LENGTH = sizeof CONTENT_URI_PREFIX - 1;

	std::mutex s_HandlerMutex;
	platform::ContentUriHandler s_Handler; // guarded by s_HandlerMutex
} // namespace

namespace platform
{
	bool IsContentUri(const char* path)
	{
		return path != nullptr &&
			std::strncmp(path, CONTENT_URI_PREFIX, CONTENT_URI_PREFIX_LENGTH) == 0;
	}

	void SetContentUriHandler(const ContentUriHandler& handler)
	{
		const std::lock_guard<std::mutex> lock(s_HandlerMutex);
		s_Handler = handler;
	}

	ContentUriHandler GetContentUriHandler()
	{
		const std::lock_guard<std::mutex> lock(s_HandlerMutex);

		return s_Handler;
	}
} // namespace platform
