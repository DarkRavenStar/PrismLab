// Source/Render/Tests/TextureCompressionTests.cpp
// Host-free tests of texture compression: the format choice per capability set, block sizes, model image roles, mip chains,
// round-trip quality per codec (PSNR thresholds on synthetic fixtures), parallel = serial output, and the cache file.
// Thresholds are deliberately loose (about 6 dB under what the encoders reach on these smooth fixtures); the verification
// build prints the measured values (PRISMLAB_TEXTURE_TEST_VERBOSE=1) so they can be tightened.

#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#ifdef _WIN32
#include <process.h>
#else
#include <unistd.h>
#endif
#include <string>
#include <vector>

#include "doctest/doctest.h"

#include "Core/SRGBConversion.h"
#include "Jobs/JobSystem.h"
#include "Platform/FileWrite.h"
#include "Render/MipFilter.h"
#include "Render/ModelViewer.h"
#include "Render/TextureCache.h"
#include "Render/TextureCompression.h"
#include "Render/TextureKTX2Writer.h"

namespace rg = render;

namespace
{
	constexpr u32 FIXTURE_SIZE = 64;
	constexpr u32 PARALLEL_FIXTURE_WIDTH = 128;
	constexpr u32 PARALLEL_FIXTURE_HEIGHT = 256; // 64 block rows: two chunks of BLOCK_ROWS_PER_JOB
	constexpr u32 WORKER_COUNT = 3;
	constexpr u32 KTX2_IDENTIFIER_BYTES = 12; // the file identifier; the u32 vkFormat follows
	constexpr u32 KTX2_WORD_BYTES = 4; // the header fields are u32, little endian
	constexpr u32 KTX2_PIXEL_WIDTH_OFFSET = KTX2_IDENTIFIER_BYTES + 2 * KTX2_WORD_BYTES; // after vkFormat and typeSize
	constexpr u32 KTX2_LEVEL_COUNT_OFFSET = KTX2_IDENTIFIER_BYTES + 7 * KTX2_WORD_BYTES;
	constexpr u32 KTX2_DESCRIPTOR_OFFSET = 48; // where the header names the place of the format descriptor
	constexpr u32 KTX2_LEVEL_ENTRY_BYTES = 24; // offset, size and uncompressed size of a level, u64 each
	constexpr u32 KTX2_LEVEL_INDEX_OFFSET = 80; // the 48-byte header and the 32 bytes of data-format and key-value offsets
	constexpr u32 HUGE_DIMENSION = 0x7FFFFFFF; // far past the file, as a size or a byte offset

	// Channel masks for PeakSignalToNoise.
	constexpr u32 CHANNELS_RGBA = 0xF;
	constexpr u32 CHANNELS_RG = 0x3;
	constexpr u32 CHANNELS_R = 0x1;

	// PSNR floors in dB, level 0 of the fixtures. The encoders reach roughly 6 dB or more above each.
	constexpr f64 MIN_PSNR_BC7 = 38.0;
	constexpr f64 MIN_PSNR_BC5 = 38.0;
	constexpr f64 MIN_PSNR_BC4 = 40.0;
	constexpr f64 MIN_PSNR_ASTC = 36.0;
	constexpr f64 MIN_PSNR_ASTC_TWO_CHANNEL = 38.0;
	constexpr f64 MIN_PSNR_ASTC_ONE_CHANNEL = 38.0;

	constexpr rg::TextureCodecSupport DESKTOP =
	{
		.m_HasBC7 = true,
		.m_HasBC5 = true,
		.m_HasBC4 = true,
		.m_HasASTC4x4 = false,
	};
	constexpr rg::TextureCodecSupport MOBILE =
	{
		.m_HasBC7 = false,
		.m_HasBC5 = false,
		.m_HasBC4 = false,
		.m_HasASTC4x4 = true,
	};
	constexpr rg::TextureCodecSupport BOTH =
	{
		.m_HasBC7 = true,
		.m_HasBC5 = true,
		.m_HasBC4 = true,
		.m_HasASTC4x4 = true,
	};
	constexpr rg::TextureCodecSupport NO_CODECS = {};

	u8 ToByte(f64 unit)
	{
		return static_cast<u8>(std::lround(std::fmin(std::fmax(unit, 0.0), 1.0) * 255.0));
	}

	// Smooth colour with one hard edge: a gradient, two sine waves and a bright square.
	std::vector<u8> MakeColorFixture(u32 width, u32 height)
	{
		std::vector<u8> rgba(static_cast<size_t>(width) * height * 4);

		for (u32 y = 0; y < height; ++y)
		{
			for (u32 x = 0; x < width; ++x)
			{
				u8* texel = &rgba[(static_cast<size_t>(y) * width + x) * 4];
				const f64 u = static_cast<f64>(x) / width;
				const f64 v = static_cast<f64>(y) / height;
				const bool square = u > 0.25 && u < 0.5 && v > 0.25 && v < 0.5;
				texel[0] = ToByte(square ? 0.95 : 0.2 + 0.6 * u);
				texel[1] = ToByte(square ? 0.9 : 0.5 + 0.3 * std::sin(u * 9.0) * std::cos(v * 7.0));
				texel[2] = ToByte(square ? 0.1 : 0.3 + 0.5 * v);
				texel[3] = 255;
			}
		}

		return rgba;
	}

	// Tangent-space normals of a height field made of two bumps, encoded x, y, z in rgb.
	std::vector<u8> MakeNormalFixture(u32 width, u32 height)
	{
		std::vector<u8> rgba(static_cast<size_t>(width) * height * 4);

		for (u32 y = 0; y < height; ++y)
		{
			for (u32 x = 0; x < width; ++x)
			{
				const f64 u = static_cast<f64>(x) / width * 6.28318530718;
				const f64 v = static_cast<f64>(y) / height * 6.28318530718;
				const f64 slopeX = -0.35 * std::sin(u) * std::cos(v) + 0.1 * std::cos(2.0 * u);
				const f64 slopeY = -0.35 * std::cos(u) * std::sin(v);
				const f64 length = std::sqrt(slopeX * slopeX + slopeY * slopeY + 1.0);
				u8* texel = &rgba[(static_cast<size_t>(y) * width + x) * 4];
				texel[0] = ToByte(slopeX / length * 0.5 + 0.5);
				texel[1] = ToByte(slopeY / length * 0.5 + 0.5);
				texel[2] = ToByte(1.0 / length * 0.5 + 0.5);
				texel[3] = 255;
			}
		}

		return rgba;
	}

	// One channel (red) of a smooth pattern; the other channels are zero.
	std::vector<u8> MakeSingleChannelFixture(u32 width, u32 height)
	{
		std::vector<u8> rgba(static_cast<size_t>(width) * height * 4, 0);

		for (u32 y = 0; y < height; ++y)
		{
			for (u32 x = 0; x < width; ++x)
			{
				u8* texel = &rgba[(static_cast<size_t>(y) * width + x) * 4];
				const f64 u = static_cast<f64>(x) / width;
				const f64 v = static_cast<f64>(y) / height;
				texel[0] = ToByte(0.5 + 0.4 * std::sin(u * 8.0 + v * 3.0));
				texel[3] = 255;
			}
		}

		return rgba;
	}

	void ReportMeasured(const char* name, f64 psnr)
	{
		if (std::getenv("PRISMLAB_TEXTURE_TEST_VERBOSE") != nullptr)
		{
			std::printf("texture test: %s PSNR %.2f dB\n", name, psnr);
		}
	}

	// The linear format of an sRGB variant (BC7_SRGB -> BC7): which codec family a choice picked, apart from its colour space.
	rg::TextureFormat LinearFormat(rg::TextureFormat format)
	{
		switch (format)
		{
			case rg::TextureFormat::RGBA8_SRGB: return rg::TextureFormat::RGBA8;
			case rg::TextureFormat::BC7_SRGB: return rg::TextureFormat::BC7;
			case rg::TextureFormat::ASTC_4X4_SRGB: return rg::TextureFormat::ASTC_4X4;
			default: return format;
		}
	}

	// Compresses, then checks sizes of every level and the PSNR of level 0 over `channels`.
	void CheckRoundTrip(
		const char* name,
		const std::vector<u8>& source,
		rg::TextureRole role,
		rg::TextureFormat format,
		u32 channels,
		f64 minimumPsnr
	)
	{
		rg::CompressedTexture texture;
		REQUIRE(rg::CompressTexture(source, FIXTURE_SIZE, FIXTURE_SIZE, role, format, {}, texture));

		CHECK(texture.m_Levels.size() == rg::FullMipCount(FIXTURE_SIZE, FIXTURE_SIZE));
		u64 total = 0;

		for (const rg::CompressedLevel& level : texture.m_Levels)
		{
			CHECK(level.m_Size == rg::TextureLevelBytes(format, level.m_Width, level.m_Height));
			CHECK(level.m_Offset == total);
			total += level.m_Size;
		}

		CHECK(total == texture.m_Data.size());
		std::vector<u8> decoded;
		REQUIRE(rg::DecompressLevel(texture, 0, decoded));
		REQUIRE(decoded.size() == source.size());
		const f64 psnr = rg::PeakSignalToNoise(source.data(), decoded.data(), FIXTURE_SIZE * FIXTURE_SIZE, channels);

		ReportMeasured(name, psnr);
		CHECK_MESSAGE(psnr >= minimumPsnr, name);
		// The smallest level (a single block) decodes without error too.
		std::vector<u8> smallest;
		CHECK(rg::DecompressLevel(texture, static_cast<u32>(texture.m_Levels.size()) - 1, smallest));
	}
} // namespace

