// source/render/TextureCompression.cpp
// Format choice, role classification, mip chains and the per-level compression driver; see TextureCompression.h.
#include "TextureCompression.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstring>

#include <jobs/JobSystem.h>

#include "PbrConstants.h"
#include "TextureEncoders.h"

namespace
{
    constexpr u32 USE_COLOR = 1u << 0;  // base colour or emissive
    constexpr u32 USE_DATA = 1u << 1;  // metallic-roughness
    constexpr u32 USE_NORMAL = 1u << 2;
    constexpr u32 USE_OCCLUSION = 1u << 3;

    constexpr u32 SRGB_LINEAR_TABLE_SIZE = 4096;  // linear -> sRGB lookup resolution
    constexpr f32 CHANNEL_MAX = 255.0f;
    constexpr u32 CHANNEL_COUNT = 4;
    constexpr f64 IDENTICAL_PSNR = 99.0;

    f32 SrgbToLinear(f32 encoded)
    {
        return encoded <= 0.04045f ? encoded / 12.92f : std::pow((encoded + 0.055f) / 1.055f, 2.4f);
    }

    f32 LinearToSrgb(f32 linear)
    {
        return linear <= 0.0031308f ? linear * 12.92f : 1.055f * std::pow(linear, 1.0f / 2.4f) - 0.055f;
    }

    const std::array<f32, 256>& SrgbDecodeTable()
    {
        static const std::array<f32, 256> table = []
        {
            std::array<f32, 256> values = {};
            for (u32 i = 0; i < values.size(); ++i)
            {
                values[i] = SrgbToLinear(static_cast<f32>(i) / CHANNEL_MAX);
            }
            return values;
        }();
        return table;
    }

    u8 LinearToSrgb8(f32 linear)
    {
        static const std::array<u8, SRGB_LINEAR_TABLE_SIZE + 1> table = []
        {
            std::array<u8, SRGB_LINEAR_TABLE_SIZE + 1> values = {};
            for (u32 i = 0; i < values.size(); ++i)
            {
                const f32 encoded = LinearToSrgb(static_cast<f32>(i) / static_cast<f32>(SRGB_LINEAR_TABLE_SIZE));
                values[i] = static_cast<u8>(std::lround(std::clamp(encoded, 0.0f, 1.0f) * CHANNEL_MAX));
            }
            return values;
        }();
        const f32 clamped = std::clamp(linear, 0.0f, 1.0f);
        return table[static_cast<size_t>(std::lround(clamped * static_cast<f32>(SRGB_LINEAR_TABLE_SIZE)))];
    }

    u8 ToByte(f32 unit)
    {
        return static_cast<u8>(std::lround(std::clamp(unit, 0.0f, 1.0f) * CHANNEL_MAX));
    }

