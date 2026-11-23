// Source/Render/TextureEncoders.cpp
// Adapters from our RGBA8 levels to bc7enc_rdo (BC7, BC4, BC5) and astcenc (ASTC 4x4); see TextureEncoders.h.
#include "TextureEncoders.h"

#include <algorithm>
#include <cstring>

#include "astcenc.h"
#include "bc7decomp.h"
#include "bc7enc.h"
#include "rgbcx.h"

#include "Core/Log.h"

namespace
{
    constexpr u32 BLOCK_TEXELS = 16;  // 4 x 4
    constexpr u32 BLOCK_RGBA_BYTES = BLOCK_TEXELS * 4;
    constexpr u32 ASTC_BLOCK_BYTES = 16;
    constexpr u8 OPAQUE_ALPHA = 255;

    // bc7enc and rgbcx build lookup tables once; a function-local static makes that thread-safe for the job system.
    void EnsureEncodersInitialized()
    {
        static const bool initialized = []
        {
            bc7enc_compress_block_init();
            rgbcx::init();
            return true;
        }();
        MARK_UNUSED(initialized);
    }

    // BC7 knobs per quality. uber level and partition count trade encode time for quality (bc7enc_rdo README).
    void FillBc7Parameters(bc7enc_compress_block_params& parameters, bool isSrgb, render::CompressionQuality quality)
    {
        bc7enc_compress_block_params_init(&parameters);
        if (isSrgb)
        {
            bc7enc_compress_block_params_init_perceptual_weights(&parameters);
        }
        else
        {
            bc7enc_compress_block_params_init_linear_weights(&parameters);
        }
        switch (quality)
        {
            case render::CompressionQuality::FAST:
                parameters.m_uber_level = 0;
                parameters.m_max_partitions = 16;
                break;
            case render::CompressionQuality::BALANCED:
                parameters.m_uber_level = 1;
                parameters.m_max_partitions = 32;
                break;
            case render::CompressionQuality::HIGH:
                parameters.m_uber_level = BC7ENC_MAX_UBER_LEVEL;
                parameters.m_max_partitions = BC7ENC_MAX_PARTITIONS;
                parameters.m_mode17_partition_estimation_filterbank = false;
                break;
        }
    }

    float AstcQualityValue(render::CompressionQuality quality)
    {
        switch (quality)
        {
            case render::CompressionQuality::FAST:
                return ASTCENC_PRE_FAST;
            case render::CompressionQuality::BALANCED:
                return ASTCENC_PRE_MEDIUM;
            case render::CompressionQuality::HIGH:
                return ASTCENC_PRE_THOROUGH;
        }
        return ASTCENC_PRE_MEDIUM;
    }

    // Channel selection fed to astcenc: normals keep x and y (blue 0, alpha 1), one-channel images spread red over rgb.
    astcenc_swizzle AstcEncodeSwizzle(render::TextureRole role)
    {
        switch (role)
        {
            case render::TextureRole::NORMAL:
                return { ASTCENC_SWZ_R, ASTCENC_SWZ_G, ASTCENC_SWZ_0, ASTCENC_SWZ_1 };
            case render::TextureRole::SINGLE_CHANNEL:
                return { ASTCENC_SWZ_R, ASTCENC_SWZ_R, ASTCENC_SWZ_R, ASTCENC_SWZ_1 };
            case render::TextureRole::COLOR:
            case render::TextureRole::DATA:
                break;
        }
        return { ASTCENC_SWZ_R, ASTCENC_SWZ_G, ASTCENC_SWZ_B, ASTCENC_SWZ_A };
    }

    bool MakeAstcConfig(
        astcenc_config& config,
        render::TextureRole role,
        bool isSrgb,
        render::CompressionQuality quality
    )
    {
        const astcenc_profile profile = isSrgb ? ASTCENC_PRF_LDR_SRGB : ASTCENC_PRF_LDR;
        const astcenc_error status = astcenc_config_init(
            profile,
            render::BLOCK_DIMENSION,
            render::BLOCK_DIMENSION,
            1,
            AstcQualityValue(quality),
            0,
            &config
        );
        if (status != ASTCENC_SUCCESS)
        {
            CORE_LOG_ERROR("texture: astcenc config failed: %s", astcenc_get_error_string(status));
            return false;
        }
        if (role == render::TextureRole::NORMAL)
        {
            // Only x and y count: the constant blue and alpha must not steer the block mode choice.
            config.cw_b_weight = 0.0f;
            config.cw_a_weight = 0.0f;
        }
        return true;
    }

    // Copies the 4 x 4 block at (blockX, blockY) with edge replication.
    void GatherBlock(const u8* rgba, u32 width, u32 height, u32 blockX, u32 blockY, u8* block)
    {
        for (u32 row = 0; row < render::BLOCK_DIMENSION; ++row)
        {
            const u32 y = std::min(blockY * render::BLOCK_DIMENSION + row, height - 1);
            for (u32 column = 0; column < render::BLOCK_DIMENSION; ++column)
            {
                const u32 x = std::min(blockX * render::BLOCK_DIMENSION + column, width - 1);
                std::memcpy(
                    block + (row * render::BLOCK_DIMENSION + column) * 4,
                    rgba + (static_cast<size_t>(y) * width + x) * 4,
                    4
                );
            }
        }
    }