TEST_CASE("TextureFormat_DesktopPrefersBlockCodecs")
{
	const u32 size = 256;
	CHECK(LinearFormat(rg::ChooseTextureFormat(DESKTOP, rg::TextureRole::COLOR, true, size, size)) == rg::TextureFormat::BC7);

	CHECK(rg::IsSRGBFormat(rg::ChooseTextureFormat(DESKTOP, rg::TextureRole::COLOR, true, size, size)));
	CHECK(LinearFormat(rg::ChooseTextureFormat(DESKTOP, rg::TextureRole::DATA, false, size, size)) == rg::TextureFormat::BC7);

	CHECK(!rg::IsSRGBFormat(rg::ChooseTextureFormat(DESKTOP, rg::TextureRole::DATA, false, size, size)));
	CHECK(LinearFormat(rg::ChooseTextureFormat(DESKTOP, rg::TextureRole::NORMAL, false, size, size)) == rg::TextureFormat::BC5);
	CHECK
	(
		LinearFormat(rg::ChooseTextureFormat(DESKTOP, rg::TextureRole::SINGLE_CHANNEL, false, size, size)) ==
		rg::TextureFormat::BC4
	);
}

TEST_CASE("TextureFormat_MobileUsesAstc")
{
	const u32 size = 256;

	for (const rg::TextureRole role :
		 { rg::TextureRole::COLOR, rg::TextureRole::DATA, rg::TextureRole::NORMAL, rg::TextureRole::SINGLE_CHANNEL })
	{
		CHECK
		(
			LinearFormat(rg::ChooseTextureFormat(MOBILE, role, role == rg::TextureRole::COLOR, size, size)) ==
			rg::TextureFormat::ASTC_4X4
		);
	}

	CHECK(rg::IsSRGBFormat(rg::ChooseTextureFormat(MOBILE, rg::TextureRole::COLOR, true, size, size)));
}

TEST_CASE("TextureFormat_BlockCodecsWinWhenBothExist")
{
	const u32 size = 128;
	CHECK(LinearFormat(rg::ChooseTextureFormat(BOTH, rg::TextureRole::COLOR, true, size, size)) == rg::TextureFormat::BC7);

	CHECK(LinearFormat(rg::ChooseTextureFormat(BOTH, rg::TextureRole::NORMAL, false, size, size)) == rg::TextureFormat::BC5);
}

TEST_CASE("TextureFormat_FallsBackWhenUnsupportedOrUnaligned")
{
	// Nothing supported: RGBA8, sRGB kept for colour.
	const rg::TextureFormat none = rg::ChooseTextureFormat(NO_CODECS, rg::TextureRole::COLOR, true, 256, 256);
	CHECK(LinearFormat(none) == rg::TextureFormat::RGBA8);
	CHECK(rg::IsSRGBFormat(none));
	// Sizes that are not whole blocks stay uncompressed on every device.
	CHECK(LinearFormat(rg::ChooseTextureFormat(BOTH, rg::TextureRole::COLOR, true, 30, 32)) == rg::TextureFormat::RGBA8);

	CHECK(LinearFormat(rg::ChooseTextureFormat(BOTH, rg::TextureRole::COLOR, true, 32, 30)) == rg::TextureFormat::RGBA8);

	CHECK(LinearFormat(rg::ChooseTextureFormat(BOTH, rg::TextureRole::NORMAL, false, 2, 2)) == rg::TextureFormat::RGBA8);

	// Only BC5 present (no BC7): colour goes uncompressed, normals still compress.
	const rg::TextureCodecSupport bc5Only = { .m_HasBC5 = true };
	CHECK(LinearFormat(rg::ChooseTextureFormat(bc5Only, rg::TextureRole::COLOR, true, 64, 64)) == rg::TextureFormat::RGBA8);

	CHECK(LinearFormat(rg::ChooseTextureFormat(bc5Only, rg::TextureRole::NORMAL, false, 64, 64)) == rg::TextureFormat::BC5);

	// A device without BC5 / BC4 but with BC7 compresses normals and single channels as BC7.
	const rg::TextureCodecSupport bc7Only = { .m_HasBC7 = true };
	CHECK(LinearFormat(rg::ChooseTextureFormat(bc7Only, rg::TextureRole::NORMAL, false, 64, 64)) == rg::TextureFormat::BC7);
	CHECK
	(
		LinearFormat(rg::ChooseTextureFormat(bc7Only, rg::TextureRole::SINGLE_CHANNEL, false, 64, 64)) == rg::TextureFormat::BC7
	);

	// sRGB is only for colour: a normal map flagged sRGB by mistake is linear.
	CHECK(!rg::IsSRGBFormat(rg::ChooseTextureFormat(DESKTOP, rg::TextureRole::NORMAL, true, 64, 64)));
}

TEST_CASE("TextureSizes_BlocksAndMips")
{
	CHECK(rg::TextureLevelBytes(rg::TextureFormat::BC7, 8, 8) == 64);
	CHECK(rg::TextureLevelBytes(rg::TextureFormat::BC5, 8, 8) == 64);
	CHECK(rg::TextureLevelBytes(rg::TextureFormat::ASTC_4X4, 8, 8) == 64);
	CHECK(rg::TextureLevelBytes(rg::TextureFormat::BC4, 8, 8) == 32);
	CHECK(rg::TextureLevelBytes(rg::TextureFormat::RGBA8, 8, 8) == 256);
	// a partial block still takes a whole one
	CHECK(rg::TextureLevelBytes(rg::TextureFormat::BC7, 1, 1) == 16);

	CHECK(rg::TextureLevelBytes(rg::TextureFormat::BC4, 5, 2) == 16);
	CHECK(rg::FullMipCount(1, 1) == 1);
	CHECK(rg::FullMipCount(256, 64) == 9);
	CHECK(rg::FullMipCount(5, 3) == 3);
	CHECK(rg::CanBlockCompress(4, 4));
	CHECK(!rg::CanBlockCompress(2, 8));
	CHECK(!rg::CanBlockCompress(6, 8));
}

TEST_CASE("TextureRoles_FollowMaterialUse")
{
	rg::ModelAsset model;
	model.m_Images.resize(5);
	model.m_Images[0].m_IsSrgb = true; // base colour
	model.m_Images[2].m_IsSrgb = true; // wrongly flagged but only used as a normal map
	rg::ModelMaterial first;
	first.m_BaseColorTexture.m_Image = 0;
	first.m_NormalTexture.m_Image = 2;
	first.m_OcclusionTexture.m_Image = 3;
	first.m_MetallicRoughnessTexture.m_Image = 1;
	rg::ModelMaterial second;
	second.m_NormalTexture.m_Image = 4;
	second.m_OcclusionTexture.m_Image = 1; // image 1 is shared: metallic-roughness and occlusion
	second.m_BaseColorTexture.m_Image = 0;
	model.m_Materials = { first, second };
	const std::vector<rg::TextureRole> roles = rg::ClassifyModelImages(model);
	REQUIRE(roles.size() == 5);
	CHECK(roles[0] == rg::TextureRole::OPAQUE_COLOR); // both materials ignore its alpha
	CHECK(roles[1] == rg::TextureRole::DATA); // shared between two kinds of slot
	CHECK(roles[2] == rg::TextureRole::NORMAL);
	CHECK(roles[3] == rg::TextureRole::SINGLE_CHANNEL);
	CHECK(roles[4] == rg::TextureRole::NORMAL);
}

