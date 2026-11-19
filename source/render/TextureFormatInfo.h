// source/render/TextureFormatInfo.h
// What a TextureFormat looks like in memory: its block size and bytes per block, and the sizes derived from them (a row of
// blocks, a whole mip level). Both backends size their uploads and readbacks from here, so they cannot disagree (an RGBA16F
// readback is 8 bytes per pixel on SDL GPU and on native Vulkan alike).
//
// Uncompressed formats are 1x1 blocks: one block is one pixel. Block-compressed formats (BC4/5/7, ASTC 4x4) store 4x4 pixels
// per block, so a 125x3 level is 32x1 blocks; their sizes round up to whole blocks.
//
// PlanTextureUploadRegions splits one level into bands of whole block rows that each fit the upload ring, so a level larger
// than the ring (a 4096x4096 RGBA8 level is 64 MiB, the ring is 32 MiB) is uploaded band by band, the ring recycled between
// them. The same idea as Godot's texture_upload_region_size_px (servers/rendering/rendering_device.cpp, texture_update).
#pragma once

#include <vector>

#include <core/BasicTypes.h>

#include "Device.h"

namespace render
{
    struct TextureFormatInfo
    {
        u32 m_BlockWidth = 1;  // pixels per block, across
        u32 m_BlockHeight = 1;  // pixels per block, down
        u32 m_BytesPerBlock = 0;  // 0 for TextureFormat::NONE
    };

    TextureFormatInfo GetTextureFormatInfo(TextureFormat format);

    inline bool IsBlockCompressed(TextureFormat format)
    {
        return GetTextureFormatInfo(format).m_BlockWidth > 1;
    }

    // Bytes of one pixel of an uncompressed format (RGBA8: 4, RGBA16F: 8, RGBA32F: 16, D32F and R32F: 4); 0 for a
    // block-compressed format, whose pixels have no whole byte size.
    u32 BytesPerPixel(TextureFormat format);

    // Bytes of one row of blocks of a level `width` pixels wide (tightly packed).
    u64 BlockRowBytes(TextureFormat format, u32 width);

    // Bytes of one tightly packed level of `width` x `height` pixels. In u64: a 16384x16384 RGBA32F level is 4 GiB.
    u64 TextureLevelBytes(TextureFormat format, u32 width, u32 height);

    // One band of a level: pixel rows [m_FirstRow, m_FirstRow + m_RowCount) and where its bytes start in the packed level.
    struct TextureUploadRegion
    {
        u32 m_FirstRow = 0;  // a multiple of the block height
        u32 m_RowCount = 0;  // a multiple of the block height, except the last band, which ends at the level's bottom edge
        u64 m_SourceOffset = 0;  // byte offset of the band in the tightly packed level
        u32 m_Bytes = 0;  // byte size of the band, at most `ringBytes`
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
}  // namespace render
