// Source/Render/RenderFormat.h
// The one texture-format and attachment vocabulary of the renderer.
//
// Types and users:
//   - TextureFormat, LoadOp, StoreOp and MAX_COLOR_ATTACHMENTS.
//   - Shared by the Device (Device.h), the frame graph (FrameGraph/FrameGraph.h)
//     and texture compression (TextureCompression.h).
//   - Host-free: no SDL or Vulkan header.
//     So render_core (frame graph, compression) and render_gpu (Device) use the same enums with no conversion between them.
//
// Format table:
//   - What a format looks like in memory comes from one constexpr table, TEXTURE_FORMAT_INFO.
//   - It has one row per TextureFormat in enum order, checked by static_assert.
//   - A row has the block size, bytes per block, the name,
//     and whether it is depth, sRGB-encoded or block-compressed.
//
// Blocks:
//   - Uncompressed formats are 1x1 blocks: one block is one pixel.
//   - Block-compressed formats (BC4/5/7, ASTC 4x4) store 4x4 pixels per block, so a 125x3 level is 32x1 blocks.
//   - Their sizes round up to whole blocks.
//
// USAGE
//   render::GetTextureFormatInfo(render::TextureFormat::BC7).m_BytesPerBlock   // 16
//   render::TextureLevelBytes(render::TextureFormat::RGBA16F, 256, 256)        // 512 KiB
//   render::IsDepthFormat(format), render::IsSRGBFormat(format), render::TextureFormatName(format)
//
// Adding a format:
//   - One enumerator here and one row in TEXTURE_FORMAT_INFO (the static_asserts fail until both exist).
//   - Then the backends' native mappings: ToSDL in DeviceResources.cpp, ToVulkanFormat in Vulkan/VulkanDevice.cpp.

#pragma once

#include "Core/BasicTypes.h"

namespace render
{
	// colour targets of one render pass (frame graph and Device alike)
	inline constexpr u32 MAX_COLOR_ATTACHMENTS = 4;

	enum class TextureFormat : u8
	{
		NONE,
		RGBA8, // R8G8B8A8_UNORM: the colour target of previews and screenshots
		RGBA8_SRGB, // R8G8B8A8_UNORM_SRGB: colour images (base colour, emissive); sampling returns linear values
		RGBA16F, // R16G16B16A16_FLOAT: HDR targets of the frame graph
		RGBA32F, // R32G32B32A32_FLOAT: exact readback (material golden: surface fields, no 8-bit rounding)
		D32F, // D32_FLOAT
		R32F, // R32_FLOAT: one float channel, a compute storage texture that is also sampled (Hi-Z pyramid levels)
		// Block-compressed, sampled-only (TextureCompression.h; UploadToTextureLevel takes one block-row-packed level at a time).
		BC7, // BC7_RGBA_UNORM
		BC7_SRGB, // BC7_RGBA_UNORM_SRGB
		BC5, // BC5_RG_UNORM: normal map x and y
		BC4, // BC4_R_UNORM: one channel
		ASTC_4X4, // ASTC_4x4_UNORM
		ASTC_4X4_SRGB, // ASTC_4x4_UNORM_SRGB
		// Small float formats of the environment lighting textures, sampled-only here (new values go at the end: the
		// texture cache keys on the number).
		RG16F, // R16G16_FLOAT: two channels (the BRDF table)
		RG11B10F, // R11G11B10 unsigned float, red in the low bits: HDR colour without sign or alpha (the specular cube)
		D16, // D16_UNORM: 16-bit normalized depth
	};
	inline constexpr u32 TEXTURE_FORMAT_COUNT = static_cast<u32>(TextureFormat::D16) + 1;

	// What happens to an attachment's contents when a render pass begins.
	enum class LoadOp : u8
	{
		LOAD, // keep the contents the texture already has (read from memory into tile memory)
		CLEAR,
		DONT_CARE, // the pass overwrites everything: nothing to load
	};

	// What happens to them when it ends.
	enum class StoreOp : u8
	{
		STORE, // someone reads the result later, or it is an output
		DONT_CARE, // nobody does: on a tile GPU the contents never leave tile memory
	};

