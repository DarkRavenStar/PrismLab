// Source/Render/TextureCache.cpp
// Reading (libktx) and writing (TextureKTX2Writer.cpp) the KTX2 cache file; see TextureCache.h for the layout.

#include "TextureCache.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "ktx.h"

#include "TextureKTX2Writer.h"

#include "Core/Hash.h"
#include "Platform/FileRead.h"
#include "Platform/FileWrite.h"

// libktx defines this function (texture2.c) but ktx.h declares only the vtable macro ktxTexture_GetImageSize, which calls it
// through a function pointer of another type (the clang function sanitizer reports that). It is declared and called directly.
extern "C" ktx_size_t ktxTexture2_GetImageSize(ktxTexture2* This, ktx_uint32_t level);

namespace
{
	constexpr u32 HEX_DIGITS = 16;
	constexpr u32 U64_BYTES = 8;
	constexpr char ROLE_ENTRY[] = "PrismLabRole";
	constexpr char KEY_ENTRY[] = "PrismLabKey";
	constexpr char CHECK_ENTRY[] = "PrismLabCheck";
	constexpr u8 ROLE_LAST = static_cast<u8>(render::TextureRole::OPAQUE_COLOR);

	// The Vulkan VkFormat numbers that KTX2 stores (libktx's vkformat_enum.h has the same values).
	constexpr u32 VK_FORMAT_RGBA8_UNORM = 37;
	constexpr u32 VK_FORMAT_RGBA8_SRGB = 43;
	constexpr u32 VK_FORMAT_BC4_UNORM = 139;
	constexpr u32 VK_FORMAT_BC5_UNORM = 141;
	constexpr u32 VK_FORMAT_BC7_UNORM = 145;
	constexpr u32 VK_FORMAT_BC7_SRGB = 146;
	constexpr u32 VK_FORMAT_ASTC_4X4_UNORM = 157;
	constexpr u32 VK_FORMAT_ASTC_4X4_SRGB = 158;

	u32 ToVKFormat(render::TextureFormat format)
	{
		switch (format)
		{
			case render::TextureFormat::RGBA8: return VK_FORMAT_RGBA8_UNORM;
			case render::TextureFormat::RGBA8_SRGB: return VK_FORMAT_RGBA8_SRGB;
			case render::TextureFormat::BC7: return VK_FORMAT_BC7_UNORM;
			case render::TextureFormat::BC7_SRGB: return VK_FORMAT_BC7_SRGB;
			case render::TextureFormat::BC5: return VK_FORMAT_BC5_UNORM;
			case render::TextureFormat::BC4: return VK_FORMAT_BC4_UNORM;
			case render::TextureFormat::ASTC_4X4: return VK_FORMAT_ASTC_4X4_UNORM;
			case render::TextureFormat::ASTC_4X4_SRGB: return VK_FORMAT_ASTC_4X4_SRGB;
			default: // formats the cache never holds (HDR targets, depth)
				return 0;
		}
	}

	// false for a VkFormat PrismLab never writes.
	bool FromVKFormat(u32 vkFormat, render::TextureFormat& format)
	{
		switch (vkFormat)
		{
			case VK_FORMAT_RGBA8_UNORM: format = render::TextureFormat::RGBA8; return true;
			case VK_FORMAT_RGBA8_SRGB: format = render::TextureFormat::RGBA8_SRGB; return true;
			case VK_FORMAT_BC7_UNORM: format = render::TextureFormat::BC7; return true;
			case VK_FORMAT_BC7_SRGB: format = render::TextureFormat::BC7_SRGB; return true;
			case VK_FORMAT_BC5_UNORM: format = render::TextureFormat::BC5; return true;
			case VK_FORMAT_BC4_UNORM: format = render::TextureFormat::BC4; return true;
			case VK_FORMAT_ASTC_4X4_UNORM: format = render::TextureFormat::ASTC_4X4; return true;
			case VK_FORMAT_ASTC_4X4_SRGB: format = render::TextureFormat::ASTC_4X4_SRGB; return true;
			default: return false;
		}
	}

