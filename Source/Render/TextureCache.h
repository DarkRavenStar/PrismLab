// Source/Render/TextureCache.h
// The cache file for one compressed texture (all mip levels), so a model is compressed once and then loaded.
//
// The file is a KTX2 container without supercompression.
//
// Reading and writing:
//   - It is read by libktx (ThirdParty/libktx, Khronos, Apache-2.0) and written by TextureKTX2Writer.cpp.
//   - We write with our own code, because the vendored part of libktx is the reader only.
//     It still makes the format descriptor and the key/value block.
//
// Contents:
//   - The VkFormat is the GPU format: BC7 / BC5 / BC4 / ASTC 4x4 unorm or sRGB blocks, or R8G8B8A8 for the fallback.
//   - The levels are the mip chain: smallest first in the file, level 0 first from ParseCompressedTexture.
//
// Three key/value entries carry what KTX2 has no field for:
//   "PrismLabRole"  1 byte, a TextureRole (0 COLOR, 1 DATA, 2 NORMAL, 3 SINGLE_CHANNEL, 4 OPAQUE_COLOR)
//   "PrismLabKey"   8 bytes little endian, MakeTextureCacheKey of the source pixels and settings (a stale file has another key)
//   "PrismLabCheck" 8 bytes little endian, a hash of the blocks, size, format and role (a damaged file does not match it)
//
// Any KTX2 viewer opens these files. BC7/BC5/BC4/ASTC data is the plain block data of the format.

#pragma once

#include <string>
#include <vector>

#include "TextureCompression.h"

#include "Core/BasicTypes.h"

namespace render
{
	// Part of the key: bump it when files are written differently or the key changes (the file layout, the key, the
	// encoder revision or the mip filter changed).
	inline constexpr u32 TEXTURE_CACHE_VERSION = 8;
	// A larger cache file is a miss, found before it is read into memory: the largest texture takes less.
	inline constexpr u64 MAX_TEXTURE_CACHE_FILE_BYTES = u64{ 1 } << 30;

	// The revision of the compressed output of the vendored encoders (ThirdParty/astcenc, ThirdParty/bc7enc_rdo).
	// It also covers the settings TextureEncoders.cpp gives them.
	//
	// Part of the key, so a cache written by the older encoder is made again and not reused. Bump it when:
	//   - Either library is updated or a setting changes.
	//   - The SIMD or optimization settings of the encoder build change: they may change the encoded blocks.
	//
	// Neither library exposes a version number we could hash instead.
	// The versions in use are listed in Docs/THIRD_PARTY_NOTICES.md.
	inline constexpr u32 TEXTURE_ENCODER_REVISION = 2;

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
		// built only when m_Compressed has no levels: no block format, or it failed. Level 0 of PrepareGraphImage has no
		// bytes: the uploader reads them from the image.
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

	// How a texture slot of the graph reads the image: any slot may read any channel. An ImageTexture node gives the colour
	// without its alpha, so alpha does not weight the colour of the mip levels.
	TextureRole GraphImageRole(const ModelImage& image);

	// The RGBA8 mip chain of an image for a texture slot of the graph (ViewerSetGraphTexture uploads it), with level 0 left
	// in the image. Needs no device, so a job may make it. A cancelled one has no levels.
	PreparedModelImage PrepareGraphImage(const ModelImage& image, const CompressOptions& options);
} // namespace render
