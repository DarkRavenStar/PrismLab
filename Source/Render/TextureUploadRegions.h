// Source/Render/TextureUploadRegions.h
// Upload bands of one texture level. The sizes it works from (block size, bytes per block, BlockRowBytes, TextureLevelBytes)
// are RenderFormat.h's table, which both backends size their uploads and readbacks from, so they cannot disagree (an RGBA16F
// readback is 8 bytes per pixel on SDL GPU and on native Vulkan alike).
//
// PlanTextureUploadRegions splits one level into bands of whole block rows that each fit the upload ring, so a level larger
// than the ring (a 4096x4096 RGBA8 level is 64 MiB, the ring is 32 MiB) is uploaded band by band, the ring recycled between
// them.

#pragma once

#include <vector>

#include "RenderFormat.h"

#include "Core/BasicTypes.h"

namespace render
{
	// One band of a level: pixel rows [m_FirstRow, m_FirstRow + m_RowCount) and where its bytes start in the packed level.
	struct TextureUploadRegion
	{
		u32 m_FirstRow = 0; // a multiple of the block height
		// a multiple of the block height, except the last band, which ends at the level's bottom edge
		u32 m_RowCount = 0;
		u64 m_SourceOffset = 0; // byte offset of the band in the tightly packed level
		u32 m_Bytes = 0; // byte size of the band, at most `ringBytes`
	};

	// Splits a `width` x `height` level of `format` into bands of whole block rows, each at most `ringBytes` bytes, top to
	// bottom, covering every row once. Empty when one block row alone is larger than `ringBytes` (the level cannot be uploaded
	// through that ring) or when the size or format is empty.
	void PlanTextureUploadRegions
	(
		u32 width,
		u32 height,
		TextureFormat format,
		u32 ringBytes,
		std::vector<TextureUploadRegion>& regions
	);
} // namespace render
