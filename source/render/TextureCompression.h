// source/render/TextureCompression.h
// GPU texture compression for model images (host-free: no SDL, so it tests with every compiler).
//
//   BC7 (colour, data), BC5 (normal maps), BC4 (one channel) on desktop; ASTC 4x4 on Android and HarmonyOS; RGBA8 when the
//   device supports none of them or the image is not a whole number of 4 x 4 blocks.
//
//   const render::TextureCodecSupport support = render::QueryTextureCodecSupport(device.m_Capabilities);  // Device.h
//   const render::TextureFormatChoice choice = render::ChooseTextureFormat(support, render::TextureRole::NORMAL, false, w, h);
//   render::CompressedTexture texture;
//   render::CompressTexture(rgba, w, h, render::TextureRole::NORMAL, choice, { .m_Jobs = &jobs }, texture);
//   // texture.m_Levels[i] is one mip level: texture.m_Data.data() + m_Offset, m_Size bytes, ready for UploadToTextureLevel.
//
// The choice is made in one function (ChooseTextureFormat); the native Vulkan backend only has to fill TextureCodecSupport.
// Mip chains are built here (sRGB-correct box filter) and each level is compressed on its own.
// Compressed results are stored in a small cache file (TextureCache.h). The reasoning is private (design note, see README).
#pragma once

#include <vector>

#include <core/BasicTypes.h>

#include "ModelAsset.h"

namespace jobs
{
    class JobSystem;
}

namespace render
{
    // The block codec family of a texture. RGBA8 is the uncompressed fallback and goes through the same cache and upload path.
    enum class TextureCodec : u8
    {
        RGBA8,  // 4 bytes per pixel
        BC7,  // 16 bytes per 4 x 4 block, four channels
        BC5,  // 16 bytes per block, two channels (red, green): normal map x and y
        BC4,  // 8 bytes per block, one channel (red)
        ASTC_4X4,  // 16 bytes per block, four channels; two-channel and one-channel roles use the same format (see TextureRole)
    };

    // What an image is used for; it decides the codec and the channels that matter.
    enum class TextureRole : u8
    {
        COLOR,  // base colour, emissive: sRGB-encoded, four channels
        DATA,  // linear four-channel data: metallic-roughness, occlusion packed with others, anything unknown
        NORMAL,  // tangent-space normal: red and green are x and y, the shader rebuilds z (Pbr.hlsl reads .xy)
        SINGLE_CHANNEL,  // one channel in red (an occlusion map that no other slot shares)
    };

    enum class CompressionQuality : u8
    {
        FAST,
        BALANCED,
        HIGH,
    };

    // Which compressed formats the device samples. Filled from the device probe (QueryTextureCodecSupport in Device.h).
    // BC5 and BC4 are separate flags because a backend may offer them without BC7.
    struct TextureCodecSupport
    {
        bool m_Bc7 = false;
        bool m_Bc5 = false;
        bool m_Bc4 = false;
        bool m_Astc4x4 = false;
    };

    struct TextureFormatChoice
    {
        TextureCodec m_Codec = TextureCodec::RGBA8;
        bool m_IsSrgb = false;  // the GPU format is the sRGB variant (hardware converts when sampling)
    };

    constexpr u32 BLOCK_DIMENSION = 4;  // every codec here is 4 x 4 texels per block

    // Bytes of one block (BC4: 8, BC5, BC7, ASTC: 16); RGBA8 reports one texel (4 bytes) since it has no blocks.
    u32 CodecBlockBytes(TextureCodec codec);
    // Bytes of one tightly packed mip level of width x height texels.
    u64 LevelByteSize(TextureCodec codec, u32 width, u32 height);
    // Number of mip levels of a full chain down to 1 x 1.
    u32 FullMipCount(u32 width, u32 height);
    // Block codecs need whole blocks: width and height are multiples of 4 (and at least 4). Others use RGBA8.
    bool CanBlockCompress(u32 width, u32 height);

    // THE choice: codec and sRGB flag for one image on one device. Order: BC where the device has it (desktop), else ASTC (mobile),
    // else RGBA8. sRGB applies to COLOR only. NORMAL -> BC5 or ASTC; SINGLE_CHANNEL -> BC4 or ASTC; the rest -> BC7 or ASTC.
    TextureFormatChoice ChooseTextureFormat(
        const TextureCodecSupport& support,
        TextureRole role,
        bool isSrgb,
        u32 width,
        u32 height
    );

    // The role of every image of a model, from how its materials use it: normal-only -> NORMAL, occlusion-only -> SINGLE_CHANNEL,
    // any other image -> COLOR when the importer marked it sRGB (ModelImage::m_IsSrgb, e.g. base colour, also when shared), else DATA.
    // An image that two different kinds of slot share is therefore never NORMAL or SINGLE_CHANNEL.
    std::vector<TextureRole> ClassifyModelImages(const ModelAsset& model);

    // One mip level of RGBA8 pixels.
    struct MipImage
    {
        u32 m_Width = 0;
        u32 m_Height = 0;
        std::vector<u8> m_Rgba;
    };

    // Full chain, level 0 first (a copy of the input). sRGB images are averaged in linear light; normals are renormalised;
    // alpha is averaged as is.
    std::vector<MipImage> BuildMipChain(const u8* rgba, u32 width, u32 height, TextureRole role, bool isSrgb);

    struct CompressedLevel
    {
        u32 m_Width = 0;
        u32 m_Height = 0;
        u64 m_Offset = 0;  // into CompressedTexture::m_Data
        u64 m_Size = 0;
    };

    // All mip levels of one texture in one buffer, ready to upload level by level.
    struct CompressedTexture
    {
        TextureFormatChoice m_Format;
        TextureRole m_Role = TextureRole::COLOR;
        u32 m_Width = 0;
        u32 m_Height = 0;
        std::vector<CompressedLevel> m_Levels;
        std::vector<u8> m_Data;
    };

    struct CompressOptions
    {
        CompressionQuality m_Quality = CompressionQuality::BALANCED;
        // Runs the blocks of every level in parallel (chunks of BLOCK_ROWS_PER_JOB rows); nullptr = on the calling thread.
        jobs::JobSystem* m_Jobs = nullptr;
    };

    constexpr u32 BLOCK_ROWS_PER_JOB = 32;  // block rows per job: 128 texel rows of one level

    // Mip chain + compression of every level. `rgba` is width x height x 4 bytes. false = unsupported size or an encoder error.
    bool CompressTexture(
        const u8* rgba,
        u32 width,
        u32 height,
        TextureRole role,
        TextureFormatChoice format,
        const CompressOptions& options,
        CompressedTexture& result
    );

    // Decodes one level back to RGBA8 (tests, CPU fallback). BC5 gives (x, y, 0, 255), BC4 (r, 0, 0, 255), ASTC with a
    // NORMAL role (x, y, 0, 255) and with SINGLE_CHANNEL (r, r, r, 255) because that is how the encoder swizzles.
    bool DecompressLevel(const CompressedTexture& texture, u32 level, std::vector<u8>& rgba);

    // Peak signal to noise ratio in dB over the channels in `channelMask` (bit 0 = red ... bit 3 = alpha); 99 for identical data.
    f64 PeakSignalToNoise(const u8* expected, const u8* actual, u64 pixelCount, u32 channelMask);
}  // namespace render
