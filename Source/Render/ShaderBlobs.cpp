// Source/Render/ShaderBlobs.cpp
// See ShaderBlobs.h.
#include "ShaderBlobs.h"

#include <cstdio>

#include "SDL3/SDL.h"

namespace render
{
	namespace
	{
		// longest "<directory>/<file name>" read; a longer path counts as not found
		constexpr size_t MAX_BLOB_PATH_LENGTH = 512;
	}  // namespace

	bool ReadShaderBlob(const char* directory, const char* fileName, std::vector<u8>& out)
	{
		char path[MAX_BLOB_PATH_LENGTH];
		const int length = std::snprintf(path, sizeof path, "%s/%s", directory, fileName);

		if (length < 0 || static_cast<size_t>(length) >= sizeof path)
		{
			return false;
		}

		size_t size = 0;
		void* data = SDL_LoadFile(path, &size);

		if (data == nullptr)
		{
			return false;
		}

		out.assign(static_cast<const u8*>(data), static_cast<const u8*>(data) + size);
		SDL_free(data);

		return true;
	}

	bool ReadPackagedPreviewShader(const char* fileName, std::vector<u8>& out)
	{
		return ReadShaderBlob("preview_cache", fileName, out);
	}

	bool ReadShaderBlobForBackend(
		const char* directory,
		const char* shader,
		const char* entry,
		bool usesSpirv,
		std::vector<u8>& spirv,
		std::vector<u8>& dxil
	)
	{
		spirv.clear();
		dxil.clear();
		char name[MAX_BLOB_PATH_LENGTH];
		std::snprintf(name, sizeof name, "%s.%s.%s", shader, entry, usesSpirv ? "spv" : "dxil");

		return ReadShaderBlob(directory, name, usesSpirv ? spirv : dxil);
	}
}  // namespace render