    bool EncodeAstcRows(
        astcenc_context*& slotContext,
        render::TextureRole role,
        bool isSrgb,
        render::CompressionQuality quality,
        const u8* rgba,
        u32 width,
        u32 height,
        u32 firstBlockRow,
        u32 blockRowCount,
        u8* output
    )
    {
        // The slot's context (TextureEncoderContexts): built by this thread on its first rows of the call, reset before reuse.
        if (slotContext == nullptr)
        {
            astcenc_config config;
            if (!MakeAstcConfig(config, role, isSrgb, quality))
            {
                return false;
            }
            const astcenc_error allocStatus = astcenc_context_alloc(&config, 1, &slotContext);
            if (allocStatus != ASTCENC_SUCCESS)
            {
                CORE_LOG_ERROR("texture: astcenc context failed: %s", astcenc_get_error_string(allocStatus));
                slotContext = nullptr;
                return false;
            }
        }
        else
        {
            astcenc_compress_reset(slotContext);
        }
        astcenc_context* context = slotContext;
        const u32 firstRow = firstBlockRow * render::BLOCK_DIMENSION;
        const u32 rowCount = std::min(blockRowCount * render::BLOCK_DIMENSION, height - firstRow);
        // astcenc reads the rows as a read-only image despite the non-const pointer type.
        void* slice = const_cast<u8*>(rgba + static_cast<size_t>(firstRow) * width * 4);
        astcenc_image image = { .dim_x = width,
                                .dim_y = rowCount,
                                .dim_z = 1,
                                .data_type = ASTCENC_TYPE_U8,
                                .data = &slice };
        const astcenc_swizzle swizzle = AstcEncodeSwizzle(role);
        const u32 blocksPerRow = (width + render::BLOCK_DIMENSION - 1) / render::BLOCK_DIMENSION;
        const size_t outputBytes = static_cast<size_t>(blocksPerRow) * blockRowCount * ASTC_BLOCK_BYTES;
        const astcenc_error status = astcenc_compress_image(context, &image, &swizzle, output, outputBytes, 0);
        if (status != ASTCENC_SUCCESS)
        {
            CORE_LOG_ERROR("texture: astcenc compress failed: %s", astcenc_get_error_string(status));
        }
        return status == ASTCENC_SUCCESS;
    }

    bool DecodeAstc(render::TextureRole role, bool isSrgb, const u8* data, u64 size, u32 width, u32 height, u8* rgba)
    {
        astcenc_config config;
        if (!MakeAstcConfig(config, role, isSrgb, render::CompressionQuality::FAST))
        {
            return false;
        }
        astcenc_context* context = nullptr;
        if (astcenc_context_alloc(&config, 1, &context) != ASTCENC_SUCCESS)
        {
            return false;
        }
        void* slice = rgba;
        astcenc_image image = { .dim_x = width,
                                .dim_y = height,
                                .dim_z = 1,
                                .data_type = ASTCENC_TYPE_U8,
                                .data = &slice };
        const astcenc_swizzle identity = { ASTCENC_SWZ_R, ASTCENC_SWZ_G, ASTCENC_SWZ_B, ASTCENC_SWZ_A };
        const astcenc_error status =
            astcenc_decompress_image(context, data, static_cast<size_t>(size), &image, &identity, 0);
        astcenc_context_free(context);
        return status == ASTCENC_SUCCESS;
    }
}  // namespace

namespace render
{
    TextureEncoderContexts::~TextureEncoderContexts()
    {
        for (astcenc_context* context : m_Astc)
        {
            if (context != nullptr)
            {
                astcenc_context_free(context);
            }
        }
    }

    void PrepareTextureEncoderContexts
    (
        TextureEncoderContexts& contexts,
        TextureFormat format,
        TextureRole role,
        CompressionQuality quality,
        u32 slotCount
    )
    {
        contexts.m_Format = format;
        contexts.m_Role = role;
        contexts.m_Quality = quality;
        contexts.m_Astc.assign(slotCount, nullptr);
    }

