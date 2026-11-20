// source/render/TextureEncoders.h
// The one place that touches the vendored encoders (bc7enc_rdo for BC7, BC4, BC5; astcenc for ASTC 4x4). Internal to the
// texture compression step: use TextureCompression.h. Every function is safe to call from several threads at once.
#pragma once

#include <vector>

#include <core/BasicTypes.h>

#include "TextureCompression.h"

struct astcenc_context;  // astcenc.h

namespace render
{
    // The encoder state one CompressTexture call owns: one astcenc context per job-system scratch slot
    // (jobs::JobSystem::CurrentScratchSlot; the last slot is for a calling thread that is not one of the system's), each made
    // by its slot's thread on first use with the call's settings and freed when the call ends. A context is single-threaded
    // (astcenc_context_alloc with one thread), and no two threads share a slot, so no context is used twice at once.
    // Building one costs milliseconds (block mode tables): it is paid once per slot per image, not per block row, and nothing
    // outlives the call (no thread_local state on the workers).
    struct TextureEncoderContexts
    {
        TextureFormat m_Format = TextureFormat::NONE;
        TextureRole m_Role = TextureRole::COLOR;
        CompressionQuality m_Quality = CompressionQuality::BALANCED;
        std::vector<astcenc_context*> m_Astc;  // per slot; null until that slot's thread first encodes ASTC

        TextureEncoderContexts() = default;
        TextureEncoderContexts(const TextureEncoderContexts&) = delete;
        TextureEncoderContexts& operator=(const TextureEncoderContexts&) = delete;
        ~TextureEncoderContexts();
    };

    // Sizes `contexts` for `slotCount` slots with the settings of one call (no context is built yet).
    void PrepareTextureEncoderContexts
    (
        TextureEncoderContexts& contexts,
        TextureFormat format,
        TextureRole role,
        CompressionQuality quality,
        u32 slotCount
    );

    // Encodes block rows [firstBlockRow, firstBlockRow + blockRowCount) of one RGBA8 level into `output`, which starts at
    // the first byte of that row range (blocksPerRow * m_BytesPerBlock of the format per block row). Edge blocks repeat the last row
    // and column. ASTC uses the context of `slot` in `contexts` (format, role and quality come from there), so give it many rows
    // per call (BLOCK_ROWS_PER_JOB).
    bool EncodeBlockRows(
        TextureEncoderContexts& contexts,
        u32 slot,
        const u8* rgba,
        u32 width,
        u32 height,
        u32 firstBlockRow,
        u32 blockRowCount,
        u8* output
    );

    // Decodes a whole level (see DecompressLevel for the channel conventions of the two-channel and one-channel roles).
    bool DecodeLevel(
        TextureFormat format,  // a block-compressed format; its sRGB variant encodes sRGB-weighted
        TextureRole role,
        const u8* data,
        u64 size,
        u32 width,
        u32 height,
        u8* rgba
    );
}  // namespace render
