// Source/Platform/ContentURI.h
// `content://` URIs (Android Storage Access Framework) for ReadWholeFile and WriteFileAtomically.
// A pure helper and one struct of function pointers, registered process-wide.
//
// Why:
//   - Such a URI is not a file system path, and opening it needs the platform's Java side.
//   - engine::platform cannot reach that side (it builds without SDL).
//   - The application plugs the two operations in.
//
// Who calls it:
//   - FileRead.cpp and FileWrite.cpp look the handler up.
//   - The editor host registers it on Android.

#pragma once

#include <span>

#include "Core/BasicTypes.h"
#include "Platform/PlatformConfig.h"

namespace platform
{
	// True when `path` starts with "content://"; false for null.
	[[nodiscard]] bool IsContentURI(const char* path);

	// Adds `count` bytes to the reader's destination. False when it cannot grow: the handler then stops reading.
	using ContentURIAppendFn = bool (*)(void* destination, const u8* bytes, u64 count);

	// Reads the whole content of `uri`, passing it to `append` in order, in as many pieces as it likes.
	using ContentURIReadFn = PlatformStatus (*)(const char* uri, void* userData, ContentURIAppendFn append, void* destination);

	// Replaces the content of `uri` with `bytes`.
	using ContentURIWriteFn = PlatformStatus (*)(const char* uri, std::span<const u8> bytes, void* userData);

	// A null function means the operation is NOT_SUPPORTED.
	struct ContentURIHandler
	{
		ContentURIReadFn m_Read = nullptr;
		ContentURIWriteFn m_Write = nullptr;
		void* m_UserData = nullptr; // passed to both; must outlive every call
	};

	// Replaces the registered handler; a default-constructed one clears it. Safe to call from any thread, but a call
	// already running keeps the handler it looked up.
	void SetContentURIHandler(const ContentURIHandler& handler);

	[[nodiscard]] ContentURIHandler GetContentURIHandler();
} // namespace platform
