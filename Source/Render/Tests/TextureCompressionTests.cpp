// Source/Render/Tests/TextureCompressionTests.cpp
// Host-free tests of texture compression: the format choice per capability set, block sizes, model image roles, mip chains,
// round-trip quality per codec (PSNR thresholds on synthetic fixtures), parallel = serial output, and the cache file.
// Thresholds are deliberately loose (about 6 dB under what the encoders reach on these smooth fixtures); the verification
// build prints the measured values (PRISMLAB_TEXTURE_TEST_VERBOSE=1) so they can be tightened.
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

#include "Jobs/JobSystem.h"
#include "Render/TextureCache.h"
#include "Render/TextureCompression.h"

using namespace render;

namespace
{
	constexpr u32 FIXTURE_SIZE = 64;
	constexpr u32 PARALLEL_FIXTURE_WIDTH = 128;
	constexpr u32 PARALLEL_FIXTURE_HEIGHT = 256; // 64 block rows: two chunks of BLOCK_ROWS_PER_JOB
	constexpr u32 WORKER_COUNT = 3;
	constexpr u32 KTX2_IDENTIFIER_BYTES = 12; // the file identifier; the u32 vkFormat follows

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

	constexpr TextureCodecSupport DESKTOP =
	{
		.m_HasBC7 = true,
		.m_HasBC5 = true,
		.m_HasBC4 = true,
		.m_Astc4x4 = false,
	};
	constexpr TextureCodecSupport MOBILE =
	{
		.m_HasBC7 = false,
		.m_HasBC5 = false,
		.m_HasBC4 = false,
		.m_Astc4x4 = true,
	};
	constexpr TextureCodecSupport BOTH =
	{
		.m_HasBC7 = true,
		.m_HasBC5 = true,
		.m_HasBC4 = true,
		.m_Astc4x4 = true,
	};
	constexpr TextureCodecSupport NO_CODECS = {};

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
	TextureFormat LinearFormat(TextureFormat format)
	{
		switch (format)
		{
		case TextureFormat::RGBA8_SRGB: return TextureFormat::RGBA8;
		case TextureFormat::BC7_SRGB: return TextureFormat::BC7;
		case TextureFormat::ASTC_4X4_SRGB: return TextureFormat::ASTC_4X4;
		default: return format;
		}
	}

	// Compresses, then checks sizes of every level and the PSNR of level 0 over `channels`.
	void CheckRoundTrip(
		const char* name,
		const std::vector<u8>& source,
		TextureRole role,
		TextureFormat format,
		u32 channels,
		f64 minimumPsnr
	)
	{
		CompressedTexture texture;
		REQUIRE
		(
			CompressTexture(source.data(), FIXTURE_SIZE, FIXTURE_SIZE, role, format, {}, texture)
		);

		CHECK(texture.m_Levels.size() == FullMipCount(FIXTURE_SIZE, FIXTURE_SIZE));
		u64 total = 0;

		for (const CompressedLevel& level : texture.m_Levels)
		{
			CHECK(level.m_Size == TextureLevelBytes(format, level.m_Width, level.m_Height));
			CHECK(level.m_Offset == total);
			total += level.m_Size;
		}

		CHECK(total == texture.m_Data.size());
		std::vector<u8> decoded;
		REQUIRE(DecompressLevel(texture, 0, decoded));
		REQUIRE(decoded.size() == source.size());
		const f64 psnr =
			PeakSignalToNoise(source.data(), decoded.data(), FIXTURE_SIZE * FIXTURE_SIZE, channels);

		ReportMeasured(name, psnr);
		CHECK_MESSAGE(psnr >= minimumPsnr, name);
		// The smallest level (a single block) decodes without error too.
		std::vector<u8> smallest;
		CHECK(DecompressLevel(texture, static_cast<u32>(texture.m_Levels.size()) - 1, smallest));
	}
} // namespace

