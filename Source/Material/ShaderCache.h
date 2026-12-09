// Portable, compiler-independent cache entries for packaged shaders.

#pragma once

#include <span>
#include <string>
#include <vector>

#include "Material/ShaderService.h"

namespace material
{
	// Bump the version when the fixed compiler options or cache format change.
	u64 PortableShaderHash(const ShaderRequest& request);

	std::string PortableShaderCacheName(const ShaderRequest& request);

	bool EncodePortableShader
	(
		const ShaderRequest& request,
		std::span<const u8> blob,
		std::vector<u8>& data
	);

	bool DecodePortableShader
	(
		const ShaderRequest& request,
		std::span<const u8> data,
		std::vector<u8>& blob
	);

	bool StorePortableShader
	(
		const char* directory,
		const ShaderRequest& request,
		std::span<const u8> blob
	);

	bool LoadPortableShader
	(
		const char* directory,
		const ShaderRequest& request,
		std::vector<u8>& blob
	);
}
