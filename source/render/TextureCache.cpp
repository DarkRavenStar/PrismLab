// source/render/TextureCache.cpp
// Reading (libktx) and writing (TextureKtx2Writer.cpp) the KTX2 cache file; see TextureCache.h for the layout.
#include "TextureCache.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include <ktx.h>

#include "TextureKtx2Writer.h"

namespace
{
    constexpr u64 FNV_OFFSET = 14695981039346656037ull;
    constexpr u64 FNV_PRIME = 1099511628211ull;
    constexpr u32 HEX_DIGITS = 16;
    constexpr u32 KEY_BYTES = 8;
    constexpr char ROLE_ENTRY[] = "PrismLabRole";
    constexpr char KEY_ENTRY[] = "PrismLabKey";
    constexpr u8 ROLE_LAST = static_cast<u8>(render::TextureRole::SINGLE_CHANNEL);

    // The Vulkan VkFormat numbers that KTX2 stores (libktx's vkformat_enum.h has the same values).
    constexpr u32 VK_FORMAT_RGBA8_UNORM = 37;
    constexpr u32 VK_FORMAT_RGBA8_SRGB = 43;
    constexpr u32 VK_FORMAT_BC4_UNORM = 139;
    constexpr u32 VK_FORMAT_BC5_UNORM = 141;
    constexpr u32 VK_FORMAT_BC7_UNORM = 145;
    constexpr u32 VK_FORMAT_BC7_SRGB = 146;
    constexpr u32 VK_FORMAT_ASTC_4X4_UNORM = 157;
    constexpr u32 VK_FORMAT_ASTC_4X4_SRGB = 158;

    u32 ToVkFormat(render::TextureFormatChoice format)
    {
        switch (format.m_Codec)
        {
            case render::TextureCodec::RGBA8:
                return format.m_IsSrgb ? VK_FORMAT_RGBA8_SRGB : VK_FORMAT_RGBA8_UNORM;
            case render::TextureCodec::BC7:
                return format.m_IsSrgb ? VK_FORMAT_BC7_SRGB : VK_FORMAT_BC7_UNORM;
            case render::TextureCodec::BC5:
                return VK_FORMAT_BC5_UNORM;
            case render::TextureCodec::BC4:
                return VK_FORMAT_BC4_UNORM;
            case render::TextureCodec::ASTC_4X4:
                return format.m_IsSrgb ? VK_FORMAT_ASTC_4X4_SRGB : VK_FORMAT_ASTC_4X4_UNORM;
        }
        return 0;
    }

    // false for a VkFormat PrismLab never writes.
    bool FromVkFormat(u32 vkFormat, render::TextureFormatChoice& format)
    {
        switch (vkFormat)
        {
            case VK_FORMAT_RGBA8_UNORM:
                format = { .m_Codec = render::TextureCodec::RGBA8, .m_IsSrgb = false };
                return true;
            case VK_FORMAT_RGBA8_SRGB:
                format = { .m_Codec = render::TextureCodec::RGBA8, .m_IsSrgb = true };
                return true;
            case VK_FORMAT_BC7_UNORM:
                format = { .m_Codec = render::TextureCodec::BC7, .m_IsSrgb = false };
                return true;
            case VK_FORMAT_BC7_SRGB:
                format = { .m_Codec = render::TextureCodec::BC7, .m_IsSrgb = true };
                return true;
            case VK_FORMAT_BC5_UNORM:
                format = { .m_Codec = render::TextureCodec::BC5, .m_IsSrgb = false };
                return true;
            case VK_FORMAT_BC4_UNORM:
                format = { .m_Codec = render::TextureCodec::BC4, .m_IsSrgb = false };
                return true;
            case VK_FORMAT_ASTC_4X4_UNORM:
                format = { .m_Codec = render::TextureCodec::ASTC_4X4, .m_IsSrgb = false };
                return true;
            case VK_FORMAT_ASTC_4X4_SRGB:
                format = { .m_Codec = render::TextureCodec::ASTC_4X4, .m_IsSrgb = true };
                return true;
            default:
                return false;
        }
    }

    void HashBytes(u64& hash, const void* data, size_t size)
    {
        const u8* bytes = static_cast<const u8*>(data);
        for (size_t i = 0; i < size; ++i)
        {
            hash = (hash ^ bytes[i]) * FNV_PRIME;
        }
    }