	// FNV-1a 64 over the native bytes of `value`, continuing from `hash` (8 bytes: the serial multiply chain is short).
	u64 HashValue(u64 hash, u64 value)
	{
		return core::Fnv1a64Bytes(&value, sizeof value, hash);
	}

	// XXH3 of every level's blocks, seeded with what the file says about them. KTX2 has no checksum and the key hashes the
	// source pixels, so the file carries this: a damaged file does not match it.
	u64 HashContent(const render::CompressedTexture& texture)
	{
		u64 hash = core::FNV1A_64_OFFSET_BASIS;
		hash = HashValue(hash, texture.m_Width);
		hash = HashValue(hash, texture.m_Height);
		hash = HashValue(hash, static_cast<u64>(texture.m_Format));
		hash = HashValue(hash, static_cast<u64>(texture.m_Role));

		for (const render::CompressedLevel& level : texture.m_Levels)
		{
			hash = core::HashBytes64(texture.m_Data.data() + level.m_Offset, level.m_Size, hash);
		}

		return hash;
	}

	// The 8 bytes of `value`, little endian: how the key/value entries of the file store a u64.
	void StoreU64(u64 value, u8 (&bytes)[U64_BYTES])
	{
		for (u32 i = 0; i < U64_BYTES; ++i)
		{
			bytes[i] = static_cast<u8>(value >> (8 * i));
		}
	}

	// false when the file has no 8-byte entry `name`.
	bool FindU64Entry(ktxTexture2& ktx, const char* name, u64& value)
	{
		void* bytes = nullptr;
		u32 byteCount = 0;
		const ktx_error_code_e found = ktxHashList_FindValue(&ktx.kvDataHead, name, &byteCount, &bytes);

		if (found != KTX_SUCCESS || byteCount != U64_BYTES)
		{
			return false;
		}

		value = 0;

		for (u32 i = 0; i < U64_BYTES; ++i)
		{
			value |= static_cast<u64>(static_cast<const u8*>(bytes)[i]) << (8 * i);
		}

		return true;
	}

	// True once the caller asked for the compression to stop.
	bool IsCancelRequested(const render::CompressOptions& options)
	{
		if (options.m_Cancel == nullptr)
		{
			return false;
		}

		return options.m_Cancel->load(std::memory_order_relaxed);
	}
} // namespace

namespace render
{
	u64 MakeTextureCacheKey(
		const u8* rgba,
		u32 width,
		u32 height,
		TextureRole role,
		TextureFormat format,
		CompressionQuality quality
	)
	{
		return MakeTextureCacheKey(rgba, width, height, role, format, quality, TEXTURE_ENCODER_REVISION);
	}

	u64 MakeTextureCacheKey(
		const u8* rgba,
		u32 width,
		u32 height,
		TextureRole role,
		TextureFormat format,
		CompressionQuality quality,
		u32 encoderRevision
	)
	{
		u64 hash = core::FNV1A_64_OFFSET_BASIS;
		hash = HashValue(hash, TEXTURE_CACHE_VERSION);
		hash = HashValue(hash, encoderRevision);
		hash = HashValue(hash, width);
		hash = HashValue(hash, height);
		hash = HashValue(hash, static_cast<u64>(role));
		hash = HashValue(hash, static_cast<u64>(format));
		hash = HashValue(hash, static_cast<u64>(quality));
		// the whole image: XXH3, not byte-serial FNV
		hash = core::HashBytes64(rgba, static_cast<u64>(width) * height * 4, hash);

		return hash;
	}