// Alpha weights the colour of a mip level only where it says how much of a texel is there: in the base colour of a masked or
// blended material. An opaque material ignores it, and in a sheen texture it is the roughness.
TEST_CASE("TextureMips_AlphaWeightsColourOnlyWhereItIsCoverage")
{
	rg::ModelImage image;
	image.m_Width = 2;
	image.m_Height = 2;
	image.m_IsSrgb = true;
	image.m_Rgba = { 255, 0, 0, 255, 0, 255, 0, 51, 0, 255, 0, 51, 0, 255, 0, 51 };
	const auto redOfNextLevel = [&](const rg::ModelMaterial& material)
	{
		rg::ModelAsset model;
		model.m_Images = { image };
		model.m_Materials = { material };
		const rg::ImageMipChain chain = rg::BuildImageMipChain(image, rg::ClassifyModelImages(model)[0]);

		return static_cast<int>(chain.m_Levels[1][0]);
	};

	const int quarterOfTheLight = 137; // sRGB value of 0.25
	const int coverageShare = 206; // sRGB value of 255 / (255 + 3 * 51)
	rg::ModelMaterial material;
	material.m_BaseColorTexture.m_Image = 0;
	material.m_AlphaMode = rg::AlphaMode::OPAQUE_SURFACE;
	CHECK(std::abs(redOfNextLevel(material) - quarterOfTheLight) <= 1);
	material.m_AlphaMode = rg::AlphaMode::MASK;
	CHECK(std::abs(redOfNextLevel(material) - coverageShare) <= 1);
	material.m_AlphaMode = rg::AlphaMode::BLEND;
	CHECK(std::abs(redOfNextLevel(material) - coverageShare) <= 1);
	rg::ModelMaterial sheen;
	sheen.m_AlphaMode = rg::AlphaMode::MASK;
	sheen.m_SheenTexture.m_Image = 0;
	CHECK(std::abs(redOfNextLevel(sheen) - quarterOfTheLight) <= 1);
}

TEST_CASE("TextureMips_OnlyAnImageThatStaysRgba8GetsAnRgba8Chain")
{
	rg::ModelImage blocks;
	blocks.m_Width = 8;
	blocks.m_Height = 8;
	blocks.m_Rgba.assign(8 * 8 * 4, 128);
	rg::ModelImage oddSize = blocks;
	oddSize.m_Width = 6; // not a whole number of blocks
	oddSize.m_Rgba.assign(6 * 8 * 4, 128);
	rg::ModelImage undecoded = blocks;
	undecoded.m_Rgba.clear(); // did not decode: nothing to upload
	const rg::CompressOptions options = { .m_Quality = rg::CompressionQuality::FAST };
	const std::string noCache;

	// Every codec present: compressed levels and no RGBA8 chain at all.
	const rg::PreparedModelImage compressed = rg::PrepareModelImage(noCache, blocks, rg::TextureRole::COLOR, DESKTOP, options);

	CHECK(compressed.m_Compressed.m_Levels.size() == rg::FullMipCount(8, 8));
	CHECK(compressed.m_MipChain.m_Levels.empty());

	// An image that cannot be block compressed: the chain, the same pixels as BuildImageMipChain gives.
	const rg::PreparedModelImage odd = rg::PrepareModelImage(noCache, oddSize, rg::TextureRole::DATA, DESKTOP, options);

	CHECK(odd.m_Compressed.m_Levels.empty());
	CHECK(odd.m_MipChain.m_Levels.size() == rg::FullMipCount(6, 8));
	CHECK(odd.m_MipChain.m_Levels == rg::BuildImageMipChain(oddSize, rg::TextureRole::DATA).m_Levels);

	// Compression off or no codec: the chain.
	const rg::PreparedModelImage off = rg::PrepareModelImage(noCache, blocks, rg::TextureRole::COLOR, NO_CODECS, options);

	CHECK(off.m_Compressed.m_Levels.empty());
	CHECK(off.m_MipChain.m_Levels == rg::BuildImageMipChain(blocks, rg::TextureRole::COLOR).m_Levels);

	// A codec for one role only: the other roles stay RGBA8.
	const rg::TextureCodecSupport bc5Only = { .m_HasBC5 = true };
	const rg::PreparedModelImage normal = rg::PrepareModelImage(noCache, blocks, rg::TextureRole::NORMAL, bc5Only, options);

	CHECK((!normal.m_Compressed.m_Levels.empty() && normal.m_MipChain.m_Levels.empty()));
	const rg::PreparedModelImage data = rg::PrepareModelImage(noCache, blocks, rg::TextureRole::DATA, bc5Only, options);

	CHECK((data.m_Compressed.m_Levels.empty() && !data.m_MipChain.m_Levels.empty()));

	const rg::PreparedModelImage nothing = rg::PrepareModelImage(noCache, undecoded, rg::TextureRole::DATA, DESKTOP, options);

	CHECK((nothing.m_Compressed.m_Levels.empty() && nothing.m_MipChain.m_Levels.empty()));
}

TEST_CASE("TextureMips_BothChainsAgreeOnSrgbColour")
{
	// The uncompressed upload and the compressor's input must hold the same levels. Sides that are powers of two and uneven
	// values, so that every level mixes different colours.
	rg::ModelImage image;
	image.m_Width = 16;
	image.m_Height = 8;
	image.m_IsSrgb = true;
	image.m_Rgba.resize(static_cast<size_t>(image.m_Width) * image.m_Height * 4);

	for (size_t i = 0; i < image.m_Rgba.size(); ++i)
	{
		image.m_Rgba[i] = static_cast<u8>(i * 37 + i / 11);
	}

	const rg::ImageMipChain uncompressed = rg::BuildImageMipChain(image, rg::TextureRole::COLOR);
	const std::vector<rg::MipImage> compressorInput =
		rg::BuildMipChain(image.m_Rgba.data(), image.m_Width, image.m_Height, rg::TextureRole::COLOR, true);

	REQUIRE(uncompressed.m_Levels.size() == compressorInput.size());

	for (size_t level = 0; level < compressorInput.size(); ++level)
	{
		REQUIRE(uncompressed.m_Levels[level].size() == compressorInput[level].m_Rgba.size());
		CHECK(uncompressed.m_Levels[level] == compressorInput[level].m_Rgba);
	}
}

namespace
{
	constexpr u32 TEXEL_BYTES = 4;
	constexpr int ONE_BYTE_STEP = 1;
	constexpr u32 RANDOM_IMAGE_SIZE = 4;
	constexpr u32 RANDOM_SEED = 0x2545F491u;

	// A model image of RGBA bytes.
	rg::ModelImage MakeModelImage(const std::vector<u8>& rgba, u32 width, u32 height, bool isSrgb)
	{
		rg::ModelImage image;
		image.m_Width = width;
		image.m_Height = height;
		image.m_IsSrgb = isSrgb;
		image.m_Rgba = rgba;

		return image;
	}

	// One byte of the level of the RGBA8 fallback chain.
	int FallbackByte(const rg::ModelImage& image, rg::TextureRole role, u32 level, u32 byteIndex)
	{
		const rg::ImageMipChain chain = rg::BuildImageMipChain(image, role);

		return static_cast<int>(chain.m_Levels.at(level).at(byteIndex));
	}

	// One byte of the level of the compressor's input chain.
	int CompressorByte(const rg::ModelImage& image, rg::TextureRole role, u32 level, u32 byteIndex)
	{
		const std::vector<rg::MipImage> chain =
			rg::BuildMipChain(image.m_Rgba.data(), image.m_Width, image.m_Height, role, image.m_IsSrgb);

		return static_cast<int>(chain.at(level).m_Rgba.at(byteIndex));
	}

	// Pseudo-random RGBA bytes (xorshift32), the same for every run.
	std::vector<u8> MakeRandomRGBA(u32 width, u32 height)
	{
		std::vector<u8> rgba(static_cast<size_t>(width) * height * TEXEL_BYTES);
		u32 state = RANDOM_SEED;

		for (u8& value : rgba)
		{
			state ^= state << 13;
			state ^= state >> 17;
			state ^= state << 5;
			value = static_cast<u8>(state >> 24);
		}

		return rgba;
	}
} // namespace

TEST_CASE("TextureMips_TransparentTexelsAddNoColour")
{
	// One opaque red texel among three fully transparent black ones: the level keeps the red and a quarter of the alpha,
	// instead of a dark red that the black of the transparent texels pulled down.
	const std::vector<u8> pixels = { 255, 0, 0, 255, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 };

	for (const bool isSrgb : { true, false })
	{
		const rg::ModelImage image = MakeModelImage(pixels, 2, 2, isSrgb);

		CHECK(std::abs(FallbackByte(image, rg::TextureRole::COLOR, 1, 0) - 255) <= ONE_BYTE_STEP);
		CHECK(FallbackByte(image, rg::TextureRole::COLOR, 1, 1) == 0);
		CHECK(std::abs(FallbackByte(image, rg::TextureRole::COLOR, 1, 3) - 64) <= ONE_BYTE_STEP);
		CHECK(std::abs(CompressorByte(image, rg::TextureRole::COLOR, 1, 0) - 255) <= ONE_BYTE_STEP);
		CHECK(CompressorByte(image, rg::TextureRole::COLOR, 1, 1) == 0);
		CHECK(std::abs(CompressorByte(image, rg::TextureRole::COLOR, 1, 3) - 64) <= ONE_BYTE_STEP);
	}

	// Data is not colour: its channels stay the plain mean whatever the alpha is.
	const rg::ModelImage data = MakeModelImage(pixels, 2, 2, false);

	CHECK(std::abs(FallbackByte(data, rg::TextureRole::DATA, 1, 0) - 64) <= ONE_BYTE_STEP);
	CHECK(std::abs(CompressorByte(data, rg::TextureRole::DATA, 1, 0) - 64) <= ONE_BYTE_STEP);

	// Fully transparent everywhere: no colour to weigh, so the plain mean is kept.
	const std::vector<u8> invisible = { 200, 0, 0, 0, 100, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 };
	const rg::ModelImage hidden = MakeModelImage(invisible, 2, 2, false);

	CHECK(std::abs(FallbackByte(hidden, rg::TextureRole::COLOR, 1, 0) - 75) <= ONE_BYTE_STEP);
	CHECK(std::abs(CompressorByte(hidden, rg::TextureRole::COLOR, 1, 0) - 75) <= ONE_BYTE_STEP);
}

