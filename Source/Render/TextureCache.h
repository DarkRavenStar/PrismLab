// Source/Render/TextureCache.h
// The cache file for one compressed texture (all mip levels), so a model is compressed once and then loaded.
//
// The file is a KTX2 container read by libktx (ThirdParty/libktx, Khronos, Apache-2.0) and written by TextureKTX2Writer.cpp
// (libktx has no writer in the vendored reader-only set; the descriptor and key/value block still come from libktx), no supercompression:
// the VkFormat is the GPU format (BC7 / BC5 / BC4 / ASTC 4x4 unorm or sRGB blocks, or R8G8B8A8 for the fallback), the levels are
// the mip chain. libktx stores them smallest first in the file; ParseCompressedTexture returns them level 0 first.
// Two key/value entries carry what KTX2 has no field for:
//   "PrismLabRole"  1 byte, a TextureRole (0 COLOR, 1 DATA, 2 NORMAL, 3 SINGLE_CHANNEL)
//   "PrismLabKey"   8 bytes little endian, MakeTextureCacheKey of the source pixels and settings (a stale file has another key)
// Any KTX2 viewer opens these files; BC7/BC5/BC4/ASTC data is the plain block data of the format.

#pragma once

#include <string>
#include <vector>

#include "TextureCompression.h"

#include "Core/BasicTypes.h"

namespace render
{
	// Part of the key: bump it when files are written differently or the key changes (1 was PLTX; 3: the key hashes one
	// TextureFormat instead of a codec and an sRGB flag; 4: mip levels of odd sizes are filtered over three texels;
	// 5: the pixels are hashed with XXH3 instead of FNV-1a; 6: the encoder revision is part of the key; 7: the mip filter
	// weights colour by alpha where alpha differs and renormalises normals, so the cached mip levels differ).
	inline constexpr u32 TEXTURE_CACHE_VERSION = 7;

	// The revision of the compressed output of the vendored encoders (ThirdParty/astcenc, ThirdParty/bc7enc_rdo) and of the
	// settings TextureEncoders.cpp gives them. Part of the key: bump it when either library is updated or a setting changes,
	// so a cache written by the older encoder is made again and not reused. Neither library exposes a version number we could
	// hash instead; the versions in use are listed in Docs/THIRD_PARTY_NOTICES.md.
	inline constexpr u32 TEXTURE_ENCODER_REVISION = 1;

	// A 64-bit hash (XXH3 of the pixels, FNV-1a of the numbers) of the source pixels, size, role, format, quality, the cache version and the encoder revision: the file name and the stale check.
	u64 MakeTextureCacheKey
	(
		const u8* rgba,
		u32 width,
		u32 height,
		TextureRole role,
		TextureFormat format,
		CompressionQuality quality
	);

	// The same key for an explicit encoder revision instead of TEXTURE_ENCODER_REVISION (the overload above passes the constant).
	u64 MakeTextureCacheKey
	(
		const u8* rgba,
		u32 width,
		u32 height,
		TextureRole role,
		TextureFormat format,
		CompressionQuality quality,
		u32 encoderRevision
	);

	// The KTX2 file bytes of `texture` carrying `key`; empty when libktx refuses the texture.
	std::vector<u8> SerializeCompressedTexture(const CompressedTexture& texture, u64 key);

	// Parses with libktx and validates; false for any damaged, truncated or unsupported file (supercompressed, array, cube,
	// 3D, or a format PrismLab does not use). `key` receives the stored key.
	bool ParseCompressedTexture(const u8* bytes, u64 size, CompressedTexture& texture, u64& key);

	// <directory>/<key as 16 hex digits>.ktx2
	std::string TextureCacheFilePath(const std::string& directory, u64 key);

	// Writes filesystem paths atomically (`content://` paths directly); false if serialization or writing fails.
	bool WriteTextureCacheFile(const std::string& path, const CompressedTexture& texture, u64 key);

	// false when the file is missing, damaged, or carries another key than `expectedKey`.
	bool ReadTextureCacheFile(const std::string& path, u64 expectedKey, CompressedTexture& texture);

	// The cache in one call: when `cacheDirectory` is not empty and holds a valid file for this image and settings it is
	// loaded, otherwise the image is compressed (options.m_Jobs runs the blocks in parallel) and the file is written.
	// `wasCached` (optional) reports which one happened. An empty directory disables the cache, and the RGBA8 fallback is never cached.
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
	);

	// The pixels of one model image, ready to upload: block compressed, or its RGBA8 mip chain.
	struct PreparedModelImage
	{
		CompressedTexture m_Compressed; // without levels: upload m_MipChain
		// built only when m_Compressed has no levels: no block format, or it failed
		ImageMipChain m_MipChain;
	};

	// What an uploader needs for one image on a device with `support`. Where ChooseTextureFormat names a block format, the
	// blocks come from the cache or the compressor (LoadOrCompressTexture). The RGBA8 chain (BuildImageMipChain) is built only
	// when there is no block format (compression off, no codec, not whole blocks) or compressing failed. Both run on
	// options.m_Jobs. An image without pixels gives neither.
	PreparedModelImage PrepareModelImage
	(
		const std::string& cacheDirectory,
		const ModelImage& image,
		TextureRole role,
		const TextureCodecSupport& support,
		const CompressOptions& options
	);
} // namespace render
