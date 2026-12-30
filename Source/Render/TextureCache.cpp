// Source/Render/TextureCache.cpp
// Reading (libktx) and writing (TextureKTX2Writer.cpp) the KTX2 cache file; see TextureCache.h for the layout.

#include "TextureCache.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <span>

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
	constexpr u32 U32_BYTES = 4;
	constexpr char ROLE_ENTRY[] = "PrismLabRole";
	constexpr char KEY_ENTRY[] = "PrismLabKey";
	constexpr char CHECK_ENTRY[] = "PrismLabCheck";
	constexpr u8 ROLE_LAST = static_cast<u8>(render::TextureRole::OPAQUE_COLOR);

	// Places in the KTX 2.0 header, in bytes from the start of the file. Every number of the header is little endian.
	constexpr u32 VK_FORMAT_AT = 12;
	constexpr u32 LEVEL_COUNT_AT = 40;
	constexpr u32 SUPERCOMPRESSION_AT = 44;
	constexpr u32 FORMAT_DESCRIPTOR_AT = 48; // offset and size, u32 each
	constexpr u32 KEY_VALUES_AT = 56; // offset and size, u32 each
	constexpr u32 LEVEL_INDEX_AT = 80;
	constexpr u32 LEVEL_ENTRY_BYTES = 24; // offset, size and uncompressed size, u64 each
	constexpr u32 MAX_LEVEL_COUNT = 32; // of a texture whose sides are u32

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

	// The little endian number in the `byteCount` (at most 8) bytes at `bytes`.
	u64 LoadNumber(const u8* bytes, u32 byteCount)
	{
		u64 value = 0;

		for (u32 i = 0; i < byteCount; ++i)
		{
			value |= static_cast<u64>(bytes[i]) << (8 * i);
		}

		return value;
	}

	bool IsRangeInside(u64 offset, u64 rangeSize, u64 size)
	{
		return offset <= size && rangeSize <= size - offset;
	}

	// True when the format descriptor is byte for byte the one the cache writes for the file's format. libktx trusts its
	// contents: it goes from block to block by the size in each, for ever at a size of zero, and shifts by its bit counts.
	// It reads the descriptor right behind the level index, whatever offset the header names, so the offset has to name
	// that place.
	bool IsFormatDescriptorWhole(const u8* bytes, u64 size, u64 levelCount)
	{
		const u32 vkFormat = static_cast<u32>(LoadNumber(bytes + VK_FORMAT_AT, U32_BYTES));
		render::TextureFormat format = {};
		const u64 offset = LoadNumber(bytes + FORMAT_DESCRIPTOR_AT, U32_BYTES);
		const u64 descriptorSize = LoadNumber(bytes + FORMAT_DESCRIPTOR_AT + U32_BYTES, U32_BYTES);
		const bool isInside = IsRangeInside(offset, descriptorSize, size);
		const bool isBehindLevelIndex = offset == LEVEL_INDEX_AT + levelCount * LEVEL_ENTRY_BYTES;

		if (!isInside || !isBehindLevelIndex)
		{
			return false;
		}

		if (!FromVKFormat(vkFormat, format))
		{
			return false;
		}

		const std::span<const u8> descriptor(bytes + offset, static_cast<std::size_t>(descriptorSize));

		return render::IsKTX2FormatDescriptor(vkFormat, descriptor);
	}

	// True when the level index and every level lie inside the file, the last level (the smallest) first. libktx measures
	// the levels from the last one: a level before it makes the size it allocates wrap around.
	bool AreLevelsInside(const u8* bytes, u64 size, u64 levelCount)
	{
		if (LEVEL_INDEX_AT + levelCount * LEVEL_ENTRY_BYTES > size)
		{
			return false;
		}

		const u8* const entries = bytes + LEVEL_INDEX_AT;
		const u64 firstOffset = LoadNumber(entries + (levelCount - 1) * LEVEL_ENTRY_BYTES, U64_BYTES);

		for (u64 level = 0; level < levelCount; ++level)
		{
			const u8* const entry = entries + level * LEVEL_ENTRY_BYTES;
			const u64 offset = LoadNumber(entry, U64_BYTES);
			const u64 levelSize = LoadNumber(entry + U64_BYTES, U64_BYTES);
			const bool isInside = IsRangeInside(offset, levelSize, size);

			if (!isInside || offset < firstOffset)
			{
				return false;
			}
		}

		return true;
	}

	// True when every size the header names lies inside the file. libktx allocates what a damaged header asks for and
	// shifts by its level count, both before it compares them with the file.
	bool DoesHeaderFitFile(const u8* bytes, u64 size)
	{
		if (size < LEVEL_INDEX_AT)
		{
			return false;
		}

		const u64 levelCount = LoadNumber(bytes + LEVEL_COUNT_AT, U32_BYTES);
		const u64 supercompression = LoadNumber(bytes + SUPERCOMPRESSION_AT, U32_BYTES);
		const bool isLevelCountValid = levelCount > 0 && levelCount <= MAX_LEVEL_COUNT;

		if (!isLevelCountValid || supercompression != KTX_SS_NONE)
		{
			return false;
		}

		const u64 keyValuesOffset = LoadNumber(bytes + KEY_VALUES_AT, U32_BYTES);
		const u64 keyValuesSize = LoadNumber(bytes + KEY_VALUES_AT + U32_BYTES, U32_BYTES);

		if (!IsRangeInside(keyValuesOffset, keyValuesSize, size))
		{
			return false;
		}

		if (!IsFormatDescriptorWhole(bytes, size, levelCount))
		{
			return false;
		}

		return AreLevelsInside(bytes, size, levelCount);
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

		value = LoadNumber(static_cast<const u8*>(bytes), U64_BYTES);

		return true;
	}

	// Appends mip `level` of `ktx` to `texture`.
	// False when the level does not have exactly the size this codec needs, or does not lie inside the data libktx loaded.
	bool AppendLevel(ktxTexture2& ktx, u32 level, render::CompressedTexture& texture)
	{
		render::CompressedLevel info;
		info.m_Width = std::max(1u, ktx.baseWidth >> level);
		info.m_Height = std::max(1u, ktx.baseHeight >> level);
		info.m_Size = render::TextureLevelBytes(texture.m_Format, info.m_Width, info.m_Height);
		ktx_size_t offset = 0;
		const ktx_error_code_e offsetFound = ktxTexture2_GetImageOffset(&ktx, level, 0, 0, &offset);

		if (offsetFound != KTX_SUCCESS)
		{
			return false;
		}

		const ktx_size_t imageSize = ktxTexture2_GetImageSize(&ktx, level);
		const bool isInside = offset <= ktx.dataSize && info.m_Size <= ktx.dataSize - offset;

		if (imageSize != info.m_Size || !isInside)
		{
			return false;
		}

		info.m_Offset = texture.m_Data.size();
		texture.m_Data.insert(texture.m_Data.end(), ktx.pData + offset, ktx.pData + offset + info.m_Size);
		texture.m_Levels.push_back(info);

		return true;
	}
} // namespace