TEST_CASE("TextureMips_FallbackChainRenormalisesNormals")
{
	// Two different tilts, (0.6, 0, 0.8) and (0, 0.6, 0.8), each twice. Their stored mean is shorter than one; the level
	// must hold the unit vector in the same direction.
	const std::vector<u8> tilts = { 204, 128, 230, 255, 128, 204, 230, 255, 204, 128, 230, 255, 128, 204, 230, 255 };
	const rg::ModelImage image = MakeModelImage(tilts, 2, 2, false);
	constexpr f32 DECODE_SCALE = 2.0f / 255.0f;
	constexpr f32 LENGTH_TOLERANCE = 1.0f / 127.0f;

	for (const bool isFallback : { true, false })
	{
		f32 vector[3];

		for (u32 c = 0; c < 3; ++c)
		{
			const int byte = isFallback ? FallbackByte(image, rg::TextureRole::NORMAL, 1, c)
										: CompressorByte(image, rg::TextureRole::NORMAL, 1, c);

			vector[c] = static_cast<f32>(byte) * DECODE_SCALE - 1.0f;
		}

		const f32 length = std::sqrt(vector[0] * vector[0] + vector[1] * vector[1] + vector[2] * vector[2]);

		CHECK(std::abs(length - 1.0f) <= LENGTH_TOLERANCE);
		// the direction of the mean: x and y equal, z the larger
		CHECK(std::abs(vector[0] - vector[1]) <= LENGTH_TOLERANCE);
		CHECK(vector[2] > vector[0]);
	}
}

TEST_CASE("TextureMips_FallbackAndCompressorChainsAreTheSameBytes")
{
	struct RoleCase
	{
		rg::TextureRole m_Role;
		bool m_IsSrgb;
	};

	const RoleCase cases[] =
	{
		{ .m_Role = rg::TextureRole::COLOR, .m_IsSrgb = true },
		{ .m_Role = rg::TextureRole::COLOR, .m_IsSrgb = false },
		{ .m_Role = rg::TextureRole::DATA, .m_IsSrgb = false },
		{ .m_Role = rg::TextureRole::NORMAL, .m_IsSrgb = false },
		{ .m_Role = rg::TextureRole::SINGLE_CHANNEL, .m_IsSrgb = false },
	};

	const std::vector<u8> pixels = MakeRandomRGBA(RANDOM_IMAGE_SIZE, RANDOM_IMAGE_SIZE);

	for (const RoleCase& roleCase : cases)
	{
		const rg::ModelImage image = MakeModelImage(pixels, RANDOM_IMAGE_SIZE, RANDOM_IMAGE_SIZE, roleCase.m_IsSrgb);
		const rg::ImageMipChain fallback = rg::BuildImageMipChain(image, roleCase.m_Role);
		const std::vector<rg::MipImage> compressorInput =
			rg::BuildMipChain(pixels.data(), RANDOM_IMAGE_SIZE, RANDOM_IMAGE_SIZE, roleCase.m_Role, roleCase.m_IsSrgb);

		REQUIRE(fallback.m_Levels.size() == compressorInput.size());

		for (size_t level = 0; level < compressorInput.size(); ++level)
		{
			CHECK(fallback.m_Levels[level] == compressorInput[level].m_Rgba);
		}
	}
}

TEST_CASE("TextureMips_BoxFilter")
{
	// A flat sRGB colour stays that colour on every level.
	std::vector<u8> flat(8 * 8 * 4);

	for (size_t i = 0; i < flat.size(); i += 4)
	{
		flat[i] = 200;
		flat[i + 1] = 100;
		flat[i + 2] = 30;
		flat[i + 3] = 255;
	}

	const std::vector<rg::MipImage> chain = rg::BuildMipChain(flat.data(), 8, 8, rg::TextureRole::COLOR, true);
	REQUIRE(chain.size() == 4);
	CHECK((chain[1].m_Width == 4 && chain[3].m_Width == 1 && chain[3].m_Height == 1));

	for (const rg::MipImage& mip : chain)
	{
		CHECK(std::abs(static_cast<int>(mip.m_Rgba[0]) - 200) <= 1);
		CHECK(std::abs(static_cast<int>(mip.m_Rgba[1]) - 100) <= 1);
		CHECK(std::abs(static_cast<int>(mip.m_Rgba[2]) - 30) <= 1);
	}

	// sRGB averaging happens in linear light: black and white average to 0.5 linear = about 188 encoded, not 128.
	std::vector<u8> pattern =
	{
		0,
		0,
		0,
		255,
		255,
		255,
		255,
		255,
		255,
		255,
		255,
		255,
		0,
		0,
		0,
		255,
	};

	const std::vector<rg::MipImage> checker = rg::BuildMipChain(pattern.data(), 2, 2, rg::TextureRole::COLOR, true);

	REQUIRE(checker.size() == 2);
	CHECK(std::abs(static_cast<int>(checker[1].m_Rgba[0]) - 188) <= 2);
	// Linear data is a plain average.
	const std::vector<rg::MipImage> linear = rg::BuildMipChain(pattern.data(), 2, 2, rg::TextureRole::DATA, false);

	CHECK(std::abs(static_cast<int>(linear[1].m_Rgba[0]) - 128) <= 1);
	// Normals are renormalised: the average of two opposite tilts is still a unit vector pointing up.
	const std::vector<u8> tilts = { 255, 128, 255, 255, 0, 128, 255, 255,
		255, 128, 255, 255, 0, 128, 255, 255 };

	const std::vector<rg::MipImage> normals = rg::BuildMipChain(tilts.data(), 2, 2, rg::TextureRole::NORMAL, false);

	CHECK(std::abs(static_cast<int>(normals[1].m_Rgba[0]) - 128) <= 1);
	CHECK(std::abs(static_cast<int>(normals[1].m_Rgba[2]) - 255) <= 1);
}

TEST_CASE("TextureMips_OddSizesKeepTheLastRowAndColumn")
{
	// 5 x 3, black but for the far corner: halved to 2 x 1, whose second texel covers that corner (weight 2 of 5 along x,
	// 1 of 3 along y), and the 1 x 1 level is the mean of the whole image.
	std::vector<u8> pixels(5 * 3 * 4, 0);
	pixels[(2 * 5 + 4) * 4] = 255;
	const std::vector<rg::MipImage> chain = rg::BuildMipChain(pixels.data(), 5, 3, rg::TextureRole::DATA, false);

	REQUIRE(chain.size() == 3);
	REQUIRE((chain[1].m_Width == 2 && chain[1].m_Height == 1));
	CHECK(chain[1].m_Rgba[0] == 0);
	CHECK(chain[1].m_Rgba[4] == 34);
	CHECK(chain[2].m_Rgba[0] == 17);
}