    void HashValue(u64& hash, u64 value)
    {
        HashBytes(hash, &value, sizeof value);
    }
}  // namespace

namespace render
{
    u64 MakeTextureCacheKey(
        const u8* rgba,
        u32 width,
        u32 height,
        TextureRole role,
        TextureFormatChoice format,
        CompressionQuality quality
    )
    {
        u64 hash = FNV_OFFSET;
        HashValue(hash, TEXTURE_CACHE_VERSION);
        HashValue(hash, width);
        HashValue(hash, height);
        HashValue(hash, static_cast<u64>(role));
        HashValue(hash, static_cast<u64>(format.m_Codec));
        HashValue(hash, format.m_IsSrgb ? 1 : 0);
        HashValue(hash, static_cast<u64>(quality));
        HashBytes(hash, rgba, static_cast<size_t>(width) * height * 4);
        return hash;
    }

    std::vector<u8> SerializeCompressedTexture(const CompressedTexture& texture, u64 key)
    {
        std::vector<Ktx2Level> levels;
        for (const CompressedLevel& source : texture.m_Levels)
        {
            levels.push_back({ .m_Data = texture.m_Data.data() + source.m_Offset, .m_Size = source.m_Size });
        }
        const u8 role = static_cast<u8>(texture.m_Role);
        u8 keyBytes[KEY_BYTES];
        for (u32 i = 0; i < KEY_BYTES; ++i)
        {
            keyBytes[i] = static_cast<u8>(key >> (8 * i));
        }
        const std::vector<Ktx2KeyValue> keyValues = {
            { .m_Key = ROLE_ENTRY, .m_Value = &role, .m_ValueSize = sizeof role },
            { .m_Key = KEY_ENTRY, .m_Value = keyBytes, .m_ValueSize = KEY_BYTES },
        };
        std::vector<u8> bytes;
        if (!WriteKtx2(
                ToVkFormat(texture.m_Format),
                texture.m_Width,
                texture.m_Height,
                levels,
                CodecBlockBytes(texture.m_Format.m_Codec),
                keyValues,
                bytes
            ))
        {
            bytes.clear();
        }
        return bytes;
    }

    bool ParseCompressedTexture(const u8* bytes, u64 size, CompressedTexture& texture, u64& key)
    {
        texture = {};
        if (bytes == nullptr || size == 0)
        {
            return false;
        }
        ktxTexture2* ktx = nullptr;
        const ktx_error_code_e created = ktxTexture2_CreateFromMemory(
            bytes,
            static_cast<ktx_size_t>(size),
            KTX_TEXTURE_CREATE_LOAD_IMAGE_DATA_BIT,
            &ktx
        );
        if (created != KTX_SUCCESS)
        {
            return false;
        }
        bool ok = ktx->supercompressionScheme == KTX_SS_NONE && !ktx->isArray && !ktx->isCubemap
                  && ktx->numDimensions == 2 && ktx->numLayers == 1 && ktx->numFaces == 1 && ktx->baseWidth > 0
                  && ktx->baseHeight > 0 && ktx->numLevels == FullMipCount(ktx->baseWidth, ktx->baseHeight)
                  && FromVkFormat(ktx->vkFormat, texture.m_Format);
        void* value = nullptr;
        u32 valueSize = 0;
        ok = ok && ktxHashList_FindValue(&ktx->kvDataHead, ROLE_ENTRY, &valueSize, &value) == KTX_SUCCESS
             && valueSize == 1 && static_cast<const u8*>(value)[0] <= ROLE_LAST;
        if (ok)
        {
            texture.m_Role = static_cast<TextureRole>(static_cast<const u8*>(value)[0]);
        }
        ok = ok && ktxHashList_FindValue(&ktx->kvDataHead, KEY_ENTRY, &valueSize, &value) == KTX_SUCCESS
             && valueSize == KEY_BYTES;
        if (ok)
        {
            key = 0;
            for (u32 i = 0; i < KEY_BYTES; ++i)
            {
                key |= static_cast<u64>(static_cast<const u8*>(value)[i]) << (8 * i);
            }
            texture.m_Width = ktx->baseWidth;
            texture.m_Height = ktx->baseHeight;
        }
        // Every level must have exactly the size this codec needs and lie inside the data libktx loaded.
        for (u32 level = 0; ok && level < ktx->numLevels; ++level)
        {
            CompressedLevel info;
            info.m_Width = std::max(1u, ktx->baseWidth >> level);
            info.m_Height = std::max(1u, ktx->baseHeight >> level);
            info.m_Size = LevelByteSize(texture.m_Format.m_Codec, info.m_Width, info.m_Height);
            ktx_size_t offset = 0;
            ok = ktxTexture_GetImageOffset(ktxTexture(ktx), level, 0, 0, &offset) == KTX_SUCCESS
                 && ktxTexture_GetImageSize(ktxTexture(ktx), level) == info.m_Size
                 && offset + info.m_Size <= ktx->dataSize;
            if (ok)
            {
                info.m_Offset = texture.m_Data.size();
                texture.m_Data.insert(texture.m_Data.end(), ktx->pData + offset, ktx->pData + offset + info.m_Size);
                texture.m_Levels.push_back(info);
            }
        }
        ktxTexture_Destroy(ktxTexture(ktx));
        if (!ok)
        {
            texture = {};
        }
        return ok;
    }

