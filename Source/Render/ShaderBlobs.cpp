// Source/Render/ShaderBlobs.cpp
// See ShaderBlobs.h.

#include "ShaderBlobs.h"

#include <cstdio>
#include <limits>

#include "SDL3/SDL.h"

namespace
{
	// longest "<directory>/<file name>" read; a longer path counts as not found
	constexpr size_t MAX_BLOB_PATH_LENGTH = 512;
}  // namespace

namespace render
{
	void DestroyShaderBlobBuffers(core::Allocator allocator, ShaderBlobBuffers& blobs)
	{
		core::FreeArray(allocator, blobs.m_Spirv.data(), blobs.m_Spirv.size());
		core::FreeArray(allocator, blobs.m_Dxil.data(), blobs.m_Dxil.size());
		blobs = {};
	}

	bool ReadShaderBlobForBackend
	(
		const char* directory,
		const char* shader,
		const char* entry,
		bool usesSpirv,
		core::Allocator allocator,
		ShaderBlobBuffers& blobs
	)
	{
		DestroyShaderBlobBuffers(allocator, blobs);
		char path[MAX_BLOB_PATH_LENGTH];
		const i32 length =
			std::snprintf(path, sizeof path, "%s/%s.%s.%s", directory, shader, entry, usesSpirv ? "spv" : "dxil");

		if (length < 0 || static_cast<size_t>(length) >= sizeof path)
		{
			return false;
		}

		SDL_IOStream* stream = SDL_IOFromFile(path, "rb");

		if (stream == nullptr)
		{
			return false;
		}

		const i64 size = SDL_GetIOSize(stream);

		// Shader descriptions carry a 32-bit byte count.
		constexpr u64 MAXIMUM_BLOB_BYTES = std::numeric_limits<u32>::max();

		if (size < 0 || static_cast<u64>(size) > MAXIMUM_BLOB_BYTES)
		{
			MARK_UNUSED(SDL_CloseIO(stream));

			return false;
		}

		u8* bytes = size > 0 ? core::AllocateArrayUninitialized<u8>(allocator, static_cast<u64>(size)) : nullptr;
		const bool hasStorage = size == 0 || bytes != nullptr;
		const size_t byteCount = static_cast<size_t>(size);
		const bool hasBytesToRead = hasStorage && size != 0;
		const size_t readCount = hasBytesToRead ? SDL_ReadIO(stream, bytes, byteCount) : 0;
		const bool isRead = hasStorage && readCount == byteCount;
		const bool isClosed = SDL_CloseIO(stream);

		if (!isRead || !isClosed)
		{
			core::FreeArray(allocator, bytes, static_cast<u64>(size));

			return false;
		}

		(usesSpirv ? blobs.m_Spirv : blobs.m_Dxil) = { bytes, static_cast<size_t>(size) };

		return true;
	}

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

	bool ReadShaderBlobForBackend
	(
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
