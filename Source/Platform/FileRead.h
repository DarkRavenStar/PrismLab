// Source/Platform/FileRead.h
// Reading a whole file by a UTF-8 path, the counterpart of FileWrite.h.
// Free functions, no state.
// Why: on Windows `std::fopen(char*)` reads the path in the ANSI code page, so a file saved under a folder with a non-ASCII
// name (a user name with an accent) could be written (wide API) but never read back. One reader opens through the wide API
// and checks `ferror`, which replaces the same fopen/fread loop that was hand-written in eight places.
// Who calls it: document, MaterialX, scene and settings loading, the CLI, the shader cache, glTF and texture-cache readers.

#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "Core/Array.h"
#include "Core/BasicTypes.h"
#include "Platform/PlatformConfig.h"

namespace platform
{
	// The `maximumBytes` that refuses nothing (the default of every reader below).
	inline constexpr u64 NO_FILE_SIZE_LIMIT = UINT64_MAX;

	// Reads the whole file at `path` (UTF-8) into `bytes`, replacing its content. Returns:
	//   OK                `bytes` holds the file;
	//   INVALID_ARGUMENT  null or empty path, or a path that is not valid UTF-8;
	//   NOT_FOUND         no such file or folder;
	//   PERMISSION_DENIED the file cannot be opened for reading;
	//   OUT_OF_MEMORY     the buffer could not grow to the file size, or the file is larger than `maximumBytes`;
	//   IO_ERROR          the read failed part-way (a short read is not a whole file).
	// On any failure `bytes` is left empty.
	// `maximumBytes` is checked against the size the file reports before anything is allocated (for a stream of unknown size,
	// before each chunk is added), so a settings or import reader can refuse a file of many gigabytes up front.
	// The std::vector and std::string forms below report OUT_OF_MEMORY only for a size the container cannot hold; when the
	// heap itself is exhausted they end the program. Use the core::Array form to get a status then too.
	[[nodiscard]] PlatformStatus ReadWholeFile(const char* path, core::Array<u8>& bytes, u64 maximumBytes = NO_FILE_SIZE_LIMIT);

	// The same for callers that hold the content as std::vector or std::string (text files).
	[[nodiscard]] PlatformStatus ReadWholeFile(const char* path, std::vector<u8>& bytes, u64 maximumBytes = NO_FILE_SIZE_LIMIT);

	[[nodiscard]] PlatformStatus ReadWholeFile(const char* path, std::string& text, u64 maximumBytes = NO_FILE_SIZE_LIMIT);

	// True when the file was read whole (ReadWholeFile returned OK); for callers that only branch on success.
	template <typename Buffer>
	[[nodiscard]] bool TryReadWholeFile(const char* path, Buffer& out, u64 maximumBytes = NO_FILE_SIZE_LIMIT)
	{
		return ReadWholeFile(path, out, maximumBytes) == PlatformStatus::OK;
	}
} // namespace platform