    // One level down: a 2 x 2 box filter with edge clamping, in linear light for sRGB colour, renormalised for normals.
    render::MipImage Downsample(const render::MipImage& source, render::TextureRole role, bool isSrgb)
    {
        render::MipImage next;
        next.m_Width = std::max(1u, source.m_Width / 2);
        next.m_Height = std::max(1u, source.m_Height / 2);
        next.m_Rgba.resize(static_cast<size_t>(next.m_Width) * next.m_Height * CHANNEL_COUNT);
        const bool linearLight = isSrgb && role == render::TextureRole::COLOR;
        const std::array<f32, 256>& decode = SrgbDecodeTable();
        for (u32 y = 0; y < next.m_Height; ++y)
        {
            for (u32 x = 0; x < next.m_Width; ++x)
            {
                f32 sum[CHANNEL_COUNT] = {};
                for (u32 dy = 0; dy < 2; ++dy)
                {
                    for (u32 dx = 0; dx < 2; ++dx)
                    {
                        const u32 sourceX = std::min(x * 2 + dx, source.m_Width - 1);
                        const u32 sourceY = std::min(y * 2 + dy, source.m_Height - 1);
                        const u8* texel = &source.m_Rgba[(static_cast<size_t>(sourceY) * source.m_Width + sourceX) * 4];
                        for (u32 c = 0; c < CHANNEL_COUNT; ++c)
                        {
                            const bool decodeChannel = linearLight && c < 3;
                            sum[c] += decodeChannel ? decode[texel[c]] : static_cast<f32>(texel[c]) / CHANNEL_MAX;
                        }
                    }
                }
                u8* destination = &next.m_Rgba[(static_cast<size_t>(y) * next.m_Width + x) * 4];
                for (u32 c = 0; c < CHANNEL_COUNT; ++c)
                {
                    const f32 average = sum[c] * 0.25f;
                    destination[c] = (linearLight && c < 3) ? LinearToSrgb8(average) : ToByte(average);
                }
                if (role == render::TextureRole::NORMAL)
                {
                    f32 vector[3];
                    for (u32 c = 0; c < 3; ++c)
                    {
                        vector[c] = sum[c] * 0.5f - 1.0f;  // average of four unit values -> [-1, 1]: (sum / 4) * 2 - 1
                    }
                    const f32 length = std::sqrt(vector[0] * vector[0] + vector[1] * vector[1] + vector[2] * vector[2]);
                    if (length > 1e-6f)
                    {
                        for (u32 c = 0; c < 3; ++c)
                        {
                            destination[c] = ToByte(vector[c] / length * 0.5f + 0.5f);
                        }
                    }
                }
            }
        }
        return next;
    }

    // The encoder slot of the calling thread (TextureEncoderContexts): its scratch slot in the job system, or the last slot for
    // a thread that is not one of the system's (CurrentScratchSlot returns core::NO_SCRATCH_SLOT there).
    u32 CurrentEncoderSlot(const jobs::JobSystem* jobs, u32 slotCount)
    {
        if (jobs == nullptr)
        {
            return 0;
        }
        const u32 slot = jobs->CurrentScratchSlot();
        return slot < slotCount - 1 ? slot : slotCount - 1;
    }
}  // namespace

namespace render
{
    u32 FullMipCount(u32 width, u32 height)
    {
        u32 levels = 1;
        for (u32 size = std::max(width, height); size > 1; size >>= 1)
        {
            ++levels;
        }
        return levels;
    }

    bool CanBlockCompress(u32 width, u32 height)
    {
        return width >= BLOCK_DIMENSION && height >= BLOCK_DIMENSION && width % BLOCK_DIMENSION == 0
               && height % BLOCK_DIMENSION == 0;
    }

    TextureFormat ChooseTextureFormat(
        const TextureCodecSupport& support,
        TextureRole role,
        bool isSrgb,
        u32 width,
        u32 height
    )
    {
        const bool isColor = isSrgb && role == TextureRole::COLOR;
        // The sRGB variant of a colour image; BC5 and BC4 have none (never chosen for COLOR).
        const TextureFormat rgba8 = isColor ? TextureFormat::RGBA8_SRGB : TextureFormat::RGBA8;
        const TextureFormat bc7 = isColor ? TextureFormat::BC7_SRGB : TextureFormat::BC7;
        const TextureFormat astc = isColor ? TextureFormat::ASTC_4X4_SRGB : TextureFormat::ASTC_4X4;
        if (!CanBlockCompress(width, height))
        {
            return rgba8;
        }
        switch (role)
        {
            case TextureRole::NORMAL:
                if (support.m_Bc5)
                {
                    return TextureFormat::BC5;
                }
                if (support.m_Astc4x4)
                {
                    return astc;
                }
                return support.m_Bc7 ? bc7 : rgba8;
            case TextureRole::SINGLE_CHANNEL:
                if (support.m_Bc4)
                {
                    return TextureFormat::BC4;
                }
                if (support.m_Astc4x4)
                {
                    return astc;
                }
                return support.m_Bc7 ? bc7 : rgba8;
            case TextureRole::COLOR:
            case TextureRole::DATA:
                if (support.m_Bc7)
                {
                    return bc7;
                }
                return support.m_Astc4x4 ? astc : rgba8;
        }
        return rgba8;
    }