    bool EncodeBlockRows(
        TextureEncoderContexts& contexts,
        u32 slot,
        const u8* rgba,
        u32 width,
        u32 height,
        u32 firstBlockRow,
        u32 blockRowCount,
        u8* output
    )
    {
        const u32 blocksPerRow = (width + BLOCK_DIMENSION - 1) / BLOCK_DIMENSION;
        const u32 blockRows = (height + BLOCK_DIMENSION - 1) / BLOCK_DIMENSION;
        if (rgba == nullptr || output == nullptr || firstBlockRow + blockRowCount > blockRows || slot >= contexts.m_Astc.size())
        {
            return false;
        }
        const TextureFormat format = contexts.m_Format;
        const TextureRole role = contexts.m_Role;
        const CompressionQuality quality = contexts.m_Quality;
        const bool isSrgb = IsSrgbFormat(format);
        if (format == TextureFormat::ASTC_4X4 || format == TextureFormat::ASTC_4X4_SRGB)
        {
            return EncodeAstcRows
            (
                contexts.m_Astc[slot],
                role,
                isSrgb,
                quality,
                rgba,
                width,
                height,
                firstBlockRow,
                blockRowCount,
                output
            );
        }
        EnsureEncodersInitialized();
        bc7enc_compress_block_params bc7Parameters;
        FillBc7Parameters(bc7Parameters, isSrgb, quality);
        const u32 blockBytes = GetTextureFormatInfo(format).m_BytesPerBlock;
        u8 block[BLOCK_RGBA_BYTES];
        for (u32 blockRow = 0; blockRow < blockRowCount; ++blockRow)
        {
            for (u32 blockColumn = 0; blockColumn < blocksPerRow; ++blockColumn)
            {
                GatherBlock(rgba, width, height, blockColumn, firstBlockRow + blockRow, block);
                u8* destination = output + (static_cast<size_t>(blockRow) * blocksPerRow + blockColumn) * blockBytes;
                switch (format)
                {
                    case TextureFormat::BC7:
                    case TextureFormat::BC7_SRGB:
                        bc7enc_compress_block(destination, block, &bc7Parameters);
                        break;
                    case TextureFormat::BC5:
                        if (quality == CompressionQuality::FAST)
                        {
                            rgbcx::encode_bc5(destination, block, 0, 1, 4);
                        }
                        else
                        {
                            rgbcx::encode_bc5_hq(destination, block, 0, 1, 4);
                        }
                        break;
                    case TextureFormat::BC4:
                        if (quality == CompressionQuality::FAST)
                        {
                            rgbcx::encode_bc4(destination, block, 4);
                        }
                        else
                        {
                            rgbcx::encode_bc4_hq(destination, block, 4);
                        }
                        break;
                    default:  // uncompressed, or ASTC (handled above)
                        return false;
                }
            }
        }
        return true;
    }

    bool DecodeLevel(
        TextureFormat format,
        TextureRole role,
        const u8* data,
        u64 size,
        u32 width,
        u32 height,
        u8* rgba
    )
    {
        if (size != TextureLevelBytes(format, width, height))
        {
            return false;
        }
        const bool isSrgb = IsSrgbFormat(format);
        if (format == TextureFormat::ASTC_4X4 || format == TextureFormat::ASTC_4X4_SRGB)
        {
            return DecodeAstc(role, isSrgb, data, size, width, height, rgba);
        }
        EnsureEncodersInitialized();
        const u32 blocksPerRow = (width + BLOCK_DIMENSION - 1) / BLOCK_DIMENSION;
        const u32 blockRows = (height + BLOCK_DIMENSION - 1) / BLOCK_DIMENSION;
        const u32 blockBytes = GetTextureFormatInfo(format).m_BytesPerBlock;
        u8 block[BLOCK_RGBA_BYTES];
        for (u32 blockRow = 0; blockRow < blockRows; ++blockRow)
        {
            for (u32 blockColumn = 0; blockColumn < blocksPerRow; ++blockColumn)
            {
                const u8* source = data + (static_cast<size_t>(blockRow) * blocksPerRow + blockColumn) * blockBytes;
                switch (format)
                {
                    case TextureFormat::BC7:
                    case TextureFormat::BC7_SRGB:
                        static_assert(sizeof(bc7decomp::color_rgba) == 4, "bc7decomp texel is four bytes");
                        if (!bc7decomp::unpack_bc7(source, reinterpret_cast<bc7decomp::color_rgba*>(block)))
                        {
                            return false;
                        }
                        break;
                    case TextureFormat::BC5:
                        for (u32 texel = 0; texel < BLOCK_TEXELS; ++texel)
                        {
                            block[texel * 4 + 2] = 0;
                            block[texel * 4 + 3] = OPAQUE_ALPHA;
                        }
                        rgbcx::unpack_bc5(source, block, 0, 1, 4);
                        break;
                    case TextureFormat::BC4:
                        // unpack_bc4 writes the red byte of each texel (stride 4); the rest is set here.
                        rgbcx::unpack_bc4(source, block, 4);
                        for (u32 texel = 0; texel < BLOCK_TEXELS; ++texel)
                        {
                            block[texel * 4 + 1] = 0;
                            block[texel * 4 + 2] = 0;
                            block[texel * 4 + 3] = OPAQUE_ALPHA;
                        }
                        break;
                    default:  // uncompressed, or ASTC (handled above)
                        return false;
                }
                for (u32 row = 0; row < BLOCK_DIMENSION; ++row)
                {
                    const u32 y = blockRow * BLOCK_DIMENSION + row;
                    for (u32 column = 0; column < BLOCK_DIMENSION; ++column)
                    {
                        const u32 x = blockColumn * BLOCK_DIMENSION + column;
                        if (x < width && y < height)
                        {
                            std::memcpy(
                                rgba + (static_cast<size_t>(y) * width + x) * 4,
                                block + (row * BLOCK_DIMENSION + column) * 4,
                                4
                            );
                        }
                    }
                }
            }
        }
        return true;
    }
}  // namespace render
