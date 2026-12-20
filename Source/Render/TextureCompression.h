// Source/Render/TextureCompression.h
// GPU texture compression for model images (host-free: no SDL, so it tests with every compiler).
//
//   BC7 (colour, data), BC5 (normal maps), BC4 (one channel) on desktop; ASTC 4x4 on Android and HarmonyOS; RGBA8 when the
//   device supports none of them or the image is not a whole number of 4 x 4 blocks.
//
//   const render::TextureCodecSupport support = render::QueryTextureCodecSupport(device.m_Capabilities);  // Device.h
//   const render::TextureFormat format = render::ChooseTextureFormat(support, render::TextureRole::NORMAL, false, w, h);
//   render::CompressedTexture texture;
//   render::CompressTexture(rgbaBytes, w, h, render::TextureRole::NORMAL, format, { .m_Jobs = &jobs }, texture);
//   // texture.m_Levels[i] is one mip level: texture.m_Data.data() + m_Offset, m_Size bytes, ready for UploadToTextureLevel.
//
// The choice is made in one function (ChooseTextureFormat); the native Vulkan backend only has to fill TextureCodecSupport.
// Mip chains are built here (sRGB-correct box filter) and each level is compressed on its own.
// Compressed results are stored in a small cache file (TextureCache.h). See Docs/Modules/Render.md.

#pragma once

#include <atomic>
#include <cstddef>
#include <limits>
#include <span>
#include <vector>

#include "ModelAsset.h"
#include "RenderFormat.h"

#include "Core/BasicTypes.h"

namespace jobs
{
	struct JobSystem;
}

namespace render
{
	// What an image is used for; it decides the codec and the channels that matter.
	enum class TextureRole : u8
	{
		COLOR, // base colour, emissive: sRGB-encoded, four channels
		DATA, // linear four-channel data: metallic-roughness, occlusion packed with others, anything unknown
		NORMAL, // tangent-space normal: red and green are x and y, the shader rebuilds z (PBR.hlsl reads .xy)
		SINGLE_CHANNEL, // one channel in red (an occlusion map that no other slot shares)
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
		bool m_HasBC7 = false;
		bool m_HasBC5 = false;
		bool m_HasBC4 = false;
		bool m_HasASTC4x4 = false;
	};

	inline constexpr u32 TEXTURE_BLOCK_DIMENSION = 4; // every codec here is 4 x 4 texels per block

	// Number of mip levels of a full chain down to 1 x 1.
	u32 FullMipCount(u32 width, u32 height);

	// Block codecs need whole blocks: width and height are multiples of 4 (and at least 4). Others use RGBA8.
	bool CanBlockCompress(u32 width, u32 height);

	// THE choice: the TextureFormat (RenderFormat.h) of one image on one device. Order: BC where the device has it (desktop), else ASTC (mobile),
	// else RGBA8. The sRGB variant (RGBA8_SRGB, BC7_SRGB, ASTC_4X4_SRGB) applies to COLOR only. NORMAL -> BC5 or ASTC; SINGLE_CHANNEL -> BC4 or ASTC; the rest -> BC7 or ASTC.
	TextureFormat ChooseTextureFormat(const TextureCodecSupport& support, TextureRole role, bool isSrgb, u32 width, u32 height);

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
		u64 m_Offset = 0; // into CompressedTexture::m_Data
		u64 m_Size = 0;
	};

	// All mip levels of one texture in one buffer, ready to upload level by level.
	struct CompressedTexture
	{
		TextureFormat m_Format = TextureFormat::NONE; // RGBA8 or RGBA8_SRGB when uncompressed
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
		// Set from any thread to give the call up: checked per mip level and per block row; the call then returns nothing.
		const std::atomic<bool>* m_Cancel = nullptr;
	};

	inline constexpr u32 BLOCK_ROWS_PER_JOB = 32; // block rows per job: 128 texel rows of one level

	// The largest width or height the compressor takes. Desktop devices offer 32768 (maxImageDimension2D), so this leaves room;
	// below it the byte count of an RGBA8 image (16 GiB at 65536 x 65536) fits u64, and the mip count stays at 17 levels.
	inline constexpr u32 MAX_COMPRESS_DIMENSION = 65536;

	// The most bytes one buffer of this process can hold (a signed offset reaches it): on a 32-bit target 2 GiB, so a large image
	// is refused instead of its size being cut short by a cast.
	inline constexpr u64 MAX_ADDRESSABLE_BYTES = static_cast<u64>(std::numeric_limits<std::ptrdiff_t>::max());

	// Bytes of a tightly packed RGBA8 image of width x height; 0 when a side is 0 or over MAX_COMPRESS_DIMENSION.
	constexpr u64 RGBAImageBytes(u32 width, u32 height)
	{
		if (width == 0 || height == 0 || width > MAX_COMPRESS_DIMENSION || height > MAX_COMPRESS_DIMENSION)
		{
			return 0;
		}

		return static_cast<u64>(width) * height * 4;
	}

	// True when `byteCount` bytes hold a width x height RGBA8 image that this process can address.
	constexpr bool IsRGBAInputValid(u32 width, u32 height, u64 byteCount)
	{
		const u64 imageBytes = RGBAImageBytes(width, height);

		return imageBytes != 0 && byteCount >= imageBytes && imageBytes <= MAX_ADDRESSABLE_BYTES;
	}

	// Mip chain + compression of every level. `rgba` holds the image: width x height x 4 bytes, no more is read. false = a size
	// of 0 or over MAX_COMPRESS_DIMENSION, fewer bytes than the image needs, an unsupported size or an encoder error.
	bool CompressTexture
	(
		std::span<const u8> rgba,
		u32 width,
		u32 height,
		TextureRole role,
		TextureFormat format,
		const CompressOptions& options,
		CompressedTexture& result
	);

	// Decodes one level back to RGBA8 (tests, CPU fallback). BC5 gives (x, y, 0, 255), BC4 (r, 0, 0, 255), ASTC with a
	// NORMAL role (x, y, 0, 255) and with SINGLE_CHANNEL (r, r, r, 255) because that is how the encoder swizzles.
	bool DecompressLevel(const CompressedTexture& texture, u32 level, std::vector<u8>& rgba);

	// Peak signal to noise ratio in dB over the channels in `channelMask` (bit 0 = red ... bit 3 = alpha); 99 for identical data.
	f64 PeakSignalToNoise(const u8* expected, const u8* actual, u64 pixelCount, u32 channelMask);
} // namespace render
