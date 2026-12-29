// Source/Render/TextureKTX2Writer.h
// A KTX2 file writer for plain 2D textures without supercompression.
//
// Why:
//   - Vendored libktx here is the reader side only (it has no writer1.c / writer2.c).
//   - So the container is serialised by this small function.
//
// How it works:
//   - The data format descriptor and the key/value block still come from libktx (vk2dfd, ktxHashList_Serialize).
//   - The file is read back by libktx's reader (ktxTexture2_CreateFromMemory), which checks it.
//   - Compiled with the libktx target because it needs its private headers.

#pragma once

#include <span>
#include <vector>

#include "Core/BasicTypes.h"

namespace render
{
	struct KTX2Level
	{
		const u8* m_Data = nullptr;
		u64 m_Size = 0;
	};

	struct KTX2KeyValue
	{
		const char* m_Key = nullptr;
		const u8* m_Value = nullptr;
		u32 m_ValueSize = 0;
	};

	// levels[0] is the base level; blockBytes is the size of one texel block (4 for R8G8B8A8, 8 or 16 for the block codecs).
	// Returns false for empty levels, zero dimensions or block size, or a descriptor or key/value serialization failure.
	bool WriteKTX2
	(
		u32 vkFormat,
		u32 width,
		u32 height,
		const std::vector<KTX2Level>& levels,
		u32 blockBytes,
		const std::vector<KTX2KeyValue>& keyValues,
		std::vector<u8>& bytes
	);

	// True when `descriptor` is the data format descriptor that WriteKTX2 writes for `vkFormat`.
	bool IsKTX2FormatDescriptor(u32 vkFormat, std::span<const u8> descriptor);
} // namespace render
