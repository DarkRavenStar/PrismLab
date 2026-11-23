// Source/Render/TextureFormatInfo.cpp
// See TextureFormatInfo.h.
#include "TextureFormatInfo.h"

#include <algorithm>

namespace render
{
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
        const TextureFormatInfo& info = GetTextureFormatInfo(format);
        const u64 rowBytes = BlockRowBytes(format, width);
        if (width == 0 || height == 0 || rowBytes == 0 || rowBytes > ringBytes)
        {
            return;
        }
        const u32 blockRows = detail::DivideRoundingUp(height, info.m_BlockHeight);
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