TEST_CASE("TextureMips_FootprintWeightsPastThirtyTwoBitsDoNotWrap")
{
	// The footprint of an odd size past 65535 carries weights and a total whose products pass 2^32 (a 65537 x 65537 image
	// would need 16 GiB), so the weights are set by hand on a 3 x 3 source: each axis weighs 65536 per texel, 196608 in
	// total. The product of two totals is 2^32 x 9, which needs 64 bits (it is zero in 32 bits).
	constexpr u32 HEAVY_WEIGHT = 65536;
	constexpr u32 SOURCE_SIZE = 3;
	constexpr u8 DARK = 0;
	constexpr u8 BRIGHT = 200;
	constexpr u8 OPAQUE_ALPHA = 255;
	constexpr u32 ALPHA_CHANNEL = 3;
	constexpr int EXPECTED_MEAN = 133; // (0 + 200 + 200) / 3 = 133.3 along x, the same on every row

	const rg::MipFootprint axis =
	{
		.m_First = 0,
		.m_Count = SOURCE_SIZE,
		.m_Weights = { HEAVY_WEIGHT, HEAVY_WEIGHT, HEAVY_WEIGHT },
		.m_TotalWeight = HEAVY_WEIGHT * SOURCE_SIZE,
	};

	std::vector<u8> pixels(static_cast<size_t>(SOURCE_SIZE) * SOURCE_SIZE * rg::MIP_CHANNEL_COUNT);

	for (size_t texel = 0; texel < static_cast<size_t>(SOURCE_SIZE) * SOURCE_SIZE; ++texel)
	{
		const u8 value = texel % SOURCE_SIZE == 0 ? DARK : BRIGHT;

		for (u32 c = 0; c < rg::MIP_CHANNEL_COUNT; ++c)
		{
			// equal alpha everywhere: no colour weighting
			pixels[texel * rg::MIP_CHANNEL_COUNT + c] = c == ALPHA_CHANNEL ? OPAQUE_ALPHA : value;
		}
	}

	const std::array<f32, core::SRGB_DECODE_TABLE_SIZE>& decode = core::SRGBDecodeTable();

	for (const rg::TextureRole role : { rg::TextureRole::DATA, rg::TextureRole::COLOR })
	{
		u8 texel[rg::MIP_CHANNEL_COUNT] = {};

		rg::FilterMipTexel(pixels.data(), SOURCE_SIZE, axis, axis, role, false, decode, texel);

		for (u32 c = 0; c < ALPHA_CHANNEL; ++c)
		{
			CHECK(std::abs(static_cast<int>(texel[c]) - EXPECTED_MEAN) <= ONE_BYTE_STEP);
		}

		CHECK(texel[ALPHA_CHANNEL] == OPAQUE_ALPHA);
	}
}

TEST_CASE("TextureMips_RowEntryMatchesTexelEntryInEveryMode")
{
	// 5 x 7 halves to 2 x 3 and both axes are odd, so every footprint is three texels wide. Alpha varies from texel to texel so
	// the colour modes weight by it, and the stored vectors differ so the normal mode renormalises.
	constexpr u32 SOURCE_WIDTH = 5;
	constexpr u32 SOURCE_HEIGHT = 7;
	constexpr u32 DESTINATION_WIDTH = SOURCE_WIDTH / 2;
	constexpr u32 DESTINATION_HEIGHT = SOURCE_HEIGHT / 2;
	constexpr u32 CHANNEL_STRIDE = 37; // spreads the texel number over the byte range, a different value per channel
	constexpr u32 TEXEL_STRIDE = 53;
	constexpr u32 BYTE_RANGE = 256;
	constexpr u32 ALPHA_CHANNEL = 3;
	constexpr u32 MINIMUM_ALPHA = 16; // keeps every footprint's alpha above zero

	std::vector<u8> pixels(static_cast<size_t>(SOURCE_WIDTH) * SOURCE_HEIGHT * rg::MIP_CHANNEL_COUNT);

	for (u32 texel = 0; texel < SOURCE_WIDTH * SOURCE_HEIGHT; ++texel)
	{
		for (u32 c = 0; c < rg::MIP_CHANNEL_COUNT; ++c)
		{
			const u32 value = (texel * TEXEL_STRIDE + c * CHANNEL_STRIDE) % BYTE_RANGE;
			pixels[texel * rg::MIP_CHANNEL_COUNT + c] = static_cast<u8>(c == ALPHA_CHANNEL ? MINIMUM_ALPHA + value / 2 : value);
		}
	}

	struct Mode
	{
		rg::TextureRole m_Role;
		bool m_IsSrgb;
	};

	const Mode modes[] =
	{
		{ .m_Role = rg::TextureRole::DATA, .m_IsSrgb = false },
		{ .m_Role = rg::TextureRole::NORMAL, .m_IsSrgb = false },
		{ .m_Role = rg::TextureRole::COLOR, .m_IsSrgb = false },
		{ .m_Role = rg::TextureRole::COLOR, .m_IsSrgb = true },
	};

	const std::array<f32, core::SRGB_DECODE_TABLE_SIZE>& decode = core::SRGBDecodeTable();

	for (const Mode& mode : modes)
	{
		for (u32 y = 0; y < DESTINATION_HEIGHT; ++y)
		{
			std::vector<u8> row(static_cast<size_t>(DESTINATION_WIDTH) * rg::MIP_CHANNEL_COUNT);
			rg::FilterMipLevelRow
			(
				pixels.data(),
				SOURCE_WIDTH,
				SOURCE_HEIGHT,
				y,
				DESTINATION_WIDTH,
				mode.m_Role,
				mode.m_IsSrgb,
				decode,
				row.data()
			);

			for (u32 x = 0; x < DESTINATION_WIDTH; ++x)
			{
				u8 texel[rg::MIP_CHANNEL_COUNT] = {};
				const rg::MipFootprint rows = rg::GetMipFootprint(SOURCE_HEIGHT, y);
				const rg::MipFootprint columns = rg::GetMipFootprint(SOURCE_WIDTH, x);
				rg::FilterMipTexel(pixels.data(), SOURCE_WIDTH, rows, columns, mode.m_Role, mode.m_IsSrgb, decode, texel);

				for (u32 c = 0; c < rg::MIP_CHANNEL_COUNT; ++c)
				{
					CHECK(row[x * rg::MIP_CHANNEL_COUNT + c] == texel[c]);
				}
			}
		}
	}
}

TEST_CASE("TextureRoundTrip_Bc7Color")
{
	const std::vector<u8> source = MakeColorFixture(FIXTURE_SIZE, FIXTURE_SIZE);
	CheckRoundTrip("BC7 sRGB colour", source, rg::TextureRole::COLOR, rg::TextureFormat::BC7_SRGB, CHANNELS_RGBA, MIN_PSNR_BC7);

	CheckRoundTrip("BC7 linear data", source, rg::TextureRole::DATA, rg::TextureFormat::BC7, CHANNELS_RGBA, MIN_PSNR_BC7);
}

TEST_CASE("TextureRoundTrip_Bc5Normal")
{
	const std::vector<u8> source = MakeNormalFixture(FIXTURE_SIZE, FIXTURE_SIZE);
	CheckRoundTrip("BC5 normal", source, rg::TextureRole::NORMAL, rg::TextureFormat::BC5, CHANNELS_RG, MIN_PSNR_BC5);
}

TEST_CASE("TextureRoundTrip_Bc4SingleChannel")
{
	const std::vector<u8> source = MakeSingleChannelFixture(FIXTURE_SIZE, FIXTURE_SIZE);
	CheckRoundTrip
	(
		"BC4 one channel",
		source,
		rg::TextureRole::SINGLE_CHANNEL,
		rg::TextureFormat::BC4,
		CHANNELS_R,
		MIN_PSNR_BC4
	);
}

TEST_CASE("TextureRoundTrip_Astc")
{
	const std::vector<u8> color = MakeColorFixture(FIXTURE_SIZE, FIXTURE_SIZE);
	CheckRoundTrip
	(
		"ASTC sRGB colour",
		color,
		rg::TextureRole::COLOR,
		rg::TextureFormat::ASTC_4X4_SRGB,
		CHANNELS_RGBA,
		MIN_PSNR_ASTC
	);

	CheckRoundTrip("ASTC linear data", color, rg::TextureRole::DATA, rg::TextureFormat::ASTC_4X4, CHANNELS_RGBA, MIN_PSNR_ASTC);

	const std::vector<u8> normal = MakeNormalFixture(FIXTURE_SIZE, FIXTURE_SIZE);
	CheckRoundTrip
	(
		"ASTC two channel",
		normal,
		rg::TextureRole::NORMAL,
		rg::TextureFormat::ASTC_4X4,
		CHANNELS_RG,
		MIN_PSNR_ASTC_TWO_CHANNEL
	);

	const std::vector<u8> single = MakeSingleChannelFixture(FIXTURE_SIZE, FIXTURE_SIZE);
	CheckRoundTrip
	(
		"ASTC one channel",
		single,
		rg::TextureRole::SINGLE_CHANNEL,
		rg::TextureFormat::ASTC_4X4,
		CHANNELS_R,
		MIN_PSNR_ASTC_ONE_CHANNEL
	);
}

TEST_CASE("TextureRoundTrip_Rgba8FallbackIsExact")
{
	const std::vector<u8> source = MakeColorFixture(FIXTURE_SIZE, FIXTURE_SIZE);
	rg::CompressedTexture texture;
	REQUIRE(rg::CompressTexture
	(
		source,
		FIXTURE_SIZE,
		FIXTURE_SIZE,
		rg::TextureRole::COLOR,
		rg::TextureFormat::RGBA8_SRGB,
		{},
		texture
	));

	std::vector<u8> decoded;
	REQUIRE(rg::DecompressLevel(texture, 0, decoded));
	CHECK(decoded == source);
	const std::vector<rg::MipImage> expected =
		rg::BuildMipChain(source.data(), FIXTURE_SIZE, FIXTURE_SIZE, rg::TextureRole::COLOR, true);

	REQUIRE(texture.m_Levels.size() == expected.size());

	for (u32 level = 0; level < static_cast<u32>(expected.size()); ++level)
	{
		REQUIRE(rg::DecompressLevel(texture, level, decoded));
		CHECK(decoded == expected[level].m_Rgba);
	}

	// Block codecs refuse sizes that are not whole blocks.
	rg::CompressedTexture refused;
	CHECK(!rg::CompressTexture(source, 30, 32, rg::TextureRole::COLOR, rg::TextureFormat::BC7, {}, refused));
}