TEST_CASE("TextureFormat_DesktopPrefersBlockCodecs")
{
	const u32 size = 256;
	CHECK
	(
		LinearFormat(ChooseTextureFormat(DESKTOP, TextureRole::COLOR, true, size, size)) ==
		TextureFormat::BC7
	);

	CHECK(IsSRGBFormat(ChooseTextureFormat(DESKTOP, TextureRole::COLOR, true, size, size)));
	CHECK
	(
		LinearFormat(ChooseTextureFormat(DESKTOP, TextureRole::DATA, false, size, size)) ==
		TextureFormat::BC7
	);

	CHECK(!IsSRGBFormat(ChooseTextureFormat(DESKTOP, TextureRole::DATA, false, size, size)));
	CHECK
	(
		LinearFormat(ChooseTextureFormat(DESKTOP, TextureRole::NORMAL, false, size, size)) ==
		TextureFormat::BC5
	);

	CHECK
	(
		LinearFormat(ChooseTextureFormat(DESKTOP, TextureRole::SINGLE_CHANNEL, false, size, size)
		) == TextureFormat::BC4
	);
}

TEST_CASE("TextureFormat_MobileUsesAstc")
{
	const u32 size = 256;

	for (const TextureRole role : { TextureRole::COLOR,
									TextureRole::DATA,
									TextureRole::NORMAL,
									TextureRole::SINGLE_CHANNEL })
	{
		CHECK
		(
			LinearFormat(ChooseTextureFormat(MOBILE, role, role == TextureRole::COLOR, size, size)
			) == TextureFormat::ASTC_4X4
		);
	}

	CHECK(IsSRGBFormat(ChooseTextureFormat(MOBILE, TextureRole::COLOR, true, size, size)));
}

TEST_CASE("TextureFormat_BlockCodecsWinWhenBothExist")
{
	const u32 size = 128;
	CHECK
	(
		LinearFormat(ChooseTextureFormat(BOTH, TextureRole::COLOR, true, size, size)) ==
		TextureFormat::BC7
	);

	CHECK
	(
		LinearFormat(ChooseTextureFormat(BOTH, TextureRole::NORMAL, false, size, size)) ==
		TextureFormat::BC5
	);
}

TEST_CASE("TextureFormat_FallsBackWhenUnsupportedOrUnaligned")
{
	// Nothing supported: RGBA8, sRGB kept for colour.
	const TextureFormat none = ChooseTextureFormat(NO_CODECS, TextureRole::COLOR, true, 256, 256);
	CHECK(LinearFormat(none) == TextureFormat::RGBA8);
	CHECK(IsSRGBFormat(none));
	// Sizes that are not whole blocks stay uncompressed on every device.
	CHECK
	(
		LinearFormat(ChooseTextureFormat(BOTH, TextureRole::COLOR, true, 30, 32)) ==
		TextureFormat::RGBA8
	);

	CHECK
	(
		LinearFormat(ChooseTextureFormat(BOTH, TextureRole::COLOR, true, 32, 30)) ==
		TextureFormat::RGBA8
	);

	CHECK
	(
		LinearFormat(ChooseTextureFormat(BOTH, TextureRole::NORMAL, false, 2, 2)) ==
		TextureFormat::RGBA8
	);

	// Only BC5 present (no BC7): colour goes uncompressed, normals still compress.
	const TextureCodecSupport bc5Only = { .m_HasBC5 = true };
	CHECK
	(
		LinearFormat(ChooseTextureFormat(bc5Only, TextureRole::COLOR, true, 64, 64)) ==
		TextureFormat::RGBA8
	);

	CHECK
	(
		LinearFormat(ChooseTextureFormat(bc5Only, TextureRole::NORMAL, false, 64, 64)) ==
		TextureFormat::BC5
	);

	// A device without BC5 / BC4 but with BC7 compresses normals and single channels as BC7.
	const TextureCodecSupport bc7Only = { .m_HasBC7 = true };
	CHECK
	(
		LinearFormat(ChooseTextureFormat(bc7Only, TextureRole::NORMAL, false, 64, 64)) ==
		TextureFormat::BC7
	);

	CHECK
	(
		LinearFormat(ChooseTextureFormat(bc7Only, TextureRole::SINGLE_CHANNEL, false, 64, 64)) ==
		TextureFormat::BC7
	);

	// sRGB is only for colour: a normal map flagged sRGB by mistake is linear.
	CHECK(!IsSRGBFormat(ChooseTextureFormat(DESKTOP, TextureRole::NORMAL, true, 64, 64)));
}

