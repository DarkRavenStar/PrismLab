// Source/Material/ShaderCache.h
// Portable, compiler-independent cache entries for packaged shaders.

#pragma once

#include <span>
#include <string>
#include <vector>

#include "Material/ShaderService.h"

namespace material
{
	// A larger cache file is a miss, found before it is read into memory: a compiled material takes some 100 KiB.
	inline constexpr u64 MAXIMUM_SHADER_CACHE_FILE_BYTES = 64ull << 20;

	// Bump the version when the fixed compiler options or cache format change.
	u64 PortableShaderHash(const ShaderRequest& request);

	// The name is derived from the request hash and ends in .bin.
	std::string PortableShaderCacheName(const ShaderRequest& request);

	// Replaces data; an empty blob returns false and leaves data empty.
	bool EncodePortableShader(const ShaderRequest& request, std::span<const u8> blob, std::vector<u8>& data);

	// Replaces blob; returns false with an empty blob for a mismatched, corrupt or empty entry.
	bool DecodePortableShader(const ShaderRequest& request, std::span<const u8> data, std::vector<u8>& blob);

	// directory must be non-null and exist; returns false if encoding or writing fails.
	bool StorePortableShader(const char* directory, const ShaderRequest& request, std::span<const u8> blob);

	// directory must be non-null; returns false and clears blob if reading or validation fails.
	bool LoadPortableShader(const char* directory, const ShaderRequest& request, std::vector<u8>& blob);
} // namespace material