// The input is a pointer and two sizes, so the byte count is checked: a short buffer (fewer bytes than width x height x 4) and
// sizes
// whose product overflows are both refused.
TEST_CASE("TextureCompression_RefusesInputsThatAreTooSmallOrTooLarge")
{
	const std::vector<u8> source = MakeColorFixture(FIXTURE_SIZE, FIXTURE_SIZE);
	rg::CompressedTexture texture;

	CHECK(rg::CompressTexture(source, FIXTURE_SIZE, FIXTURE_SIZE, rg::TextureRole::COLOR, rg::TextureFormat::BC7, {}, texture));

	// One pixel short, and empty.
	const std::span<const u8> oneShort(source.data(), source.size() - 4);
	const bool isOneShortCompressed =
		rg::CompressTexture(oneShort, FIXTURE_SIZE, FIXTURE_SIZE, rg::TextureRole::COLOR, rg::TextureFormat::BC7, {}, texture);

	CHECK(!isOneShortCompressed);
	CHECK(texture.m_Data.empty());
	CHECK(!rg::CompressTexture({}, FIXTURE_SIZE, FIXTURE_SIZE, rg::TextureRole::COLOR, rg::TextureFormat::RGBA8, {}, texture));

	// A size no device holds: refused before anything is allocated or read, however large the claimed buffer.
	constexpr u32 TOO_LARGE = 1u << 20;
	CHECK(!rg::CompressTexture(source, TOO_LARGE, TOO_LARGE, rg::TextureRole::COLOR, rg::TextureFormat::BC7, {}, texture));
	CHECK(texture.m_Data.empty());
	const bool isHugeCompressed =
		rg::CompressTexture(source, 0xFFFFFFFCu, 0xFFFFFFFCu, rg::TextureRole::COLOR, rg::TextureFormat::RGBA8, {}, texture);

	CHECK(!isHugeCompressed);
	CHECK(texture.m_Levels.empty());

	// A long thin image past 16384 pixels is a valid input: only the bytes and the device limit decide.
	const std::vector<u8> thin(4ull * 16385, 0x80);
	CHECK(rg::CompressTexture(thin, 16385, 1, rg::TextureRole::COLOR, rg::TextureFormat::RGBA8, {}, texture));
	CHECK(texture.m_Levels.size() == 15);
}

// The model viewer encodes at the default BALANCED quality on whatever thread count the machine has (tours, demos and captures
// load inside the frame on the editor's workers): the bytes must not depend on it.
TEST_CASE("TextureCompression_BalancedBytesDoNotDependOnTheThreadCount")
{
	const std::vector<u8> source = MakeColorFixture(PARALLEL_FIXTURE_WIDTH, PARALLEL_FIXTURE_HEIGHT);
	jobs::JobSystem oneWorker(1);
	jobs::JobSystem manyWorkers(WORKER_COUNT);

	for (const rg::TextureFormat format : { rg::TextureFormat::BC7_SRGB, rg::TextureFormat::ASTC_4X4_SRGB })
	{
		rg::CompressOptions options;
		options.m_Quality = rg::CompressionQuality::BALANCED;
		rg::CompressedTexture withoutJobs;
		REQUIRE(rg::CompressTexture
		(
			source,
			PARALLEL_FIXTURE_WIDTH,
			PARALLEL_FIXTURE_HEIGHT,
			rg::TextureRole::COLOR,
			format,
			options,
			withoutJobs
		));

		for (jobs::JobSystem* const system : { &oneWorker, &manyWorkers })
		{
			options.m_Jobs = system;
			rg::CompressedTexture withJobs;
			REQUIRE(rg::CompressTexture
			(
				source,
				PARALLEL_FIXTURE_WIDTH,
				PARALLEL_FIXTURE_HEIGHT,
				rg::TextureRole::COLOR,
				format,
				options,
				withJobs
			));

			CHECK(!withoutJobs.m_Data.empty());
			CHECK(withJobs.m_Data == withoutJobs.m_Data);
			CHECK(withJobs.m_Levels.size() == withoutJobs.m_Levels.size());
		}
	}
}

TEST_CASE("TextureCompression_ParallelEqualsSerial")
{
	const std::vector<u8> source = MakeColorFixture(PARALLEL_FIXTURE_WIDTH, PARALLEL_FIXTURE_HEIGHT);

	jobs::JobSystem jobSystem(WORKER_COUNT);

	for (const rg::TextureFormat format : { rg::TextureFormat::BC7_SRGB, rg::TextureFormat::ASTC_4X4_SRGB })
	{
		rg::CompressOptions serialOptions;
		serialOptions.m_Quality = rg::CompressionQuality::FAST;
		rg::CompressOptions parallelOptions = serialOptions;
		parallelOptions.m_Jobs = &jobSystem;
		rg::CompressedTexture serial;
		rg::CompressedTexture parallel;
		REQUIRE(rg::CompressTexture
		(
			source,
			PARALLEL_FIXTURE_WIDTH,
			PARALLEL_FIXTURE_HEIGHT,
			rg::TextureRole::COLOR,
			format,
			serialOptions,
			serial
		));

		REQUIRE(rg::CompressTexture
		(
			source,
			PARALLEL_FIXTURE_WIDTH,
			PARALLEL_FIXTURE_HEIGHT,
			rg::TextureRole::COLOR,
			format,
			parallelOptions,
			parallel
		));

		CHECK(serial.m_Data == parallel.m_Data);
	}
}

TEST_CASE("TextureCache_SerializeParseRoundTrip")
{
	const std::vector<u8> source = MakeNormalFixture(FIXTURE_SIZE, FIXTURE_SIZE);
	rg::CompressedTexture texture;
	const rg::TextureFormat format = rg::TextureFormat::BC5;
	rg::CompressOptions options;
	options.m_Quality = rg::CompressionQuality::FAST;
	REQUIRE(rg::CompressTexture(source, FIXTURE_SIZE, FIXTURE_SIZE, rg::TextureRole::NORMAL, format, options, texture));

	const u64 key =
		rg::MakeTextureCacheKey(source.data(), FIXTURE_SIZE, FIXTURE_SIZE, rg::TextureRole::NORMAL, format, options.m_Quality);

	const std::vector<u8> bytes = rg::SerializeCompressedTexture(texture, key);
	rg::CompressedTexture parsed;
	u64 parsedKey = 0;
	REQUIRE(rg::ParseCompressedTexture(bytes.data(), bytes.size(), parsed, parsedKey));
	CHECK(parsedKey == key);
	CHECK(parsed.m_Data == texture.m_Data);
	CHECK(parsed.m_Levels.size() == texture.m_Levels.size());
	CHECK(parsed.m_Format == rg::TextureFormat::BC5);
	CHECK(parsed.m_Role == rg::TextureRole::NORMAL);
	CHECK((parsed.m_Width == FIXTURE_SIZE && parsed.m_Height == FIXTURE_SIZE));
	// Each input contributes to the key.
	std::vector<u8> changedSource = source;
	changedSource[0] ^= 1u;
	CHECK
	(
		key !=
		rg::MakeTextureCacheKey
		(
			changedSource.data(),
			FIXTURE_SIZE,
			FIXTURE_SIZE,
			rg::TextureRole::NORMAL,
			format,
			options.m_Quality
		)
	);

	CHECK
	(
		key !=
		rg::MakeTextureCacheKey
		(
			source.data(),
			FIXTURE_SIZE / 2,
			FIXTURE_SIZE * 2,
			rg::TextureRole::NORMAL,
			format,
			options.m_Quality
		)
	);

	CHECK
	(
		key !=
		rg::MakeTextureCacheKey
		(
			source.data(),
			FIXTURE_SIZE,
			FIXTURE_SIZE,
			rg::TextureRole::NORMAL,
			rg::TextureFormat::BC7_SRGB,
			options.m_Quality
		)
	);

	CHECK
	(
		key !=
		rg::MakeTextureCacheKey(source.data(), FIXTURE_SIZE, FIXTURE_SIZE, rg::TextureRole::DATA, format, options.m_Quality)
	);

	CHECK
	(
		key !=
		rg::MakeTextureCacheKey
		(
			source.data(),
			FIXTURE_SIZE,
			FIXTURE_SIZE,
			rg::TextureRole::NORMAL,
			format,
			rg::CompressionQuality::HIGH
		)
	);
}