TEST_CASE("TextureSizes_BlocksAndMips")
{
	CHECK(TextureLevelBytes(TextureFormat::BC7, 8, 8) == 64);
	CHECK(TextureLevelBytes(TextureFormat::BC5, 8, 8) == 64);
	CHECK(TextureLevelBytes(TextureFormat::ASTC_4X4, 8, 8) == 64);
	CHECK(TextureLevelBytes(TextureFormat::BC4, 8, 8) == 32);
	CHECK(TextureLevelBytes(TextureFormat::RGBA8, 8, 8) == 256);
	// a partial block still takes a whole one
	CHECK(TextureLevelBytes(TextureFormat::BC7, 1, 1) == 16);

	CHECK(TextureLevelBytes(TextureFormat::BC4, 5, 2) == 16);
	CHECK(FullMipCount(1, 1) == 1);
	CHECK(FullMipCount(256, 64) == 9);
	CHECK(FullMipCount(5, 3) == 3);
	CHECK(CanBlockCompress(4, 4));
	CHECK(!CanBlockCompress(2, 8));
	CHECK(!CanBlockCompress(6, 8));
}

TEST_CASE("TextureRoles_FollowMaterialUse")
{
	ModelAsset model;
	model.m_Images.resize(5);
	model.m_Images[0].m_IsSrgb = true; // base colour
	model.m_Images[2].m_IsSrgb = true; // wrongly flagged but only used as a normal map
	ModelMaterial first;
	first.m_BaseColorTexture.m_Image = 0;
	first.m_NormalTexture.m_Image = 2;
	first.m_OcclusionTexture.m_Image = 3;
	first.m_MetallicRoughnessTexture.m_Image = 1;
	ModelMaterial second;
	second.m_NormalTexture.m_Image = 4;
	second.m_OcclusionTexture.m_Image = 1; // image 1 is shared: metallic-roughness and occlusion
	second.m_BaseColorTexture.m_Image = 0;
	model.m_Materials = { first, second };
	const std::vector<TextureRole> roles = ClassifyModelImages(model);
	REQUIRE(roles.size() == 5);
	CHECK(roles[0] == TextureRole::COLOR);
	CHECK(roles[1] == TextureRole::DATA); // shared between two kinds of slot
	CHECK(roles[2] == TextureRole::NORMAL);
	CHECK(roles[3] == TextureRole::SINGLE_CHANNEL);
	CHECK(roles[4] == TextureRole::NORMAL);
}

TEST_CASE("TextureMips_OnlyAnImageThatStaysRgba8GetsAnRgba8Chain")
{
	ModelImage blocks;
	blocks.m_Width = 8;
	blocks.m_Height = 8;
	blocks.m_Rgba.assign(8 * 8 * 4, 128);
	ModelImage oddSize = blocks;
	oddSize.m_Width = 6; // not a whole number of blocks
	oddSize.m_Rgba.assign(6 * 8 * 4, 128);
	ModelImage undecoded = blocks;
	undecoded.m_Rgba.clear(); // did not decode: nothing to upload
	const CompressOptions options = { .m_Quality = CompressionQuality::FAST };
	const std::string noCache;

	// Every codec present: compressed levels and no RGBA8 chain at all.
	const PreparedModelImage compressed =
		PrepareModelImage(noCache, blocks, TextureRole::COLOR, DESKTOP, options);

	CHECK(compressed.m_Compressed.m_Levels.size() == FullMipCount(8, 8));
	CHECK(compressed.m_MipChain.m_Levels.empty());

	// An image that cannot be block compressed: the chain, the same pixels as BuildImageMipChain gives.
	const PreparedModelImage odd =
		PrepareModelImage(noCache, oddSize, TextureRole::DATA, DESKTOP, options);

	CHECK(odd.m_Compressed.m_Levels.empty());
	CHECK(odd.m_MipChain.m_Levels.size() == FullMipCount(6, 8));
	CHECK(odd.m_MipChain.m_Levels == BuildImageMipChain(oddSize).m_Levels);

	// Compression off or no codec: the chain.
	const PreparedModelImage off =
		PrepareModelImage(noCache, blocks, TextureRole::COLOR, NO_CODECS, options);

	CHECK(off.m_Compressed.m_Levels.empty());
	CHECK(off.m_MipChain.m_Levels == BuildImageMipChain(blocks).m_Levels);

	// A codec for one role only: the other roles stay RGBA8.
	const TextureCodecSupport bc5Only = { .m_HasBC5 = true };
	const PreparedModelImage normal =
		PrepareModelImage(noCache, blocks, TextureRole::NORMAL, bc5Only, options);

	CHECK((!normal.m_Compressed.m_Levels.empty() && normal.m_MipChain.m_Levels.empty()));
	const PreparedModelImage data =
		PrepareModelImage(noCache, blocks, TextureRole::DATA, bc5Only, options);

	CHECK((data.m_Compressed.m_Levels.empty() && !data.m_MipChain.m_Levels.empty()));

	const PreparedModelImage nothing =
		PrepareModelImage(noCache, undecoded, TextureRole::DATA, DESKTOP, options);

	CHECK((nothing.m_Compressed.m_Levels.empty() && nothing.m_MipChain.m_Levels.empty()));
}