	// How the samples of a multisampled attachment become the one value per pixel of its single-sample resolve target.
	enum class ResolveMode : u8
	{
		AVERAGE, // the mean of the samples: colour (our colour formats are UNORM or float, never integer)
		// The largest sample: depth. Our depth is forward Z (0 near, 1 far), so this is the farthest sample of the pixel, the
		// conservative value for occlusion culling. Optional in Vulkan (Capabilities::m_SupportsDepthResolveMax).
		MAX,
	};

	struct TextureFormatInfo
	{
		// the row's own format: the table is checked to be in enum order
		TextureFormat m_Format = TextureFormat::NONE;
		const char* m_Name = "";
		u32 m_BlockWidth = 1; // pixels per block, across
		u32 m_BlockHeight = 1; // pixels per block, down
		u32 m_BytesPerBlock = 0; // 0 for TextureFormat::NONE
		bool m_IsDepth = false;
		bool m_IsSrgb = false; // sampling converts sRGB-encoded values to linear
	};

	namespace detail
	{
		// BC4/5/7 and ASTC 4x4: 4x4 pixels per block
		inline constexpr u32 COMPRESSED_BLOCK_SIZE = 4;
		inline constexpr u32 BC4_BYTES_PER_BLOCK = 8; // one channel, 64 bits per block
		inline constexpr u32 BC_ASTC_BYTES_PER_BLOCK = 16; // BC5, BC7 and ASTC: 128 bits per block

		constexpr TextureFormatInfo Uncompressed(TextureFormat format, const char* name, u32 bytesPerPixel)
		{
			return
			{
				.m_Format = format,
				.m_Name = name,
				.m_BytesPerBlock = bytesPerPixel,
			};
		}

		constexpr TextureFormatInfo Compressed(TextureFormat format, const char* name, u32 bytesPerBlock, bool isSrgb)
		{
			return
			{
				.m_Format = format,
				.m_Name = name,
				.m_BlockWidth = COMPRESSED_BLOCK_SIZE,
				.m_BlockHeight = COMPRESSED_BLOCK_SIZE,
				.m_BytesPerBlock = bytesPerBlock,
				.m_IsSrgb = isSrgb,
			};
		}
	} // namespace detail

	// One row per TextureFormat, in enum order.
	inline constexpr TextureFormatInfo TEXTURE_FORMAT_INFO[] =
	{
		{ .m_Format = TextureFormat::NONE, .m_Name = "none" },
		detail::Uncompressed(TextureFormat::RGBA8, "RGBA8", 4),
		{
			.m_Format = TextureFormat::RGBA8_SRGB,
			.m_Name = "RGBA8_SRGB",
			.m_BytesPerBlock = 4,
			.m_IsSrgb = true,
		},
		detail::Uncompressed(TextureFormat::RGBA16F, "RGBA16F", 8),
		detail::Uncompressed(TextureFormat::RGBA32F, "RGBA32F", 16),
		{
			.m_Format = TextureFormat::D32F,
			.m_Name = "D32F",
			.m_BytesPerBlock = 4,
			.m_IsDepth = true,
		},
		detail::Uncompressed(TextureFormat::R32F, "R32F", 4),
		detail::Compressed(TextureFormat::BC7, "BC7", detail::BC_ASTC_BYTES_PER_BLOCK, false),
		detail::Compressed(TextureFormat::BC7_SRGB, "BC7_SRGB", detail::BC_ASTC_BYTES_PER_BLOCK, true),
		detail::Compressed(TextureFormat::BC5, "BC5", detail::BC_ASTC_BYTES_PER_BLOCK, false),
		detail::Compressed(TextureFormat::BC4, "BC4", detail::BC4_BYTES_PER_BLOCK, false),
		detail::Compressed(TextureFormat::ASTC_4X4, "ASTC_4X4", detail::BC_ASTC_BYTES_PER_BLOCK, false),
		detail::Compressed(TextureFormat::ASTC_4X4_SRGB, "ASTC_4X4_SRGB", detail::BC_ASTC_BYTES_PER_BLOCK, true),
		detail::Uncompressed(TextureFormat::RG16F, "RG16F", 4),
		detail::Uncompressed(TextureFormat::RG11B10F, "RG11B10F", 4),
		{
			.m_Format = TextureFormat::D16,
			.m_Name = "D16",
			.m_BytesPerBlock = 2,
			.m_IsDepth = true,
		},
	};
	static_assert
	(
		sizeof TEXTURE_FORMAT_INFO / sizeof TEXTURE_FORMAT_INFO[0] == TEXTURE_FORMAT_COUNT,
		"one row per TextureFormat"
	);