TEST_CASE("TextureCache_KeyDependsOnEncoderRevision")
{
	const std::vector<u8> source = MakeColorFixture(FIXTURE_SIZE, FIXTURE_SIZE);
	const rg::TextureRole role = rg::TextureRole::COLOR;
	const rg::TextureFormat format = rg::TextureFormat::BC7_SRGB;
	const rg::CompressionQuality quality = rg::CompressionQuality::FAST;
	const u32 revision = rg::TEXTURE_ENCODER_REVISION;

	const u64 key = rg::MakeTextureCacheKey(source.data(), FIXTURE_SIZE, FIXTURE_SIZE, role, format, quality, revision);
	const u64 sameKey = rg::MakeTextureCacheKey(source.data(), FIXTURE_SIZE, FIXTURE_SIZE, role, format, quality, revision);
	const u64 nextKey = rg::MakeTextureCacheKey(source.data(), FIXTURE_SIZE, FIXTURE_SIZE, role, format, quality, revision + 1);
	CHECK(key == sameKey);
	CHECK(key != nextKey);

	// The overload without a revision uses the current one.
	CHECK(key == rg::MakeTextureCacheKey(source.data(), FIXTURE_SIZE, FIXTURE_SIZE, role, format, quality));
}

// The mip chains are made by the shared texel filter (alpha-weighted colour, renormalised normals) before the encoder runs,
// and the cache stores them: a cache written with an older filter must not be found again, so the version is above the last one
// written with the old filter.
TEST_CASE("TextureCache_VersionCoversTheMipFilter")
{
	constexpr u32 VERSION_WITH_THE_OLD_MIP_FILTER = 6;
	CHECK(rg::TEXTURE_CACHE_VERSION > VERSION_WITH_THE_OLD_MIP_FILTER);
}

TEST_CASE("TextureCache_RejectsDamagedFiles")
{
	const std::vector<u8> source = MakeColorFixture(FIXTURE_SIZE, FIXTURE_SIZE);
	rg::CompressedTexture texture;
	rg::CompressOptions options;
	options.m_Quality = rg::CompressionQuality::FAST;
	REQUIRE(rg::CompressTexture
	(
		source,
		FIXTURE_SIZE,
		FIXTURE_SIZE,
		rg::TextureRole::COLOR,
		rg::TextureFormat::BC7_SRGB,
		options,
		texture
	));

	const std::vector<u8> good = rg::SerializeCompressedTexture(texture, 7);
	rg::CompressedTexture parsed;
	u64 key = 0;
	CHECK(rg::ParseCompressedTexture(good.data(), good.size(), parsed, key));
	CHECK(!rg::ParseCompressedTexture(good.data(), good.size() - 1, parsed, key)); // truncated
	// identifier only
	CHECK(!rg::ParseCompressedTexture(good.data(), KTX2_IDENTIFIER_BYTES, parsed, key));

	std::vector<u8> badMagic = good;
	badMagic[1] = 'X';
	CHECK(!rg::ParseCompressedTexture(badMagic.data(), badMagic.size(), parsed, key));
	std::vector<u8> badFormat = good;
	badFormat[KTX2_IDENTIFIER_BYTES] = 0; // vkFormat 0 is not a format PrismLab writes
	badFormat[KTX2_IDENTIFIER_BYTES + 1] = 0;
	CHECK(!rg::ParseCompressedTexture(badFormat.data(), badFormat.size(), parsed, key));

	// A valid header over damaged geometry or level data is refused too (KTX 2.0 header after the identifier: vkFormat,
	// typeSize, pixelWidth, pixelHeight, pixelDepth, layerCount, faceCount, levelCount; the level index starts at byte 80).
	const auto withWord = [&good](u32 offset, u32 value)
	{
		std::vector<u8> damaged = good;

		for (u32 i = 0; i < KTX2_WORD_BYTES; ++i)
		{
			damaged[offset + i] = static_cast<u8>(value >> (8 * i));
		}

		return damaged;
	};

	const std::vector<u8> zeroLevels = withWord(KTX2_LEVEL_COUNT_OFFSET, 0);
	CHECK(!rg::ParseCompressedTexture(zeroLevels.data(), zeroLevels.size(), parsed, key));
	// libktx shifts by the level count: a sanitizer run stops on the shift
	const std::vector<u8> hugeLevelCount = withWord(KTX2_LEVEL_COUNT_OFFSET, HUGE_DIMENSION);
	CHECK(!rg::ParseCompressedTexture(hugeLevelCount.data(), hugeLevelCount.size(), parsed, key));
	// the high word of level 0's size: libktx allocates it, and a sanitizer run stops on the allocation
	const std::vector<u8> hugeLevel = withWord(KTX2_LEVEL_INDEX_OFFSET + 3 * KTX2_WORD_BYTES, HUGE_DIMENSION);
	CHECK(!rg::ParseCompressedTexture(hugeLevel.data(), hugeLevel.size(), parsed, key));
	// level 0 before the last level: the size libktx allocates wraps around
	const std::vector<u8> levelInFront = withWord(KTX2_LEVEL_INDEX_OFFSET, 0);
	CHECK(!rg::ParseCompressedTexture(levelInFront.data(), levelInFront.size(), parsed, key));
	// A block of the format descriptor that ends early: libktx reads the rest as a block of size zero and never ends.
	// The descriptor follows the level index; the third word holds the version and, in its high half, the size.
	const u32 descriptor = KTX2_LEVEL_INDEX_OFFSET + static_cast<u32>(texture.m_Levels.size()) * KTX2_LEVEL_ENTRY_BYTES;
	const std::vector<u8> shortBlock = withWord(descriptor + 2 * KTX2_WORD_BYTES, (24u << 16) | 2u);
	CHECK(good[descriptor + 10] == 40); // the one block of a BC7 file: 24 bytes and one sample of 16
	CHECK(!rg::ParseCompressedTexture(shortBlock.data(), shortBlock.size(), parsed, key));
	// a damaged bit count of its sample, by which libktx shifts
	const std::vector<u8> damagedSample = withWord(descriptor + 7 * KTX2_WORD_BYTES, HUGE_DIMENSION);
	CHECK(!rg::ParseCompressedTexture(damagedSample.data(), damagedSample.size(), parsed, key));
	// The same block, and a header that names a whole descriptor elsewhere: libktx still reads the one behind the index.
	std::vector<u8> movedDescriptor = shortBlock;
	const u32 copyOffset = static_cast<u32>(movedDescriptor.size());
	const u32 descriptorSize = good[descriptor]; // its own first word, below 256
	movedDescriptor.insert(movedDescriptor.end(), good.begin() + descriptor, good.begin() + descriptor + descriptorSize);

	for (u32 i = 0; i < KTX2_WORD_BYTES; ++i)
	{
		movedDescriptor[KTX2_DESCRIPTOR_OFFSET + i] = static_cast<u8>(copyOffset >> (8 * i));
	}

	CHECK(!rg::ParseCompressedTexture(movedDescriptor.data(), movedDescriptor.size(), parsed, key));
	// zlib: the cache never compresses its files a second time
	const std::vector<u8> compressedTwice = withWord(KTX2_LEVEL_COUNT_OFFSET + KTX2_WORD_BYTES, 3);
	CHECK(!rg::ParseCompressedTexture(compressedTwice.data(), compressedTwice.size(), parsed, key));
	const std::vector<u8> hugeWidth = withWord(KTX2_PIXEL_WIDTH_OFFSET, HUGE_DIMENSION);
	CHECK(!rg::ParseCompressedTexture(hugeWidth.data(), hugeWidth.size(), parsed, key));
	const std::vector<u8> zeroWidth = withWord(KTX2_PIXEL_WIDTH_OFFSET, 0);
	CHECK(!rg::ParseCompressedTexture(zeroWidth.data(), zeroWidth.size(), parsed, key));
	// low word of level 0's byteOffset
	const std::vector<u8> levelOutsideFile = withWord(KTX2_LEVEL_INDEX_OFFSET, HUGE_DIMENSION);
	CHECK(!rg::ParseCompressedTexture(levelOutsideFile.data(), levelOutsideFile.size(), parsed, key));
}