    std::string TextureCacheFilePath(const std::string& directory, u64 key)
    {
        char name[HEX_DIGITS + 8];
        std::snprintf(name, sizeof name, "%016llx.ktx2", static_cast<unsigned long long>(key));
        if (directory.empty())
        {
            return name;
        }
        const char last = directory.back();
        return directory + ((last == '/' || last == '\\') ? "" : "/") + name;
    }

    bool WriteTextureCacheFile(const std::string& path, const CompressedTexture& texture, u64 key)
    {
        const std::vector<u8> bytes = SerializeCompressedTexture(texture, key);
        if (bytes.empty())
        {
            return false;
        }
        std::FILE* file = std::fopen(path.c_str(), "wb");
        if (file == nullptr)
        {
            return false;
        }
        const bool written = std::fwrite(bytes.data(), 1, bytes.size(), file) == bytes.size();
        const bool closed = std::fclose(file) == 0;
        return written && closed;
    }

    bool ReadTextureCacheFile(const std::string& path, u64 expectedKey, CompressedTexture& texture)
    {
        std::FILE* file = std::fopen(path.c_str(), "rb");
        if (file == nullptr)
        {
            return false;
        }
        std::vector<u8> bytes;
        u8 chunk[1 << 16];
        for (;;)
        {
            const size_t count = std::fread(chunk, 1, sizeof chunk, file);
            bytes.insert(bytes.end(), chunk, chunk + count);
            if (count < sizeof chunk)
            {
                break;
            }
        }
        std::fclose(file);
        u64 storedKey = 0;
        if (!ParseCompressedTexture(bytes.data(), bytes.size(), texture, storedKey) || storedKey != expectedKey)
        {
            texture = {};
            return false;
        }
        return true;
    }

    bool LoadOrCompressTexture(
        const std::string& cacheDirectory,
        const u8* rgba,
        u32 width,
        u32 height,
        TextureRole role,
        TextureFormatChoice format,
        const CompressOptions& options,
        CompressedTexture& texture,
        bool* wasCached
    )
    {
        if (wasCached != nullptr)
        {
            *wasCached = false;
        }
        // RGBA8 is the uncompressed fallback: reading it back from disk would be no faster than rebuilding it.
        const bool usesCache = !cacheDirectory.empty() && format.m_Codec != TextureCodec::RGBA8;
        u64 key = 0;
        std::string path;
        if (usesCache)
        {
            key = MakeTextureCacheKey(rgba, width, height, role, format, options.m_Quality);
            path = TextureCacheFilePath(cacheDirectory, key);
            if (ReadTextureCacheFile(path, key, texture))
            {
                if (wasCached != nullptr)
                {
                    *wasCached = true;
                }
                return true;
            }
        }
        if (!CompressTexture(rgba, width, height, role, format, options, texture))
        {
            return false;
        }
        if (usesCache)
        {
            WriteTextureCacheFile(path, texture, key);  // a failed write only costs the next start another compression
        }
        return true;
    }
}  // namespace render