TEST_CASE("TextureMips_BothChainsAgreeOnSrgbColour")
{
	// The uncompressed upload and the compressor's input must hold the same levels. Sides that are powers of two and uneven
	// values, so that every level mixes different colours.
	ModelImage image;
	image.m_Width = 16;
	image.m_Height = 8;
	image.m_IsSrgb = true;
	image.m_Rgba.resize(static_cast<size_t>(image.m_Width) * image.m_Height * 4);

	for (size_t i = 0; i < image.m_Rgba.size(); ++i)
	{
		image.m_Rgba[i] = static_cast<u8>(i * 37 + i / 11);
	}

	const ImageMipChain uncompressed = BuildImageMipChain(image);
	const std::vector<MipImage> compressorInput =
		BuildMipChain(image.m_Rgba.data(), image.m_Width, image.m_Height, TextureRole::COLOR, true);

	REQUIRE(uncompressed.m_Levels.size() == compressorInput.size());

	for (size_t level = 0; level < compressorInput.size(); ++level)
	{
		REQUIRE(uncompressed.m_Levels[level].size() == compressorInput[level].m_Rgba.size());
		// colour channels only: the two paths round a half-way alpha mean on their own
		u32 differentColorCount = 0;

		for (size_t i = 0; i < uncompressed.m_Levels[level].size(); ++i)
		{
			differentColorCount +=
				(i % 4 != 3 && uncompressed.m_Levels[level][i] != compressorInput[level].m_Rgba[i])
				? 1u
				: 0u;
		}

		CHECK(differentColorCount == 0);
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

	const std::vector<MipImage> chain = BuildMipChain(flat.data(), 8, 8, TextureRole::COLOR, true);
	REQUIRE(chain.size() == 4);
	CHECK((chain[1].m_Width == 4 && chain[3].m_Width == 1 && chain[3].m_Height == 1));

	for (const MipImage& mip : chain)
	{
		CHECK(std::abs(static_cast<int>(mip.m_Rgba[0]) - 200) <= 1);
		CHECK(std::abs(static_cast<int>(mip.m_Rgba[1]) - 100) <= 1);
		CHECK(std::abs(static_cast<int>(mip.m_Rgba[2]) - 30) <= 1);
	}

	// sRGB averaging happens in linear light: black and white average to 0.5 linear = about 188 encoded, not 128.
	std::vector<u8> pattern =
	{
		0, 0, 0, 255, 255, 255, 255, 255, 255, 255, 255, 255, 0, 0, 0, 255,
	};

	const std::vector<MipImage> checker =
		BuildMipChain(pattern.data(), 2, 2, TextureRole::COLOR, true);

	REQUIRE(checker.size() == 2);
	CHECK(std::abs(static_cast<int>(checker[1].m_Rgba[0]) - 188) <= 2);
	// Linear data is a plain average.
	const std::vector<MipImage> linear =
		BuildMipChain(pattern.data(), 2, 2, TextureRole::DATA, false);

	CHECK(std::abs(static_cast<int>(linear[1].m_Rgba[0]) - 128) <= 1);
	// Normals are renormalised: the average of two opposite tilts is still a unit vector pointing up.
	const std::vector<u8> tilts =
	{ 255, 128, 255, 255, 0, 128, 255, 255,
									255, 128, 255, 255, 0, 128, 255, 255 };

	const std::vector<MipImage> normals =
		BuildMipChain(tilts.data(), 2, 2, TextureRole::NORMAL, false);

	CHECK(std::abs(static_cast<int>(normals[1].m_Rgba[0]) - 128) <= 1);
	CHECK(std::abs(static_cast<int>(normals[1].m_Rgba[2]) - 255) <= 1);
}

TEST_CASE("TextureMips_OddSizesKeepTheLastRowAndColumn")
{
	// 5 x 3, black but for the far corner: halved to 2 x 1, whose second texel covers that corner (weight 2 of 5 along x,
	// 1 of 3 along y), and the 1 x 1 level is the mean of the whole image.
	std::vector<u8> pixels(5 * 3 * 4, 0);
	pixels[(2 * 5 + 4) * 4] = 255;
	const std::vector<MipImage> chain =
		BuildMipChain(pixels.data(), 5, 3, TextureRole::DATA, false);

	REQUIRE(chain.size() == 3);
	REQUIRE((chain[1].m_Width == 2 && chain[1].m_Height == 1));
	CHECK(chain[1].m_Rgba[0] == 0);
	CHECK(chain[1].m_Rgba[4] == 34);
	CHECK(chain[2].m_Rgba[0] == 17);
}

TEST_CASE("TextureRoundTrip_Bc7Color")
{
	const std::vector<u8> source = MakeColorFixture(FIXTURE_SIZE, FIXTURE_SIZE);
	CheckRoundTrip
	(
		"BC7 sRGB colour",
		source,
		TextureRole::COLOR,
		TextureFormat::BC7_SRGB,
		CHANNELS_RGBA,
		MIN_PSNR_BC7
	);

	CheckRoundTrip
	(
		"BC7 linear data",
		source,
		TextureRole::DATA,
		TextureFormat::BC7,
		CHANNELS_RGBA,
		MIN_PSNR_BC7
	);
}

TEST_CASE("TextureRoundTrip_Bc5Normal")
{
	const std::vector<u8> source = MakeNormalFixture(FIXTURE_SIZE, FIXTURE_SIZE);
	CheckRoundTrip
	(
		"BC5 normal",
		source,
		TextureRole::NORMAL,
		TextureFormat::BC5,
		CHANNELS_RG,
		MIN_PSNR_BC5
	);
}

TEST_CASE("TextureRoundTrip_Bc4SingleChannel")
{
	const std::vector<u8> source = MakeSingleChannelFixture(FIXTURE_SIZE, FIXTURE_SIZE);
	CheckRoundTrip
	(
		"BC4 one channel",
		source,
		TextureRole::SINGLE_CHANNEL,
		TextureFormat::BC4,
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
		TextureRole::COLOR,
		TextureFormat::ASTC_4X4_SRGB,
		CHANNELS_RGBA,
		MIN_PSNR_ASTC
	);

	CheckRoundTrip
	(
		"ASTC linear data",
		color,
		TextureRole::DATA,
		TextureFormat::ASTC_4X4,
		CHANNELS_RGBA,
		MIN_PSNR_ASTC
	);

	const std::vector<u8> normal = MakeNormalFixture(FIXTURE_SIZE, FIXTURE_SIZE);
	CheckRoundTrip
	(
		"ASTC two channel",
		normal,
		TextureRole::NORMAL,
		TextureFormat::ASTC_4X4,
		CHANNELS_RG,
		MIN_PSNR_ASTC_TWO_CHANNEL
	);

	const std::vector<u8> single = MakeSingleChannelFixture(FIXTURE_SIZE, FIXTURE_SIZE);
	CheckRoundTrip
	(
		"ASTC one channel",
		single,
		TextureRole::SINGLE_CHANNEL,
		TextureFormat::ASTC_4X4,
		CHANNELS_R,
		MIN_PSNR_ASTC_ONE_CHANNEL
	);
}

TEST_CASE("TextureRoundTrip_Rgba8FallbackIsExact")
{
	const std::vector<u8> source = MakeColorFixture(FIXTURE_SIZE, FIXTURE_SIZE);
	CompressedTexture texture;
	REQUIRE(CompressTexture
	(
		source.data(),
		FIXTURE_SIZE,
		FIXTURE_SIZE,
		TextureRole::COLOR,
		TextureFormat::RGBA8_SRGB,
		{},
		texture
	));

	std::vector<u8> decoded;
	REQUIRE(DecompressLevel(texture, 0, decoded));
	CHECK(decoded == source);
	const std::vector<MipImage> expected =
		BuildMipChain(source.data(), FIXTURE_SIZE, FIXTURE_SIZE, TextureRole::COLOR, true);

	REQUIRE(texture.m_Levels.size() == expected.size());

	for (u32 level = 0; level < static_cast<u32>(expected.size()); ++level)
	{
		REQUIRE(DecompressLevel(texture, level, decoded));
		CHECK(decoded == expected[level].m_Rgba);
	}

	// Block codecs refuse sizes that are not whole blocks.
	CompressedTexture refused;
	CHECK
	(
		!CompressTexture(source.data(), 30, 32, TextureRole::COLOR, TextureFormat::BC7, {}, refused)
	);
}

TEST_CASE("TextureCompression_ParallelEqualsSerial")
{
	const std::vector<u8> source =
		MakeColorFixture(PARALLEL_FIXTURE_WIDTH, PARALLEL_FIXTURE_HEIGHT);

	jobs::JobSystem jobSystem(WORKER_COUNT);

	for (const TextureFormat format : { TextureFormat::BC7_SRGB, TextureFormat::ASTC_4X4_SRGB })
	{
		CompressOptions serialOptions;
		serialOptions.m_Quality = CompressionQuality::FAST;
		CompressOptions parallelOptions = serialOptions;
		parallelOptions.m_Jobs = &jobSystem;
		CompressedTexture serial;
		CompressedTexture parallel;
		REQUIRE(CompressTexture
		(
			source.data(),
			PARALLEL_FIXTURE_WIDTH,
			PARALLEL_FIXTURE_HEIGHT,
			TextureRole::COLOR,
			format,
			serialOptions,
			serial
		));

		REQUIRE(CompressTexture
		(
			source.data(),
			PARALLEL_FIXTURE_WIDTH,
			PARALLEL_FIXTURE_HEIGHT,
			TextureRole::COLOR,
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
	CompressedTexture texture;
	const TextureFormat format = TextureFormat::BC5;
	CompressOptions options;
	options.m_Quality = CompressionQuality::FAST;
	REQUIRE(CompressTexture
	(
		source.data(),
		FIXTURE_SIZE,
		FIXTURE_SIZE,
		TextureRole::NORMAL,
		format,
		options,
		texture
	));

	const u64 key = MakeTextureCacheKey
	(
		source.data(),
		FIXTURE_SIZE,
		FIXTURE_SIZE,
		TextureRole::NORMAL,
		format,
		options.m_Quality
	);

	const std::vector<u8> bytes = SerializeCompressedTexture(texture, key);
	CompressedTexture parsed;
	u64 parsedKey = 0;
	REQUIRE(ParseCompressedTexture(bytes.data(), bytes.size(), parsed, parsedKey));
	CHECK(parsedKey == key);
	CHECK(parsed.m_Data == texture.m_Data);
	CHECK(parsed.m_Levels.size() == texture.m_Levels.size());
	CHECK(parsed.m_Format == TextureFormat::BC5);
	CHECK(parsed.m_Role == TextureRole::NORMAL);
	CHECK((parsed.m_Width == FIXTURE_SIZE && parsed.m_Height == FIXTURE_SIZE));
	// Another image, role, format or quality gives another key.
	CHECK
	(
		key !=
		MakeTextureCacheKey
		(
			source.data(),
			FIXTURE_SIZE,
			FIXTURE_SIZE,
			TextureRole::DATA,
			format,
			options.m_Quality
		)
	);

	CHECK
	(
		key !=
		MakeTextureCacheKey
		(
			source.data(),
			FIXTURE_SIZE,
			FIXTURE_SIZE,
			TextureRole::NORMAL,
			format,
			CompressionQuality::HIGH
		)
	);
}

TEST_CASE("TextureCache_RejectsDamagedFiles")
{
	const std::vector<u8> source = MakeColorFixture(FIXTURE_SIZE, FIXTURE_SIZE);
	CompressedTexture texture;
	CompressOptions options;
	options.m_Quality = CompressionQuality::FAST;
	REQUIRE(CompressTexture
	(
		source.data(),
		FIXTURE_SIZE,
		FIXTURE_SIZE,
		TextureRole::COLOR,
		TextureFormat::BC7_SRGB,
		options,
		texture
	));

	const std::vector<u8> good = SerializeCompressedTexture(texture, 7);
	CompressedTexture parsed;
	u64 key = 0;
	CHECK(ParseCompressedTexture(good.data(), good.size(), parsed, key));
	CHECK(!ParseCompressedTexture(good.data(), good.size() - 1, parsed, key)); // truncated
	// identifier only
	CHECK(!ParseCompressedTexture(good.data(), KTX2_IDENTIFIER_BYTES, parsed, key));

	std::vector<u8> badMagic = good;
	badMagic[1] = 'X';
	CHECK(!ParseCompressedTexture(badMagic.data(), badMagic.size(), parsed, key));
	std::vector<u8> badFormat = good;
	badFormat[KTX2_IDENTIFIER_BYTES] = 0; // vkFormat: no longer a format PrismLab writes
	badFormat[KTX2_IDENTIFIER_BYTES + 1] = 0;
	CHECK(!ParseCompressedTexture(badFormat.data(), badFormat.size(), parsed, key));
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
	const TextureFormat format = TextureFormat::BC7_SRGB;
	CompressOptions options;
	options.m_Quality = CompressionQuality::FAST;
	CompressedTexture first;
	CompressedTexture second;
	bool firstWasCached = true;
	bool secondWasCached = false;
	const std::string directoryText = directory.string();
	CHECK(LoadOrCompressTexture
	(
		directoryText,
		source.data(),
		FIXTURE_SIZE,
		FIXTURE_SIZE,
		TextureRole::COLOR,
		format,
		options,
		first,
		&firstWasCached
	));

	CHECK(LoadOrCompressTexture
	(
		directoryText,
		source.data(),
		FIXTURE_SIZE,
		FIXTURE_SIZE,
		TextureRole::COLOR,
		format,
		options,
		second,
		&secondWasCached
	));

	CHECK(!firstWasCached);
	CHECK(secondWasCached);
	CHECK(first.m_Data == second.m_Data);
	// The RGBA8 fallback is never written to the cache.
	CompressedTexture fallback;
	bool fallbackWasCached = true;
	CHECK(LoadOrCompressTexture
	(
		directoryText,
		source.data(),
		FIXTURE_SIZE,
		FIXTURE_SIZE,
		TextureRole::COLOR,
		TextureFormat::RGBA8_SRGB,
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

	const render::PreparedModelImage prepared = render::PrepareModelImage
	(
		"",
		image,
		render::TextureRole{},
		support,
		{ .m_Cancel = &isCanceled }
	);

	CHECK(prepared.m_Compressed.m_Levels.empty());
	CHECK(prepared.m_MipChain.m_Levels.empty());
}

TEST_CASE("DecompressLevel_RejectsOverflowingLevelBounds")
{
	CompressedTexture texture;
	texture.m_Format = TextureFormat::RGBA8;
	texture.m_Role = TextureRole::COLOR;
	texture.m_Width = 4;
	texture.m_Height = 4;
	texture.m_Data.assign(64, 0xAA);

	CompressedLevel wrappedOffset;
	wrappedOffset.m_Width = 4;
	wrappedOffset.m_Height = 4;
	wrappedOffset.m_Offset = static_cast<size_t>(-16);
	wrappedOffset.m_Size = 64; // offset + size wraps to 48 <= 64 if unchecked
	texture.m_Levels.push_back(wrappedOffset);

	std::vector<u8> rgba;
	CHECK(!DecompressLevel(texture, 0, rgba));

	texture.m_Levels[0].m_Offset = 0;
	texture.m_Levels[0].m_Width = 0;
	texture.m_Levels[0].m_Height = 4;
	texture.m_Levels[0].m_Size = 0;
	CHECK(!DecompressLevel(texture, 0, rgba));

	texture.m_Levels[0].m_Width = 4;
	texture.m_Levels[0].m_Height = 4;
	texture.m_Levels[0].m_Size = 32; // smaller than 4*4*4
	CHECK(!DecompressLevel(texture, 0, rgba));
}