	namespace detail
	{
		constexpr bool IsTextureFormatInfoInEnumOrder()
		{
			for (u32 i = 0; i < TEXTURE_FORMAT_COUNT; ++i)
			{
				if (static_cast<u32>(TEXTURE_FORMAT_INFO[i].m_Format) != i)
				{
					return false;
				}
			}

			return true;
		}

		constexpr u32 DivideRoundingUp(u32 value, u32 divisor)
		{
			return value / divisor + (value % divisor != 0 ? 1u : 0u);
		}
	} // namespace detail

	static_assert(detail::IsTextureFormatInfoInEnumOrder(), "TEXTURE_FORMAT_INFO rows are in TextureFormat order");

	// The row of `format`; the NONE row for a value outside the enum.
	constexpr const TextureFormatInfo& GetTextureFormatInfo(TextureFormat format)
	{
		const u32 index = static_cast<u32>(format);

		return TEXTURE_FORMAT_INFO[index < TEXTURE_FORMAT_COUNT ? index : 0];
	}

	constexpr bool IsBlockCompressed(TextureFormat format)
	{
		return GetTextureFormatInfo(format).m_BlockWidth > 1;
	}

	constexpr bool IsDepthFormat(TextureFormat format)
	{
		return GetTextureFormatInfo(format).m_IsDepth;
	}

	constexpr bool IsSRGBFormat(TextureFormat format)
	{
		return GetTextureFormatInfo(format).m_IsSrgb;
	}

	// Formats of material images, which repeat when they have no sampler of their own (the glTF default): the plain and sRGB
	// colour formats and the block-compressed ones. Every back end chooses a texture's sampler by this.
	constexpr bool IsMaterialImageFormat(TextureFormat format)
	{
		const bool isCompressed = IsBlockCompressed(format);

		return format == TextureFormat::RGBA8 || format == TextureFormat::RGBA8_SRGB || isCompressed;
	}

	constexpr const char* TextureFormatName(TextureFormat format)
	{
		return GetTextureFormatInfo(format).m_Name;
	}

	// Bytes of one pixel of an uncompressed format (D16: 2, RGBA8, D32F, R32F, RG16F and RG11B10F: 4, RGBA16F: 8, RGBA32F: 16);
	// 0 for a block-compressed format, whose pixels have no whole byte size.
	constexpr u32 BytesPerPixel(TextureFormat format)
	{
		const TextureFormatInfo& info = GetTextureFormatInfo(format);

		return info.m_BlockWidth == 1 && info.m_BlockHeight == 1 ? info.m_BytesPerBlock : 0;
	}

	// Bytes of one row of blocks of a level `width` pixels wide (tightly packed).
	constexpr u64 BlockRowBytes(TextureFormat format, u32 width)
	{
		const TextureFormatInfo& info = GetTextureFormatInfo(format);

		return static_cast<u64>(detail::DivideRoundingUp(width, info.m_BlockWidth)) * info.m_BytesPerBlock;
	}

	// Bytes of one tightly packed level of `width` x `height` pixels. In u64: a 16384x16384 RGBA32F level is 4 GiB.
	constexpr u64 TextureLevelBytes(TextureFormat format, u32 width, u32 height)
	{
		const TextureFormatInfo& info = GetTextureFormatInfo(format);

		if (info.m_BytesPerBlock == 0)
		{
			return 0;
		}

		const u64 rowBytes = BlockRowBytes(format, width);
		const u64 blockRows = detail::DivideRoundingUp(height, info.m_BlockHeight);

		return rowBytes * blockRows;
	}
} // namespace render