    std::vector<TextureRole> ClassifyModelImages(const ModelAsset& model)
    {
        std::vector<u32> usage(model.m_Images.size(), 0);
        const auto mark = [&](u32 image, u32 bit)
        {
            if (image < usage.size())
            {
                usage[image] |= bit;
            }
        };
        for (const ModelMaterial& material : model.m_Materials)
        {
            for (u32 slot = 0; slot < PBR_TEXTURE_SLOT_COUNT; ++slot)
            {
                u32 use = USE_DATA;  // metallic-roughness, specular, clearcoat and roughness stay four-channel data
                if (slot == PBR_SLOT_BASE_COLOR || slot == PBR_SLOT_EMISSIVE || slot == PBR_SLOT_SPECULAR_COLOR)
                {
                    use = USE_COLOR;
                }
                else if (slot == PBR_SLOT_NORMAL || slot == PBR_SLOT_CLEARCOAT_NORMAL)
                {
                    use = USE_NORMAL;
                }
                else if (slot == PBR_SLOT_OCCLUSION)
                {
                    use = USE_OCCLUSION;
                }
                mark(PbrSlotOf(material, slot).m_Image, use);
            }
        }
        std::vector<TextureRole> roles(model.m_Images.size(), TextureRole::DATA);
        for (size_t i = 0; i < roles.size(); ++i)
        {
            if (usage[i] == USE_NORMAL)
            {
                roles[i] = TextureRole::NORMAL;
            }
            else if (usage[i] == USE_OCCLUSION)
            {
                roles[i] = TextureRole::SINGLE_CHANNEL;
            }
            else
            {
                roles[i] = model.m_Images[i].m_IsSrgb ? TextureRole::COLOR : TextureRole::DATA;
            }
        }
        return roles;
    }

    std::vector<MipImage> BuildMipChain(const u8* rgba, u32 width, u32 height, TextureRole role, bool isSrgb)
    {
        std::vector<MipImage> chain;
        if (rgba == nullptr || width == 0 || height == 0)
        {
            return chain;
        }
        const u32 levels = FullMipCount(width, height);
        chain.reserve(levels);
        MipImage base;
        base.m_Width = width;
        base.m_Height = height;
        base.m_Rgba.assign(rgba, rgba + static_cast<size_t>(width) * height * CHANNEL_COUNT);
        chain.push_back(std::move(base));
        for (u32 level = 1; level < levels; ++level)
        {
            chain.push_back(Downsample(chain.back(), role, isSrgb));
        }
        return chain;
    }

