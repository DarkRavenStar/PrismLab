// Engine/Platform/ContentUri.h
// `content://` URIs (Android Storage Access Framework) for ReadWholeFile and WriteFileAtomically.
// Paradigm: DOD. A pure helper and one struct of function pointers, registered process-wide.
// Why: such a URI is not a file system path, and opening it needs the platform's Java side, which engine::platform (it
// builds without SDL) cannot reach. The application plugs the two operations in.
// Who calls it: FileRead.cpp and FileWrite.cpp look the handler up; the editor host registers it on Android.
#pragma once

#include <span>

#include "Core/BasicTypes.h"
#include "Platform/PlatformConfig.h"

namespace platform
{
	// True when `path` starts with "content://"; false for null.
	[[nodiscard]] bool IsContentUri(const char* path);

	// Adds `count` bytes to the reader's destination. False when it cannot grow: the handler then stops reading.
	using ContentUriAppendFn = bool (*)(void* destination, const u8* bytes, u64 count);

	// Reads the whole content of `uri`, passing it to `append` in order, in as many pieces as it likes.
	using ContentUriReadFn =
		PlatformStatus (*)(const char* uri, void* userData, ContentUriAppendFn append, void* destination);

	// Replaces the content of `uri` with `bytes`.
	using ContentUriWriteFn = PlatformStatus (*)(const char* uri, std::span<const u8> bytes, void* userData);

	// A null function means the operation is NOT_SUPPORTED.
	struct ContentUriHandler
	{
		ContentUriReadFn m_Read = nullptr;
		ContentUriWriteFn m_Write = nullptr;
		void* m_UserData = nullptr; // passed to both; must outlive every call
	};

	// Replaces the registered handler; a default-constructed one clears it. Safe to call from any thread, but a call
	// already running keeps the handler it looked up.
	void SetContentUriHandler(const ContentUriHandler& handler);

	[[nodiscard]] ContentUriHandler GetContentUriHandler();
} // namespace platform
