// source/render/TextureEncoders.h
// The one place that touches the vendored encoders (bc7enc_rdo for BC7, BC4, BC5; astcenc for ASTC 4x4). Internal to the
// texture compression step: use TextureCompression.h. Every function is safe to call from several threads at once.
#pragma once

#include <core/BasicTypes.h>

#include "TextureCompression.h"

namespace render
{
    // Encodes block rows [firstBlockRow, firstBlockRow + blockRowCount) of one RGBA8 level into `output`, which starts at
    // the first byte of that row range (blocksPerRow * CodecBlockBytes bytes per block row). Edge blocks repeat the last row
    // and column. ASTC runs one single-thread astcenc context per call, so give it many rows per call (BLOCK_ROWS_PER_JOB).
    bool EncodeBlockRows(
        TextureCodec codec,
        TextureRole role,
        bool isSrgb,
        CompressionQuality quality,
        const u8* rgba,
        u32 width,
        u32 height,
        u32 firstBlockRow,
        u32 blockRowCount,
        u8* output
    );

    // Decodes a whole level (see DecompressLevel for the channel conventions of the two-channel and one-channel roles).
    bool DecodeLevel(
        TextureCodec codec,
        TextureRole role,
        bool isSrgb,
        const u8* data,
        u64 size,
        u32 width,
        u32 height,
        u8* rgba
    );
}  // namespace render