	std::vector<u8> SerializeCompressedTexture(const CompressedTexture& texture, u64 key)
	{
		std::vector<KTX2Level> levels;

		for (const CompressedLevel& source : texture.m_Levels)
		{
			levels.push_back({ .m_Data = texture.m_Data.data() + source.m_Offset,
				.m_Size = source.m_Size });
		}

		const u8 role = static_cast<u8>(texture.m_Role);
		u8 keyBytes[U64_BYTES];
		StoreU64(key, keyBytes);
		u8 checkBytes[U64_BYTES];
		StoreU64(HashContent(texture), checkBytes);

		const std::vector<KTX2KeyValue> keyValues =
		{
			{
				.m_Key = ROLE_ENTRY,
				.m_Value = &role,
				.m_ValueSize = sizeof role,
			},
			{
				.m_Key = KEY_ENTRY,
				.m_Value = keyBytes,
				.m_ValueSize = U64_BYTES,
			},
			{
				.m_Key = CHECK_ENTRY,
				.m_Value = checkBytes,
				.m_ValueSize = U64_BYTES,
			},
		};

		std::vector<u8> bytes;

		if (!WriteKTX2
			(
				ToVKFormat(texture.m_Format),
				texture.m_Width,
				texture.m_Height,
				levels,
				GetTextureFormatInfo(texture.m_Format).m_BytesPerBlock,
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
		const ktx_error_code_e created =
			ktxTexture2_CreateFromMemory(bytes, static_cast<ktx_size_t>(size), KTX_TEXTURE_CREATE_LOAD_IMAGE_DATA_BIT, &ktx);

		if (created != KTX_SUCCESS)
		{
			return false;
		}

		bool ok = ktx->supercompressionScheme == KTX_SS_NONE && !ktx->isArray && !ktx->isCubemap && ktx->numDimensions == 2 &&
			ktx->numLayers == 1 && ktx->numFaces == 1 && ktx->baseWidth > 0 && ktx->baseHeight > 0;

		if (ok)
		{
			const bool isMipCountFull = ktx->numLevels == FullMipCount(ktx->baseWidth, ktx->baseHeight);
			ok = isMipCountFull && FromVKFormat(ktx->vkFormat, texture.m_Format);
		}

		void* value = nullptr;
		u32 valueSize = 0;

		if (ok)
		{
			const ktx_error_code_e roleFound = ktxHashList_FindValue(&ktx->kvDataHead, ROLE_ENTRY, &valueSize, &value);
			ok = roleFound == KTX_SUCCESS && valueSize == 1 && static_cast<const u8*>(value)[0] <= ROLE_LAST;
		}

		if (ok)
		{
			texture.m_Role = static_cast<TextureRole>(static_cast<const u8*>(value)[0]);
		}

		u64 storedCheck = 0;

		if (ok)
		{
			ok = FindU64Entry(*ktx, KEY_ENTRY, key) && FindU64Entry(*ktx, CHECK_ENTRY, storedCheck);
		}

		if (ok)
		{
			texture.m_Width = ktx->baseWidth;
			texture.m_Height = ktx->baseHeight;
		}

		// Every level must have exactly the size this codec needs and lie inside the data libktx loaded.
		for (u32 level = 0; ok && level < ktx->numLevels; ++level)
		{
			CompressedLevel info;
			info.m_Width = std::max(1u, ktx->baseWidth >> level);
			info.m_Height = std::max(1u, ktx->baseHeight >> level);
			info.m_Size = TextureLevelBytes(texture.m_Format, info.m_Width, info.m_Height);
			ktx_size_t offset = 0;
			const ktx_error_code_e offsetFound = ktxTexture2_GetImageOffset(ktx, level, 0, 0, &offset);
			ok = offsetFound == KTX_SUCCESS;

			if (ok)
			{
				const ktx_size_t imageSize = ktxTexture2_GetImageSize(ktx, level);
				ok = imageSize == info.m_Size && offset <= ktx->dataSize && info.m_Size <= ktx->dataSize - offset;
			}

			if (ok)
			{
				info.m_Offset = texture.m_Data.size();
				texture.m_Data.insert(texture.m_Data.end(), ktx->pData + offset, ktx->pData + offset + info.m_Size);

				texture.m_Levels.push_back(info);
			}
		}

		ktxTexture2_Destroy(ktx);

		if (ok)
		{
			ok = HashContent(texture) == storedCheck;
		}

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

		// Atomic: a crash while saving never leaves a half-written entry that the cache would then trust.
		return platform::WriteFileAtomically(path.c_str(), bytes, platform::FailedReplaceOp::REMOVE_TEMPORARY) ==
			platform::PlatformStatus::OK;
	}

	bool ReadTextureCacheFile(const std::string& path, u64 expectedKey, CompressedTexture& texture)
	{
		std::vector<u8> bytes;

		if (platform::ReadWholeFile(path.c_str(), bytes) != platform::PlatformStatus::OK)
		{
			texture = {};

			return false;
		}

		u64 storedKey = 0;

		const bool isParsed = ParseCompressedTexture(bytes.data(), bytes.size(), texture, storedKey);

		if (!isParsed || storedKey != expectedKey)
		{
			texture = {};

			return false;
		}

		return true;
	}

	bool LoadOrCompressTexture(
		const std::string& cacheDirectory,
		std::span<const u8> rgba,
		u32 width,
		u32 height,
		TextureRole role,
		TextureFormat format,
		const CompressOptions& options,
		CompressedTexture& texture,
		bool* wasCached
	)
	{
		// Written even when the caller does not ask for it, so no branch is needed where it is set.
		bool isCachedIgnored = false;
		bool* const isCachedOut = wasCached != nullptr ? wasCached : &isCachedIgnored;
		*isCachedOut = false;

		// The key hashes width x height x 4 bytes of the pixels: refuse a short buffer or an absurd size before it is read.
		const bool isImageSizeValid = IsRGBAInputValid(width, height, rgba.size());

		if (!isImageSizeValid)
		{
			texture = {};

			return false;
		}

		// RGBA8 is the uncompressed fallback: reading it back from disk would be no faster than rebuilding it.
		const bool hasCacheDirectory = !cacheDirectory.empty();
		const bool isBlockFormat = IsBlockCompressed(format);
		const bool usesCache = hasCacheDirectory && isBlockFormat;
		u64 key = 0;
		std::string path;

		if (usesCache)
		{
			key = MakeTextureCacheKey(rgba.data(), width, height, role, format, options.m_Quality);
			path = TextureCacheFilePath(cacheDirectory, key);

			const bool isCacheHit = ReadTextureCacheFile(path, key, texture);

			if (isCacheHit)
			{
				*isCachedOut = true;

				return true;
			}
		}

		if (!CompressTexture(rgba, width, height, role, format, options, texture))
		{
			return false;
		}

		const bool isCancelled = IsCancelRequested(options);

		if (isCancelled)
		{
			texture = {};

			return false;
		}

		if (usesCache)
		{
			// a failed write only costs the next start another compression
			WriteTextureCacheFile(path, texture, key);
		}

		return true;
	}

	PreparedModelImage PrepareModelImage(
		const std::string& cacheDirectory,
		const ModelImage& image,
		TextureRole role,
		const TextureCodecSupport& support,
		const CompressOptions& options
	)
	{
		PreparedModelImage prepared;

		if (image.m_Rgba.empty())
		{
			return prepared;
		}

		const TextureFormat format = ChooseTextureFormat(support, role, image.m_IsSrgb, image.m_Width, image.m_Height);

		const bool isCompressedFormat = IsBlockCompressed(format);

		if (isCompressedFormat)
		{
			const bool isCompressedReady = LoadOrCompressTexture
			(
				cacheDirectory,
				image.m_Rgba,
				image.m_Width,
				image.m_Height,
				role,
				format,
				options,
				prepared.m_Compressed,
				nullptr
			);

			if (isCompressedReady)
			{
				return prepared;
			}
		}

		const bool isCancelled = IsCancelRequested(options);

		if (isCancelled)
		{
			return prepared;
		}

		prepared.m_Compressed = {};
		prepared.m_MipChain = BuildImageMipChain(image, role, options.m_Jobs);

		return prepared;
	}

	TextureRole GraphImageRole(const ModelImage& image)
	{
		return image.m_IsSrgb ? TextureRole::OPAQUE_COLOR : TextureRole::DATA;
	}

	PreparedModelImage PrepareGraphImage(const ModelImage& image, const CompressOptions& options)
	{
		PreparedModelImage prepared;
		const bool isCancelled = IsCancelRequested(options);

		if (!isCancelled)
		{
			const TextureRole role = GraphImageRole(image);
			prepared.m_MipChain = BuildImageMipChain(image, role, options.m_Jobs, MipChainBase::LEFT_IN_IMAGE);
		}

		return prepared;
	}
} // namespace render