// KTX2 has no checksum and the key hashes the source pixels, so the file has to check its own blocks: one that changed on
// disk must be a miss, or the cache hands out wrong pixels for good.
TEST_CASE("TextureCache_DamagedBlocksAreAMiss")
{
	const std::vector<u8> source = MakeColorFixture(FIXTURE_SIZE, FIXTURE_SIZE);
	rg::CompressedTexture texture;
	rg::CompressOptions options;
	options.m_Quality = rg::CompressionQuality::FAST;
	REQUIRE(rg::CompressTexture
	(
		source,
		FIXTURE_SIZE,
		FIXTURE_SIZE,
		rg::TextureRole::COLOR,
		rg::TextureFormat::BC7_SRGB,
		options,
		texture
	));

#ifdef _WIN32
	const int processId = _getpid();
#else
	const int processId = getpid();
#endif
	const std::filesystem::path file = std::filesystem::temp_directory_path() /
		("prismlab_texture_cache_damaged_" + std::to_string(processId) + "_" +
		 std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + ".ktx2");

	const std::string path = file.string();
	rg::CompressedTexture parsed;
	REQUIRE(rg::WriteTextureCacheFile(path, texture, 7));
	CHECK(rg::ReadTextureCacheFile(path, 7, parsed));

	std::vector<u8> damaged = rg::SerializeCompressedTexture(texture, 7);
	damaged.back() ^= 1u; // the last byte of the file is a block byte: level 0 is stored last
	REQUIRE
	(
		platform::WriteFileAtomically(path.c_str(), damaged, platform::FailedReplaceOp::REMOVE_TEMPORARY) ==
		platform::PlatformStatus::OK
	);

	CHECK(!rg::ReadTextureCacheFile(path, 7, parsed));
	CHECK(parsed.m_Data.empty());

	std::error_code ignored;
	std::filesystem::remove(file, ignored);
}

TEST_CASE("TextureCache_FailedReadsAndCompressionClearTheOutput")
{
	rg::CompressedTexture texture;
	texture.m_Data.push_back(1);
	u64 key = 0;
	const u8 invalid[] = { 1 };
	CHECK(!rg::ParseCompressedTexture(invalid, sizeof invalid, texture, key));
	CHECK(texture.m_Data.empty());
	CHECK(texture.m_Levels.empty());

	texture.m_Data.push_back(1);
	CHECK(!rg::ReadTextureCacheFile("", 0, texture));
	CHECK(texture.m_Data.empty());
	CHECK(texture.m_Levels.empty());

	texture.m_Data.push_back(1);
	bool wasCached = true;
	CHECK(!rg::LoadOrCompressTexture("", {}, 0, 0, rg::TextureRole::COLOR, rg::TextureFormat::RGBA8, {}, texture, &wasCached));

	CHECK(!wasCached);
	CHECK(texture.m_Data.empty());
	CHECK(texture.m_Levels.empty());
}

TEST_CASE("TextureCache_LoadOrCompressUsesTheFile")
{
#ifdef _WIN32
	const int processId = _getpid();
#else
	const int processId = getpid();
#endif
	const std::filesystem::path directory = std::filesystem::temp_directory_path() /
		("prismlab_texture_cache_test_" + std::to_string(processId) + "_" +
		 std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));

	std::error_code ignored;
	const bool directoryCreated = std::filesystem::create_directories(directory, ignored);
	CHECK(directoryCreated);
	const std::vector<u8> source = MakeColorFixture(FIXTURE_SIZE, FIXTURE_SIZE);
	const rg::TextureFormat format = rg::TextureFormat::BC7_SRGB;
	rg::CompressOptions options;
	options.m_Quality = rg::CompressionQuality::FAST;
	rg::CompressedTexture first;
	rg::CompressedTexture second;
	bool firstWasCached = true;
	bool secondWasCached = false;
	const std::string directoryText = directory.string();
	CHECK(rg::LoadOrCompressTexture
	(
		directoryText,
		source,
		FIXTURE_SIZE,
		FIXTURE_SIZE,
		rg::TextureRole::COLOR,
		format,
		options,
		first,
		&firstWasCached
	));

	CHECK(rg::LoadOrCompressTexture
	(
		directoryText,
		source,
		FIXTURE_SIZE,
		FIXTURE_SIZE,
		rg::TextureRole::COLOR,
		format,
		options,
		second,
		&secondWasCached
	));

	CHECK(!firstWasCached);
	CHECK(secondWasCached);
	CHECK(first.m_Data == second.m_Data);
	// The RGBA8 fallback is never written to the cache.
	rg::CompressedTexture fallback;
	bool fallbackWasCached = true;
	CHECK(rg::LoadOrCompressTexture
	(
		directoryText,
		source,
		FIXTURE_SIZE,
		FIXTURE_SIZE,
		rg::TextureRole::COLOR,
		rg::TextureFormat::RGBA8_SRGB,
		options,
		fallback,
		&fallbackWasCached
	));

	CHECK(!fallbackWasCached);
	size_t files = 0;

	for (const auto& entry : std::filesystem::directory_iterator(directory, ignored))
	{
		MARK_UNUSED(entry);
		++files;
	}

	CHECK(files == 1);
	std::filesystem::remove_all(directory, ignored);
}

TEST_CASE("a canceled compression gives nothing, not even the uncompressed chain")
{
	render::ModelImage image;
	image.m_Width = 8;
	image.m_Height = 8;
	image.m_Rgba.assign(8 * 8 * 4, 127);
	const std::atomic<bool> isCanceled{ true };
	const render::TextureCodecSupport support =
	{
		.m_HasBC7 = true,
		.m_HasBC5 = true,
		.m_HasBC4 = true,
	};

	const render::PreparedModelImage prepared =
		render::PrepareModelImage("", image, render::TextureRole{}, support, { .m_Cancel = &isCanceled });

	CHECK(prepared.m_Compressed.m_Levels.empty());
	CHECK(prepared.m_MipChain.m_Levels.empty());
}

TEST_CASE("DecompressLevel_RejectsOverflowingLevelBounds")
{
	rg::CompressedTexture texture;
	texture.m_Format = rg::TextureFormat::RGBA8;
	texture.m_Role = rg::TextureRole::COLOR;
	texture.m_Width = 4;
	texture.m_Height = 4;
	texture.m_Data.assign(64, 0xAA);

	rg::CompressedLevel wrappedOffset;
	wrappedOffset.m_Width = 4;
	wrappedOffset.m_Height = 4;
	wrappedOffset.m_Offset = static_cast<size_t>(-16);
	wrappedOffset.m_Size = 64; // offset + size wraps to 48 <= 64 if unchecked
	texture.m_Levels.push_back(wrappedOffset);

	std::vector<u8> rgba;
	CHECK(!rg::DecompressLevel(texture, 0, rgba));

	texture.m_Levels[0].m_Offset = 0;
	texture.m_Levels[0].m_Width = 0;
	texture.m_Levels[0].m_Height = 4;
	texture.m_Levels[0].m_Size = 0;
	CHECK(!rg::DecompressLevel(texture, 0, rgba));

	texture.m_Levels[0].m_Width = 4;
	texture.m_Levels[0].m_Height = 4;
	texture.m_Levels[0].m_Size = 32; // smaller than 4*4*4
	CHECK(!rg::DecompressLevel(texture, 0, rgba));
}

TEST_CASE("KTX2TwoByteBlocksUseFourByteAlignment")
{
	// VK_FORMAT_R8G8_UNORM has two bytes per texel; the smallest level precedes the base level.
	constexpr u32 FORMAT_R8G8_UNORM = 16;
	constexpr u32 HEADER_BYTES = 80;
	constexpr u32 LEVEL_ENTRY_BYTES = 24;
	constexpr u64 ALIGNMENT = 4;
	const u8 base[8] = {};
	const u8 small[2] = {};
	const std::vector<rg::KTX2Level> levels =
	{
		{ .m_Data = base, .m_Size = sizeof base },
		{ .m_Data = small, .m_Size = sizeof small },
	};

	std::vector<u8> bytes;
	REQUIRE(rg::WriteKTX2(FORMAT_R8G8_UNORM, 2, 2, levels, 2, {}, bytes));
	const auto offsetAt = [&bytes](size_t at)
	{
		u64 value = 0;

		for (u32 byte = 0; byte < sizeof value; ++byte)
		{
			value |= static_cast<u64>(bytes[at + byte]) << (byte * 8);
		}

		return value;
	};

	const u64 baseOffset = offsetAt(HEADER_BYTES);
	const u64 smallOffset = offsetAt(HEADER_BYTES + LEVEL_ENTRY_BYTES);
	CHECK(baseOffset == (smallOffset + sizeof small + ALIGNMENT - 1) / ALIGNMENT * ALIGNMENT);
}

// An ImageTexture node shows the colour of a texel whatever its alpha is: transparent black beside opaque green is dark green.
TEST_CASE("the mip levels of a graph image keep the colour of transparent texels")
{
	rg::ModelImage image =
	{
		.m_Width = 2,
		.m_Height = 1,
		.m_IsSrgb = true,
	};

	image.m_Rgba = { 0, 0, 0, 0, 0, 255, 0, 255 };
	const rg::PreparedModelImage prepared = rg::PrepareGraphImage(image, {});
	REQUIRE(prepared.m_MipChain.m_Levels.size() == 2);
	const std::vector<u8>& smallest = prepared.m_MipChain.m_Levels[1];
	REQUIRE(smallest.size() == 4);
	CHECK(smallest[0] == 0);
	CHECK(static_cast<int>(smallest[1]) == doctest::Approx(188).epsilon(0.01)); // half of the light, sRGB encoded
	CHECK(smallest[2] == 0);
}