    bool CompressTexture(
        const u8* rgba,
        u32 width,
        u32 height,
        TextureRole role,
        TextureFormat format,
        const CompressOptions& options,
        CompressedTexture& result
    )
    {
        result = {};
        if (rgba == nullptr || width == 0 || height == 0)
        {
            return false;
        }
        const bool isUncompressed = format == TextureFormat::RGBA8 || format == TextureFormat::RGBA8_SRGB;
        if (!isUncompressed && (!IsBlockCompressed(format) || !CanBlockCompress(width, height)))
        {
            return false;
        }
        const std::vector<MipImage> chain = BuildMipChain(rgba, width, height, role, IsSrgbFormat(format));
        result.m_Format = format;
        result.m_Role = role;
        result.m_Width = width;
        result.m_Height = height;
        // Encoder state for this call only: one slot per job-system thread, plus one for a calling thread outside the system.
        const u32 encoderSlotCount = options.m_Jobs != nullptr ? options.m_Jobs->ScratchSlotCount() + 1 : 1;
        TextureEncoderContexts encoderContexts;
        PrepareTextureEncoderContexts(encoderContexts, format, role, options.m_Quality, encoderSlotCount);
        u64 totalBytes = 0;
        for (const MipImage& mip : chain)
        {
            CompressedLevel level;
            level.m_Width = mip.m_Width;
            level.m_Height = mip.m_Height;
            level.m_Offset = totalBytes;
            level.m_Size = TextureLevelBytes(format, mip.m_Width, mip.m_Height);
            totalBytes += level.m_Size;
            result.m_Levels.push_back(level);
        }
        result.m_Data.resize(static_cast<size_t>(totalBytes));
        for (size_t index = 0; index < chain.size(); ++index)
        {
            const MipImage& mip = chain[index];
            u8* destination = result.m_Data.data() + result.m_Levels[index].m_Offset;
            if (!IsBlockCompressed(format))
            {
                std::memcpy(destination, mip.m_Rgba.data(), mip.m_Rgba.size());
                continue;
            }
            const u32 blockRows = (mip.m_Height + BLOCK_DIMENSION - 1) / BLOCK_DIMENSION;
            const u32 blocksPerRow = (mip.m_Width + BLOCK_DIMENSION - 1) / BLOCK_DIMENSION;
            const size_t rowBytes = static_cast<size_t>(blocksPerRow) * GetTextureFormatInfo(format).m_BytesPerBlock;
            std::atomic<bool> allSucceeded{ true };
            const auto encodeRows = [&](u32 begin, u32 end, u32 chunk)
            {
                MARK_UNUSED(chunk);
                const bool ok = EncodeBlockRows(
                    encoderContexts,
                    CurrentEncoderSlot(options.m_Jobs, encoderSlotCount),
                    mip.m_Rgba.data(),
                    mip.m_Width,
                    mip.m_Height,
                    begin,
                    end - begin,
                    destination + begin * rowBytes
                );
                if (!ok)
                {
                    allSucceeded.store(false);
                }
            };
            if (options.m_Jobs != nullptr)
            {
                options.m_Jobs->ParallelFor("CompressTextureLevel", blockRows, BLOCK_ROWS_PER_JOB, encodeRows);
            }
            else
            {
                encodeRows(0, blockRows, 0);
            }
            if (!allSucceeded.load())
            {
                result = {};
                return false;
            }
        }
        return true;
    }

    bool DecompressLevel(const CompressedTexture& texture, u32 level, std::vector<u8>& rgba)
    {
        if (level >= texture.m_Levels.size())
        {
            return false;
        }
        const CompressedLevel& info = texture.m_Levels[level];
        if (info.m_Offset + info.m_Size > texture.m_Data.size())
        {
            return false;
        }
        rgba.assign(static_cast<size_t>(info.m_Width) * info.m_Height * CHANNEL_COUNT, 0);
        const u8* source = texture.m_Data.data() + info.m_Offset;
        if (!IsBlockCompressed(texture.m_Format))
        {
            if (info.m_Size != rgba.size())
            {
                return false;
            }
            std::memcpy(rgba.data(), source, rgba.size());
            return true;
        }
        return DecodeLevel(
            texture.m_Format,
            texture.m_Role,
            source,
            info.m_Size,
            info.m_Width,
            info.m_Height,
            rgba.data()
        );
    }

    f64 PeakSignalToNoise(const u8* expected, const u8* actual, u64 pixelCount, u32 channelMask)
    {
        f64 squaredError = 0.0;
        u64 samples = 0;
        for (u64 pixel = 0; pixel < pixelCount; ++pixel)
        {
            for (u32 c = 0; c < CHANNEL_COUNT; ++c)
            {
                if ((channelMask & (1u << c)) != 0)
                {
                    const f64 difference =
                        static_cast<f64>(expected[pixel * 4 + c]) - static_cast<f64>(actual[pixel * 4 + c]);
                    squaredError += difference * difference;
                    ++samples;
                }
            }
        }
        if (samples == 0 || squaredError == 0.0)
        {
            return IDENTICAL_PSNR;
        }
        const f64 meanSquaredError = squaredError / static_cast<f64>(samples);
        return 10.0 * std::log10(static_cast<f64>(CHANNEL_MAX) * CHANNEL_MAX / meanSquaredError);
    }
}  // namespace render
