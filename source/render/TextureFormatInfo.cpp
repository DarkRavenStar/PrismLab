// source/render/TextureFormatInfo.cpp
// See TextureFormatInfo.h.
#include "TextureFormatInfo.h"

#include <algorithm>

namespace
{
    constexpr u32 COMPRESSED_BLOCK_SIZE = 4;  // BC4/5/7 and ASTC 4x4: 4x4 pixels per block
    constexpr u32 BC4_BYTES_PER_BLOCK = 8;  // one channel, 64 bits per block
    constexpr u32 BC_ASTC_BYTES_PER_BLOCK = 16;  // BC5, BC7 and ASTC: 128 bits per block

    u32 DivideRoundingUp(u32 value, u32 divisor)
    {
        return value / divisor + (value % divisor != 0 ? 1u : 0u);
    }
}  // namespace

namespace render
{
    TextureFormatInfo GetTextureFormatInfo(TextureFormat format)
    {
        switch (format)
        {
            case TextureFormat::NONE:
                return {};
            case TextureFormat::RGBA8:
            case TextureFormat::RGBA8_SRGB:
            case TextureFormat::D32F:
            case TextureFormat::R32F:
                return { .m_BytesPerBlock = 4 };
            case TextureFormat::RGBA16F:
                return { .m_BytesPerBlock = 8 };
            case TextureFormat::RGBA32F:
                return { .m_BytesPerBlock = 16 };
            case TextureFormat::BC4:
                return { .m_BlockWidth = COMPRESSED_BLOCK_SIZE,
                         .m_BlockHeight = COMPRESSED_BLOCK_SIZE,
                         .m_BytesPerBlock = BC4_BYTES_PER_BLOCK };
            case TextureFormat::BC5:
            case TextureFormat::BC7:
            case TextureFormat::BC7_SRGB:
            case TextureFormat::ASTC_4X4:
            case TextureFormat::ASTC_4X4_SRGB:
                return { .m_BlockWidth = COMPRESSED_BLOCK_SIZE,
                         .m_BlockHeight = COMPRESSED_BLOCK_SIZE,
                         .m_BytesPerBlock = BC_ASTC_BYTES_PER_BLOCK };
        }
        return {};
    }

    u32 BytesPerPixel(TextureFormat format)
    {
        const TextureFormatInfo info = GetTextureFormatInfo(format);
        return info.m_BlockWidth == 1 && info.m_BlockHeight == 1 ? info.m_BytesPerBlock : 0;
    }

    u64 BlockRowBytes(TextureFormat format, u32 width)
    {
        const TextureFormatInfo info = GetTextureFormatInfo(format);
        return static_cast<u64>(DivideRoundingUp(width, info.m_BlockWidth)) * info.m_BytesPerBlock;
    }

    u64 TextureLevelBytes(TextureFormat format, u32 width, u32 height)
    {
        const TextureFormatInfo info = GetTextureFormatInfo(format);
        if (info.m_BytesPerBlock == 0)
        {
            return 0;
        }
        return BlockRowBytes(format, width) * DivideRoundingUp(height, info.m_BlockHeight);
    }

    void PlanTextureUploadRegions
    (
        u32 width,
        u32 height,
        TextureFormat format,
        u32 ringBytes,
        std::vector<TextureUploadRegion>& regions
    )
    {
        regions.clear();
        const TextureFormatInfo info = GetTextureFormatInfo(format);
        const u64 rowBytes = BlockRowBytes(format, width);
        if (width == 0 || height == 0 || rowBytes == 0 || rowBytes > ringBytes)
        {
            return;
        }
        const u32 blockRows = DivideRoundingUp(height, info.m_BlockHeight);
        // Block rows per band: as many as fit the ring (at least one, checked above).
        const u32 blockRowsPerBand = static_cast<u32>(std::min<u64>(ringBytes / rowBytes, blockRows));
        for (u32 blockRow = 0; blockRow < blockRows; blockRow += blockRowsPerBand)
        {
            const u32 bandBlockRows = std::min(blockRowsPerBand, blockRows - blockRow);
            const u32 firstRow = blockRow * info.m_BlockHeight;
            // The last band ends at the bottom edge, which need not be a whole block (a 4x2 BC7 mip is one block row).
            const u32 rowCount = std::min(bandBlockRows * info.m_BlockHeight, height - firstRow);
            regions.push_back
            (
                { .m_FirstRow = firstRow,
                  .m_RowCount = rowCount,
                  .m_SourceOffset = static_cast<u64>(blockRow) * rowBytes,
                  .m_Bytes = static_cast<u32>(bandBlockRows * rowBytes) }
            );
        }
    }
}  // namespace render