namespace render
{
	u64 MakeTextureCacheKey
	(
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

	u64 MakeTextureCacheKey
	(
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
			levels.push_back
			(
				{
					.m_Data = texture.m_Data.data() + source.m_Offset,
					.m_Size = source.m_Size,
				}
			);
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

		if (bytes == nullptr)
		{
			return false;
		}

		if (!DoesHeaderFitFile(bytes, size))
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

		bool ok = ktx->supercompressionScheme == KTX_SS_NONE &&
			!ktx->isArray &&
			!ktx->isCubemap &&
			ktx->numDimensions == 2 &&
			ktx->numLayers == 1 &&
			ktx->numFaces == 1 &&
			ktx->baseWidth > 0 &&
			ktx->baseHeight > 0;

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

		for (u32 level = 0; ok && level < ktx->numLevels; ++level)
		{
			ok = AppendLevel(*ktx, level, texture);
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

		if (platform::ReadWholeFile(path.c_str(), bytes, MAX_TEXTURE_CACHE_FILE_BYTES) != platform::PlatformStatus::OK)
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

	bool LoadOrCompressTexture
	(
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

		const bool isCancelled = render::IsCancelRequested(options);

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

	PreparedModelImage PrepareModelImage
	(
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

		const bool isCancelled = render::IsCancelRequested(options);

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
		const bool isCancelled = render::IsCancelRequested(options);

		if (!isCancelled)
		{
			const TextureRole role = GraphImageRole(image);
			prepared.m_MipChain = BuildImageMipChain(image, role, options.m_Jobs, MipChainBase::LEFT_IN_IMAGE);
		}

		return prepared;
	}
} // namespace render
