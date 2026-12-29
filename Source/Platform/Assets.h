// Source/Platform/Assets.h
// Read-only access to data stored as plain files.
//
// How it works:
//   - An Asset is a plain record. Open/Read/Close are free functions.
//   - Every call returns a PlatformStatus.
//
// Files:
//   - Desktop: plain files under PlatformDesc::m_AssetRootDirectory.
//   - Mobile builds return UNAVAILABLE.
//   - Paths are relative and use '/'.
//
// Threads:
//   - An Asset must be used from one thread at a time (reading moves a file position on every backend).

#pragma once

#include <span>
#include <vector>

#include "Platform/PlatformConfig.h"

namespace platform
{
	struct PlatformContext;

	struct Asset
	{
		void* m_Native = nullptr; // FILE*; null = not open
		u64 m_SizeBytes = 0;
	};

	// True for a path an asset call accepts: not empty, relative, forward slashes only, no "." or ".." component, no
	// empty component, no control characters, and no Windows reserved device name (CON, PRN, AUX, NUL, COM1-9, LPT1-9).
	// Pure; the backends call it first.
	bool IsValidAssetPath(const char* path);

	// Joins root and path with one '/' into `output`; INVALID_ARGUMENT when the path is invalid or does not fit. Pure.
	[[nodiscard]] PlatformStatus JoinAssetPath(const char* root, const char* path, char* output, u32 outputCapacity);

	// NOT_FOUND when the asset does not exist, UNAVAILABLE on mobile builds.
	[[nodiscard]] PlatformStatus OpenAsset(const PlatformContext& context, const char* path, Asset& asset);

	// Reads up to output.size() bytes starting at byte `offset`; bytesRead tells how many arrived (fewer at the end).
	[[nodiscard]] PlatformStatus ReadAsset(Asset& asset, u64 offset, std::span<u8> output, u64& bytesRead);

	void CloseAsset(Asset& asset);

	// Open, read all, close. For shaders and fonts. The vector is resized to the asset size.
	// Returns OUT_OF_MEMORY when the file exceeds the limit or the allocation fails.
	[[nodiscard]] PlatformStatus ReadWholeAsset(const PlatformContext& context, const char* path, std::vector<u8>& bytes);
} // namespace platform
