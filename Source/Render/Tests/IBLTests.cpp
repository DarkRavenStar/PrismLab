// Source/Render/Tests/IBLTests.cpp
// Host-free tests of the image based lighting construction: cube addressing, the SH irradiance of a constant and of a sky
// environment, the prefiltered specular mips, the BRDF table and the equirectangular conversion.

#include <algorithm>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <limits>
#include <string>
#include <vector>

#include "doctest/doctest.h"

#include "Core/Arena.h"
#include "Core/TrackingAllocator.h"
#include "Jobs/JobSystem.h"
#include "Platform/FileRead.h"
#include "Render/IBL.h"
#include "Render/ImageDecode.h"

// the declarations alone: render_import compiles the decoder
#define STBI_NO_STDIO
#include "stb/stb_image.h"

namespace r = render;

namespace
{
	// A stream behind read callbacks: like a FILE, it tells of its end only once a read got nothing.
	struct ByteStream
	{
		const u8* m_Bytes = nullptr;
		size_t m_Size = 0;
		size_t m_Offset = 0;
		bool m_HasEnded = false;
	};

	int ReadStream(void* user, char* data, int size)
	{
		ByteStream& stream = *static_cast<ByteStream*>(user);
		const size_t count = std::min(static_cast<size_t>(size), stream.m_Size - stream.m_Offset);
		std::memcpy(data, stream.m_Bytes + stream.m_Offset, count);
		stream.m_Offset += count;
		stream.m_HasEnded = count == 0;

		return static_cast<int>(count);
	}

	void SkipStream(void* user, int count)
	{
		static_cast<ByteStream*>(user)->m_Offset += static_cast<size_t>(count);
	}

	int HasStreamEnded(void* user)
	{
		return static_cast<ByteStream*>(user)->m_HasEnded;
	}

	// Whether the first `size` bytes load as an HDR picture when they are read through callbacks.
	bool IsReadThroughCallbacks(const std::vector<u8>& bytes, size_t size)
	{
		const stbi_io_callbacks callbacks
		{
			.read = ReadStream,
			.skip = SkipStream,
			.eof = HasStreamEnded,
		};

		ByteStream stream{ .m_Bytes = bytes.data(), .m_Size = size };
		int width = 0;
		int height = 0;
		int channels = 0;
		f32* pixels = stbi_loadf_from_callbacks(&callbacks, &stream, &width, &height, &channels, 3);
		const bool isRead = pixels != nullptr;
		stbi_image_free(pixels);

		return isRead;
	}

	r::EnvironmentCube MakeConstantCube(u32 size, f32 value)
	{
		r::EnvironmentCube cube;
		cube.m_Size = size;
		cube.m_Rgba.assign(static_cast<size_t>(r::CUBE_FACE_COUNT) * size * size * 4, value);

		return cube;
	}

	f32 EvaluateSh(const r::BakedIBL& ibl, core::Vec3 normal, u32 channel)
	{
		f32 basis[r::SH_COEFFICIENT_COUNT];
		r::EvaluateShBasis(normal, basis);
		f32 sum = 0.0f;

		for (u32 i = 0; i < r::SH_COEFFICIENT_COUNT; ++i)
		{
			sum += ibl.m_ShIrradiance[i][channel] * basis[i];
		}

		return sum;
	}

	r::IBLDesc MakeSmallIBLDesc()
	{
		return
		{
			.m_SpecularSize = 16,
			.m_SpecularMipCount = 4,
			.m_SpecularSampleCount = 64,
			.m_LutSize = 16,
			.m_BrdfLutSampleCount = 64,
		};
	}

	// The power of a square light in the middle of an equirectangular image, in the cube made from it and in the image itself:
	// radiance times solid angle, one channel.
	struct LightPower
	{
		f32 m_InCube = 0.0f;
		f32 m_InImage = 0.0f;
	};

	LightPower MeasureLightPower(u32 width, u32 lightSide, u32 faceSize)
	{
		constexpr f32 LIGHT = 1000.0f;
		const u32 height = width / 2;
		std::vector<f32> rgb(static_cast<size_t>(width) * height * 3, 0.0f);

		// in the middle of the image, so between the four middle texels of the -Z face
		for (u32 y = (height - lightSide) / 2; y < (height + lightSide) / 2; ++y)
		{
			for (u32 x = (width - lightSide) / 2; x < (width + lightSide) / 2; ++x)
			{
				rgb[(static_cast<size_t>(y) * width + x) * 3] = LIGHT;
			}
		}

		r::EnvironmentCube cube;
		r::ConvertEquirectangularToCube(rgb.data(), width, height, 0.0f, faceSize, cube);
		f32 sum = 0.0f;

		for (size_t i = 0; i < cube.m_Rgba.size(); i += 4)
		{
			sum += cube.m_Rgba[i];
		}

		// Near the horizon a pixel spans 2 pi / width each way, a texel in the middle of a face 2 / faceSize.
		const f32 pixelAngle = 2.0f * core::PI / static_cast<f32>(width);
		const f32 texelAngle = 2.0f / static_cast<f32>(faceSize);

		return
		{
			.m_InCube = sum * texelAngle * texelAngle,
			.m_InImage = LIGHT * static_cast<f32>(lightSide * lightSide) * pixelAngle * pixelAngle,
		};
	}
} // namespace

TEST_CASE("CubeTexelAndDirectionAreInverse")
{
	constexpr u32 SIZE = 8;
	r::EnvironmentCube cube;
	cube.m_Size = SIZE;
	cube.m_Rgba.assign(static_cast<size_t>(r::CUBE_FACE_COUNT) * SIZE * SIZE * 4, 0.0f);

	// Tag every texel with its own index, then look each one up through its direction.
	for (u32 index = 0; index < r::CUBE_FACE_COUNT * SIZE * SIZE; ++index)
	{
		cube.m_Rgba[index * 4] = static_cast<f32>(index);
	}

	u32 wrong = 0;

	for (u32 face = 0; face < r::CUBE_FACE_COUNT; ++face)
	{
		for (u32 row = 0; row < SIZE; ++row)
		{
			for (u32 column = 0; column < SIZE; ++column)
			{
				const core::Vec3 found = r::SampleCube(cube, r::CubeDirection(face, column, row, SIZE));
				wrong += static_cast<u32>(found.x) == (face * SIZE + row) * SIZE + column ? 0u : 1u;
			}
		}
	}

	CHECK(wrong == 0);
	// The face order is +X -X +Y -Y +Z -Z.
	CHECK(r::CubeDirection(0, SIZE / 2, SIZE / 2, SIZE).x > 0.9f);
	CHECK(r::CubeDirection(3, SIZE / 2, SIZE / 2, SIZE).y < -0.9f);
	CHECK(r::CubeDirection(5, SIZE / 2, SIZE / 2, SIZE).z < -0.9f);
}

TEST_CASE("ConstantEnvironmentGivesConstantIrradianceAndSpecular")
{
	r::BakedIBL ibl;
	r::BuildIBL(MakeConstantCube(16, 1.0f), MakeSmallIBLDesc(), ibl);

	for (const core::Vec3 normal : { core::Vec3
	{
		.x = 0,
		.y = 1,
		.z = 0,
	},
									 core::Vec3
									 {
									 	.x = 0,
									 	.y = -1,
									 	.z = 0,
									 },
									 core::Vec3
									 {
									 	.x = 1,
									 	.y = 0,
									 	.z = 0,
									 },
									 core::Normalize(
									 {
									 	.x = 1,
									 	.y = 2,
									 	.z = -3,
									 }) })
	{
		CHECK(std::fabs(EvaluateSh(ibl, normal, 0) - 1.0f) < 0.02f); // radiance 1: albedo * 1
	}

	CHECK((ibl.m_SpecularMipCount == 4 && ibl.m_PrefilteredSpecular.size() == r::SpecularMipOffset(ibl, 4)));

	u32 notOne = 0;

	for (size_t i = 0; i < ibl.m_PrefilteredSpecular.size(); i += 4)
	{
		notOne += std::fabs(ibl.m_PrefilteredSpecular[i] - 1.0f) < 1e-3f ? 0u : 1u;
	}

	CHECK(notOne == 0);
}

TEST_CASE("ABakeWhoseVectorsAreShortIsNotValid")
{
	r::BakedIBL ibl;
	r::BuildIBL(MakeConstantCube(16, 1.0f), MakeSmallIBLDesc(), ibl);
	CHECK(r::IsValidBakedIBL(ibl));

	r::BakedIBL shortSpecular = ibl;
	shortSpecular.m_PrefilteredSpecular.pop_back();
	CHECK_FALSE(r::IsValidBakedIBL(shortSpecular));

	r::BakedIBL shortTable = ibl;
	shortTable.m_BrdfLut.pop_back();
	CHECK_FALSE(r::IsValidBakedIBL(shortTable));

	CHECK_FALSE(r::IsValidBakedIBL(r::BakedIBL{}));

	// more levels than the size has: refused before any shift by the whole width
	r::BakedIBL tooManyLevels = ibl;
	tooManyLevels.m_SpecularMipCount = 0xffffffffu;
	CHECK_FALSE(r::IsValidBakedIBL(tooManyLevels));
}

TEST_CASE("BrdfTableIsAnEnergyBoundedSplitSum")
{
	r::BakedIBL ibl;
	r::BuildIBL(MakeConstantCube(4, 1.0f), MakeSmallIBLDesc(), ibl);
	const u32 size = ibl.m_LutSize;

	for (u32 i = 0; i < size * size; ++i)
	{
		const f32 scale = ibl.m_BrdfLut[i * 2];
		const f32 bias = ibl.m_BrdfLut[i * 2 + 1];
		CHECK((scale >= 0.0f && bias >= 0.0f && scale + bias <= 1.05f));
	}

	// Smooth surface seen head-on: almost all reflected energy goes through the scale term.
	CHECK(ibl.m_BrdfLut[((size - 1) * size + 0) * 2] > 0.9f);
	// A rough surface seen at a grazing angle gains much more through the bias term than a smooth one head-on.
	CHECK(ibl.m_BrdfLut[(0 * size + (size - 1)) * 2 + 1] > ibl.m_BrdfLut[((size - 1) * size + 0) * 2 + 1]);
}

TEST_CASE("SkyIrradianceIsBrighterTowardsTheSkyThanTowardsTheGround")
{
	r::EnvironmentCube cube;
	r::RenderSkyToCube({}, 32, cube);
	r::BakedIBL ibl;
	r::BuildIBL(cube, MakeSmallIBLDesc(), ibl);
	// blue channel: sky versus ground
	CHECK(EvaluateSh(ibl, { 0, 1, 0 }, 2) > EvaluateSh(ibl, { 0, -1, 0 }, 2));

	// The prefiltered mirror mip reproduces the sky: straight up equals the sky colour there.
	const core::Vec3 sky = r::EvaluateSky
	(
		{},
		{
			.x = 0,
			.y = 1,
			.z = 0,
		}
	);

	u32 face = 2; // +Y
	const size_t center = (static_cast<size_t>(face) * 16 + 8) * 16 + 8;
	CHECK(std::fabs(ibl.m_PrefilteredSpecular[center * 4 + 2] - sky.z) < 0.2f);
	// Rougher mips are smoother: the sun's peak shrinks as roughness rises.
	f32 peak[4] = {};

	for (u32 mip = 0; mip < 4; ++mip)
	{
		const f32* texels = ibl.m_PrefilteredSpecular.data() + r::SpecularMipOffset(ibl, mip);
		const size_t count =
			static_cast<size_t>(r::CUBE_FACE_COUNT) * r::SpecularMipSize(ibl, mip) * r::SpecularMipSize(ibl, mip);

		for (size_t i = 0; i < count; ++i)
		{
			peak[mip] = std::fmax(peak[mip], texels[i * 4]);
		}
	}

	CHECK((peak[0] > peak[1] && peak[1] > peak[2] && peak[2] > peak[3]));
}

TEST_CASE("EquirectangularImageBecomesACubeThatSeesTheSameDirections")
{
	// 8 x 4 image: top row red, bottom row blue, middle rows green; a constant per row.
	const u32 width = 8;
	const u32 height = 4;
	std::vector<f32> rgb(width * height * 3, 0.0f);

	for (u32 y = 0; y < height; ++y)
	{
		for (u32 x = 0; x < width; ++x)
		{
			const u32 channel = y == 0 ? 0u : (y == height - 1 ? 2u : 1u);
			rgb[(y * width + x) * 3 + channel] = 1.0f;
		}
	}

	r::EnvironmentCube cube;
	r::ConvertEquirectangularToCube(rgb.data(), width, height, 0.0f, 16, cube);
	const core::Vec3 up = r::SampleCube
	(
		cube,
		{
			.x = 0,
			.y = 1,
			.z = 0,
		}
	);

	const core::Vec3 down = r::SampleCube
	(
		cube,
		{
			.x = 0,
			.y = -1,
			.z = 0,
		}
	);

	const core::Vec3 side = r::SampleCube
	(
		cube,
		{
			.x = 0,
			.y = 0,
			.z = -1,
		}
	);

	CHECK((up.x > 0.8f && up.z < 0.2f));
	CHECK((down.z > 0.8f && down.x < 0.2f));
	CHECK(side.y > 0.5f);
}

TEST_CASE("ASmallLightInALargeEnvironmentImageKeepsItsPower")
{
	constexpr u32 FACE_SIZE = 32;
	// about ten pixels for a texel in the middle of a face
	const LightPower large = MeasureLightPower(32 * FACE_SIZE, 4, FACE_SIZE);
	CHECK(large.m_InCube == doctest::Approx(large.m_InImage).epsilon(0.1));
	// about two and a half, as a 1k file has
	const LightPower small = MeasureLightPower(8 * FACE_SIZE, 2, FACE_SIZE);
	CHECK(small.m_InCube == doctest::Approx(small.m_InImage).epsilon(0.25));
}

TEST_CASE("SmoothEquirectangularConversionStaysInsideItsSourceAndKeepsAConstant")
{
	constexpr u32 WIDTH = 16;
	constexpr u32 HEIGHT = 8;
	constexpr u32 SIZE = 24;
	constexpr f32 CONSTANT = 0.37f;
	// far brighter than its dark neighbours: a cubic filter overshoots around it
	constexpr f32 SUN = 5000.0f;
	std::vector<f32> flat(static_cast<size_t>(WIDTH) * HEIGHT * 3, CONSTANT);
	r::EnvironmentCube smooth;
	r::ConvertEquirectangularToCube(flat.data(), WIDTH, HEIGHT, 0.0f, SIZE, smooth, true);

	for (size_t i = 0; i < smooth.m_Rgba.size(); i += 4)
	{
		REQUIRE(smooth.m_Rgba[i] == doctest::Approx(CONSTANT).epsilon(1e-3));
	}

	std::vector<f32> speck(static_cast<size_t>(WIDTH) * HEIGHT * 3, 0.01f);

	for (size_t channel = 0; channel < 3; ++channel)
	{
		speck[((HEIGHT / 2) * WIDTH + WIDTH / 2) * 3 + channel] = SUN;
	}

	r::ConvertEquirectangularToCube(speck.data(), WIDTH, HEIGHT, 0.0f, SIZE, smooth, true);

	for (size_t i = 0; i < smooth.m_Rgba.size(); i += 4)
	{
		for (size_t channel = 0; channel < 3; ++channel)
		{
			const f32 value = smooth.m_Rgba[i + channel];
			REQUIRE(std::isfinite(value));
			// never darker than the darkest source texel: no ring around the bright one
			REQUIRE(value >= 0.01f * 0.99f);
			REQUIRE(value <= SUN * 1.01f);
		}
	}
}

TEST_CASE("HalfFloatConversionMatchesIeee")
{
	CHECK(core::FloatToHalf(1.0f) == 0x3c00);
	CHECK(core::FloatToHalf(0.5f) == 0x3800);
	CHECK(core::FloatToHalf(-2.0f) == 0xc000);
	CHECK(core::FloatToHalf(0.0f) == 0);
	CHECK(core::FloatToHalf(65504.0f) == 0x7bff); // the largest half
	CHECK(core::FloatToHalf(1.0e6f) == 0x7c00); // overflow: infinity
	CHECK(core::FloatToHalf(6.103515625e-5f) == 0x0400); // the smallest normal half
	CHECK(core::FloatToHalf(5.9604645e-8f) == 0x0001); // the smallest subnormal half
	CHECK(core::FloatToHalf(1.0e-9f) == 0); // below it: zero
}

TEST_CASE("Rg11B10PackingPutsRedLowAndRoundsEachChannel")
{
	// 1.0 is exponent 15 above 6 mantissa bits (red, green) or 5 (blue); red takes the low bits.
	CHECK(r::PackRg11B10(1.0f, 0.0f, 0.0f) == 0x3c0u);
	CHECK(r::PackRg11B10(0.0f, 1.0f, 0.0f) == 0x3c0u << 11);
	CHECK(r::PackRg11B10(0.0f, 0.0f, 1.0f) == 0x1e0u << 22);
	CHECK(r::PackRg11B10(1.0f, 0.5f, 2.0f) == (0x3c0u | (0x380u << 11) | (0x200u << 22)));
	// No sign and no NaN: both are 0.
	CHECK(r::PackRg11B10(-1.0f, -0.0f, std::numeric_limits<f32>::quiet_NaN()) == 0u);
	// Too bright stays finite: the largest number of each channel, also where only rounding would reach infinity.
	constexpr u32 LARGEST = 0x7bfu | (0x7bfu << 11) | (0x3dfu << 22);
	CHECK(r::PackRg11B10(65024.0f, 65024.0f, 64512.0f) == LARGEST);
	CHECK(r::PackRg11B10(1.0e6f, std::numeric_limits<f32>::infinity(), 65500.0f) == LARGEST);
	CHECK(r::PackRg11B10(65535.0f, 65400.0f, 65100.0f) == LARGEST);
	// Smallest normal (2^-14) and smallest subnormals (2^-20, blue 2^-19); far below them is 0.
	CHECK(r::PackRg11B10(6.103515625e-5f, 0.0f, 0.0f) == 0x40u);
	CHECK(r::PackRg11B10(9.5367431640625e-7f, 0.0f, 0.0f) == 1u);
	CHECK(r::PackRg11B10(0.0f, 0.0f, 1.9073486328125e-6f) == 1u << 22);
	CHECK(r::PackRg11B10(1.0e-9f, 1.0e-9f, 1.0e-9f) == 0u);
	// Nearest, ties to even: 1 + 1/128 and 1 + 3/128 lie halfway between two red values.
	CHECK(r::PackRg11B10(1.0078125f, 0.0f, 0.0f) == 0x3c0u);
	CHECK(r::PackRg11B10(1.0234375f, 0.0f, 0.0f) == 0x3c2u);
	CHECK(r::PackRg11B10(1.01f, 0.0f, 0.0f) == 0x3c1u);
	CHECK(r::PackRg11B10(0.0f, 0.0f, 1.015625f) == 0x1e0u << 22);
	// Rounding carries into the exponent: just under 2 becomes 2.
	CHECK(r::PackRg11B10(1.999f, 0.0f, 0.0f) == 0x400u);
}

TEST_CASE("ExrHeaderLargerThanTheImageLimitIsRefused")
{
	// A header alone: the attributes every OpenEXR file must have, with one half channel and no pixel data.
	const auto makeHeader = [](i32 width, i32 height)
	{
		// magic number, version 2, no flags
		std::vector<u8> bytes =
		{
			0x76,
			0x2f,
			0x31,
			0x01,
			2,
			0,
			0,
			0,
		};

		const auto addText = [&bytes](const char* text)
		{
			do
			{
				bytes.push_back(static_cast<u8>(*text));
			} while (*text++ != '\0');
		};

		const auto addInt = [&bytes](i32 value)
		{
			for (u32 shift = 0; shift < 32; shift += 8)
			{
				bytes.push_back(static_cast<u8>(static_cast<u32>(value) >> shift)); // little endian
			}
		};

		const auto addAttribute = [&](const char* name, const char* type, i32 size)
		{
			addText(name);
			addText(type);
			addInt(size);
		};

		addAttribute("channels", "chlist", 19);
		addText("R");
		addInt(1); // half
		addInt(0); // linear flag and reserved bytes
		addInt(1); // x sampling
		addInt(1); // y sampling
		bytes.push_back(0); // end of the channel list
		addAttribute("compression", "compression", 1);
		bytes.push_back(0); // none

		for (const char* window : { "dataWindow", "displayWindow" })
		{
			addAttribute(window, "box2i", 16);
			addInt(0);
			addInt(0);
			addInt(width - 1);
			addInt(height - 1);
		}

		addAttribute("lineOrder", "lineOrder", 1);
		bytes.push_back(0);
		constexpr i32 ONE_AS_FLOAT_BITS = 0x3f800000;
		addAttribute("pixelAspectRatio", "float", 4);
		addInt(ONE_AS_FLOAT_BITS);
		addAttribute("screenWindowCenter", "v2f", 8);
		addInt(0);
		addInt(0);
		addAttribute("screenWindowWidth", "float", 4);
		addInt(ONE_AS_FLOAT_BITS);
		bytes.push_back(0); // end of the header

		return bytes;
	};

	const std::vector<u8> atTheLimit = makeHeader(8192, 8192);
	CHECK(render::IsEXRWithinPixelLimit(atTheLimit.data(), atTheLimit.size()));
	const std::vector<u8> oneRowMore = makeHeader(8192, 8193);
	CHECK(!render::IsEXRWithinPixelLimit(oneRowMore.data(), oneRowMore.size()));

	const std::vector<u8> huge = makeHeader(100000, 100000);
	CHECK(!render::IsEXRWithinPixelLimit(huge.data(), huge.size()));
	u32 width = 0;
	u32 height = 0;
	std::vector<f32> rgb;
	CHECK(!render::DecodeEXRImage(huge.data(), huge.size(), width, height, rgb));
	CHECK(rgb.empty());

	CHECK(!render::IsEXRWithinPixelLimit(nullptr, 0));
}

// Radiance files store a row as four channels of runs. A file that ends inside a row (a stopped download, a full disk) must be
// refused: the decoder once waited for the rest of the row for ever, and the editor with it.
TEST_CASE("AnHDRFileThatEndsInsideARowIsRefused")
{
	constexpr u32 WIDTH = 8; // the narrowest row stored as runs
	constexpr u32 CHANNEL_COUNT = 4; // red, green, blue, exponent
	constexpr u8 RUN_OF_A_ROW = 128 + WIDTH; // counts above 128 repeat the next byte (count - 128) times
	constexpr u8 HALF = 128; // both the mantissa and the exponent of 0.5
	const std::string header = "#?RADIANCE\nFORMAT=32-bit_rle_rgbe\n\n-Y 1 +X 8\n";
	std::vector<u8> file(header.begin(), header.end());
	const std::vector<u8> rowStart = { 2, 2, 0, WIDTH };
	file.insert(file.end(), rowStart.begin(), rowStart.end());

	for (u32 channel = 0; channel < CHANNEL_COUNT; ++channel)
	{
		file.push_back(RUN_OF_A_ROW);
		file.push_back(HALF);
	}

	u32 width = 0;
	u32 height = 0;
	std::vector<f32> rgb;
	REQUIRE(render::DecodeHDRImage(file.data(), file.size(), width, height, rgb, core::HeapAllocator()));
	CHECK((width == WIDTH && height == 1));
	CHECK((rgb == std::vector<f32>(WIDTH * 3, 0.5f)));

	// cut after each byte of the row, also the value of its last run
	for (size_t size = header.size() + rowStart.size(); size < file.size(); ++size)
	{
		CAPTURE(size);
		CHECK_FALSE(render::DecodeHDRImage(file.data(), size, width, height, rgb, core::HeapAllocator()));
	}
}

// A file can also end between two rows, or in a flat file in the middle of its pixels: refused, not read as a picture.
TEST_CASE("AnHDRFileWithRowsMissingIsRefused")
{
	constexpr u32 WIDTH = 8;
	constexpr u32 FLAT_WIDTH = 4; // narrower than 8 pixels is stored flat, four bytes a pixel
	const std::vector<u8> row = { 2, 2, 0, WIDTH, 136, 128, 136, 128, 136, 128, 136, 128 };
	const std::vector<u8> pixel = { 128, 128, 128, 128 };
	const std::string header = "#?RADIANCE\nFORMAT=32-bit_rle_rgbe\n\n-Y 2 +X ";
	const std::string runHeader = header + "8\n";
	const std::string flatHeader = header + "4\n";
	u32 width = 0;
	u32 height = 0;
	std::vector<f32> rgb;

	std::vector<u8> runs(runHeader.begin(), runHeader.end());
	runs.insert(runs.end(), row.begin(), row.end());
	CHECK_FALSE(render::DecodeHDRImage(runs.data(), runs.size(), width, height, rgb, core::HeapAllocator()));
	runs.insert(runs.end(), row.begin(), row.end());
	CHECK(render::DecodeHDRImage(runs.data(), runs.size(), width, height, rgb, core::HeapAllocator()));

	// the last channel of the last row written as bytes of its own, then one byte short
	runs.resize(runs.size() - 2);
	runs.push_back(WIDTH);
	runs.insert(runs.end(), WIDTH, 128);
	CHECK(render::DecodeHDRImage(runs.data(), runs.size(), width, height, rgb, core::HeapAllocator()));
	CHECK_FALSE(render::DecodeHDRImage(runs.data(), runs.size() - 1, width, height, rgb, core::HeapAllocator()));

	std::vector<u8> flat(flatHeader.begin(), flatHeader.end());

	for (u32 index = 0; index + 1 < FLAT_WIDTH * 2; ++index)
	{
		flat.insert(flat.end(), pixel.begin(), pixel.end());
	}

	CHECK_FALSE(render::DecodeHDRImage(flat.data(), flat.size(), width, height, rgb, core::HeapAllocator()));
	flat.insert(flat.end(), pixel.begin(), pixel.end());
	CHECK(render::DecodeHDRImage(flat.data(), flat.size(), width, height, rgb, core::HeapAllocator()));
}

// The app decodes from memory, where the end is known. A caller that reads through callbacks learns of it only by a read
// that fails, and that byte must not pass as a 0.
TEST_CASE("AnHDRStreamCutBeforeItsLastValueIsRefused")
{
	const std::string header = "#?RADIANCE\nFORMAT=32-bit_rle_rgbe\n\n-Y 1 +X 8\n";
	const std::vector<u8> row = { 2, 2, 0, 8, 136, 128, 136, 128, 136, 128, 136, 128 };
	std::vector<u8> file(header.begin(), header.end());
	file.insert(file.end(), row.begin(), row.end());
	CHECK(IsReadThroughCallbacks(file, file.size()));
	CHECK_FALSE(IsReadThroughCallbacks(file, file.size() - 1)); // the value of the last run

	// the last channel written as bytes of its own, then one byte short
	file.resize(file.size() - 2);
	file.push_back(8);
	file.insert(file.end(), 8, 128);
	CHECK(IsReadThroughCallbacks(file, file.size()));
	CHECK_FALSE(IsReadThroughCallbacks(file, file.size() - 1));
}

TEST_CASE("EnvironmentTexelsAreMadeFiniteAndNonNegative")
{
	// pixel / (1 + pixel) in the filtering turns an infinity into NaN and a texel of exactly -1 into a division by zero
	CHECK(render::SanitizeEnvironmentTexel(std::numeric_limits<f32>::quiet_NaN()) == 0.0f);
	CHECK(render::SanitizeEnvironmentTexel(-1.0f) == 0.0f);
	CHECK(render::SanitizeEnvironmentTexel(-std::numeric_limits<f32>::infinity()) == 0.0f);
	CHECK(render::SanitizeEnvironmentTexel(std::numeric_limits<f32>::infinity()) == render::MAX_ENVIRONMENT_TEXEL);
	CHECK(render::SanitizeEnvironmentTexel(1.0e30f) == render::MAX_ENVIRONMENT_TEXEL);
	CHECK(render::SanitizeEnvironmentTexel(0.0f) == 0.0f);
	CHECK(render::SanitizeEnvironmentTexel(12.5f) == 12.5f);
}

// A damaged header may state a side of 0. Taken for a picture, it made the conversion to a cube divide by zero.
TEST_CASE("AnHDRFileWithoutPixelsIsRefused")
{
	for (const char* const size : { "-Y 3 +X 0", "-Y 0 +X 3", "-Y 0 +X 0" })
	{
		CAPTURE(size);
		const std::string text = std::string("#?RADIANCE\nFORMAT=32-bit_rle_rgbe\n\n") + size + "\n" + std::string(64, '\1');
		const u8* const bytes = reinterpret_cast<const u8*>(text.data());
		u32 width = 0;
		u32 height = 0;
		std::vector<f32> rgb;
		CHECK_FALSE(render::ReadImageSize(bytes, text.size(), width, height));
		CHECK_FALSE(render::DecodeHDRImage(bytes, text.size(), width, height, rgb, core::HeapAllocator()));
	}
}

TEST_CASE("BakingOnTheJobSystemGivesTheSameBytesAsOnOneThread")
{
	r::EnvironmentCube cube;
	r::RenderSkyToCube({}, 32, cube);

	// A larger and a smaller desc: mips that split into several jobs and mips of a single row per face.
	for (const r::IBLDesc& desc : { MakeSmallIBLDesc(),
									r::IBLDesc
									{
										.m_SpecularSize = 32,
										.m_SpecularMipCount = 6,
										.m_SpecularSampleCount = 24,
										.m_LutSize = 12,
										.m_BrdfLutSampleCount = 24,
									} })
	{
		r::BakedIBL serial;
		r::BuildIBL(cube, desc, serial);
		jobs::JobSystem jobSystem(3);
		r::BakedIBL parallel;
		r::BuildIBL(cube, desc, parallel, &jobSystem);
		CHECK(serial.m_PrefilteredSpecular == parallel.m_PrefilteredSpecular);
		CHECK(serial.m_BrdfLut == parallel.m_BrdfLut);
		CHECK(std::memcmp(serial.m_ShIrradiance, parallel.m_ShIrradiance, sizeof serial.m_ShIrradiance) == 0);

		// And a job system with no workers (inline mode) is the serial path.
		jobs::JobSystem inlineSystem(0);
		r::BakedIBL inlined;
		r::BuildIBL(cube, desc, inlined, &inlineSystem);
		CHECK(serial.m_PrefilteredSpecular == inlined.m_PrefilteredSpecular);
	}
}

TEST_CASE("TinyOddCubesWithBrightEdgesBakeIdentically")
{
	jobs::JobSystem jobs(3);

	for (u32 size : { 1u, 2u, 3u, 5u })
	{
		r::EnvironmentCube cube = MakeConstantCube(size, 0.01f);

		for (u32 face = 0; face < r::CUBE_FACE_COUNT; ++face)
		{
			for (u32 column = 0; column < size; ++column)
			{
				const size_t texel = (static_cast<size_t>(face) * size * size + (size - 1) * size + column) * 4;
				cube.m_Rgba[texel + face % 3] = 1000.0f + static_cast<f32>(column);
			}
		}

		const r::IBLDesc desc
		{
			.m_SpecularSize = size,
			.m_SpecularMipCount = 3,
			.m_SpecularSampleCount = 16,
			.m_LutSize = size,
			.m_BrdfLutSampleCount = 16,
		};

		r::BakedIBL serial;
		r::BakedIBL parallel;
		r::BuildIBL(cube, desc, serial);
		r::BuildIBL(cube, desc, parallel, &jobs);
		REQUIRE(serial.m_PrefilteredSpecular.size() == parallel.m_PrefilteredSpecular.size());
		REQUIRE(serial.m_BrdfLut.size() == parallel.m_BrdfLut.size());
		CHECK(std::memcmp(serial.m_ShIrradiance, parallel.m_ShIrradiance, sizeof serial.m_ShIrradiance) == 0);

		CHECK
		(
			std::memcmp
			(
				serial.m_PrefilteredSpecular.data(),
				parallel.m_PrefilteredSpecular.data(),
				serial.m_PrefilteredSpecular.size() * sizeof(f32)
			) == 0
		);

		CHECK(std::memcmp(serial.m_BrdfLut.data(), parallel.m_BrdfLut.data(), serial.m_BrdfLut.size() * sizeof(f32)) == 0);

		for (f32 value : serial.m_PrefilteredSpecular)
		{
			CHECK(std::isfinite(value));
		}

		for (f32 value : serial.m_BrdfLut)
		{
			CHECK(std::isfinite(value));
		}

		for (const auto& coefficient : serial.m_ShIrradiance)
		{
			for (f32 value : coefficient)
			{
				CHECK(std::isfinite(value));
			}
		}
	}
}

TEST_CASE("ABrightTexelDoesNotMakeSingleSamplesFlashInARoughMip")
{
	// Dim environment with one texel a thousand times brighter. Without filtered importance sampling a sample either hits that
	// texel (a speck of light) or misses it; with it the sample reads a blurred level and the mip stays smooth.
	constexpr u32 SIZE = 64;
	constexpr f32 BACKGROUND = 0.01f;
	constexpr f32 SPECK = 1000.0f;
	r::EnvironmentCube cube = MakeConstantCube(SIZE, BACKGROUND);
	// the centre of +Y
	const size_t speck = (static_cast<size_t>(2) * SIZE + SIZE / 2) * SIZE + SIZE / 2;
	cube.m_Rgba[speck * 4] = cube.m_Rgba[speck * 4 + 1] = cube.m_Rgba[speck * 4 + 2] = SPECK;
	r::BakedIBL ibl;
	r::BuildIBL
	(
		cube,
		{
			.m_SpecularSize = 16,
			.m_SpecularMipCount = 3,
			.m_SpecularSampleCount = 64,
			.m_LutSize = 8,
			.m_BrdfLutSampleCount = 8,
		},
		ibl
	);

	const u32 mip = 2; // roughness 1: a lobe that covers the hemisphere
	const f32* texels = ibl.m_PrefilteredSpecular.data() + r::SpecularMipOffset(ibl, mip);
	const size_t count = static_cast<size_t>(r::CUBE_FACE_COUNT) * r::SpecularMipSize(ibl, mip) * r::SpecularMipSize(ibl, mip);

	f32 largest = 0.0f;

	for (size_t i = 0; i < count; ++i)
	{
		largest = std::fmax(largest, texels[i * 4]);
	}

	// The speck's energy spread over the lobe is far below its own value; one sample hitting it unfiltered would give 1000 / 64.
	CHECK(largest < SPECK / 64.0f);
	CHECK(largest > BACKGROUND); // but it is there: the mip is not just the background
}

TEST_CASE("EnvironmentDecodeBuffersUseThePassedAllocatorAndReleaseReplacedEXR")
{
	std::string path;
	REQUIRE(r::FindStudioEnvironment(path, PRISMLAB_SHADER_SOURCE_DIR));
	core::AllocationTracker tracker{ .m_Parent = core::HeapAllocator() };
	const core::Allocator allocator = core::TrackingAllocator(tracker);

	{
		core::Array<u8> bytes(allocator);
		REQUIRE(platform::TryReadWholeFile(path.c_str(), bytes));
		r::ImageDecodeBuffers pixels;
		u32 width = 0;
		u32 height = 0;
		std::vector<f32> expected;
		REQUIRE(r::DecodeEXRImage(bytes.m_Items, bytes.m_Count, width, height, expected));
		const u32 expectedWidth = width;
		const u32 expectedHeight = height;
		REQUIRE(r::DecodeEXRImage(bytes.m_Items, bytes.m_Count, width, height, pixels, allocator));
		CHECK((width == expectedWidth && height == expectedHeight));
		CHECK(pixels.m_Rgba.empty());
		CHECK(std::equal(pixels.m_Rgb.begin(), pixels.m_Rgb.end(), expected.begin(), expected.end()));
		CHECK(core::GetAllocationStats(tracker).m_LiveCount == 2); // file bytes and the RGB result
		REQUIRE(r::DecodeEXRImage(bytes.m_Items, bytes.m_Count, width, height, pixels, allocator));
		CHECK(core::GetAllocationStats(tracker).m_LiveCount == 2);
		CHECK_FALSE(r::DecodeEXRImage(nullptr, 0, width, height, pixels, allocator));
		CHECK((width == 0 && height == 0));
		CHECK((pixels.m_Rgba.empty() && pixels.m_Rgb.empty()));
		r::DestroyImageDecodeBuffers(allocator, pixels);
		r::DestroyImageDecodeBuffers(allocator, pixels);
		CHECK(core::GetAllocationStats(tracker).m_LiveCount == 1); // only the file bytes remain

		constexpr u32 TOO_SMALL_CAPACITY = 1;
		u8 storage[TOO_SMALL_CAPACITY] = {};
		core::Arena arena = core::CreateArenaFromBuffer(storage, sizeof storage);
		core::AllocationTracker failedTracker{ .m_Parent = core::ArenaAllocator(arena) };
		const core::Allocator failing = core::TrackingAllocator(failedTracker);
		CHECK_FALSE(r::DecodeEXRImage(bytes.m_Items, bytes.m_Count, width, height, pixels, failing));
		CHECK((width == 0 && height == 0));
		CHECK((pixels.m_Rgba.empty() && pixels.m_Rgb.empty()));
		CHECK(core::GetAllocationStats(failedTracker).m_FailedCount == 1);
		CHECK(core::GetAllocationStats(failedTracker).m_LiveCount == 0);
		r::DestroyImageDecodeBuffers(failing, pixels);
		core::DestroyArena(arena);
	}

	CHECK(core::GetAllocationStats(tracker).m_LiveCount == 0);
	CHECK(core::GetAllocationStats(tracker).m_AllocationCount == core::GetAllocationStats(tracker).m_FreeCount);
}

TEST_CASE("TheStudioEnvironmentLoadsAsHdrLight")
{
	std::string path;
	// Searched upward from the source tree (a folder of this repository, set by Tests/CMakeLists.txt), not from the working
	// directory, so the test passes from any folder.
	REQUIRE_MESSAGE
	(
		r::FindStudioEnvironment(path, PRISMLAB_SHADER_SOURCE_DIR),
		"no studio environment file from the source tree up"
	);

	constexpr u32 SIZE = 64;
	r::EnvironmentCube cube;
	core::AllocationTracker tracker{ .m_Parent = core::HeapAllocator() };
	const core::Allocator allocator = core::TrackingAllocator(tracker);
	REQUIRE(r::LoadEnvironmentCube(path.c_str(), 0.0f, SIZE, cube, false, allocator));
	CHECK(core::GetAllocationStats(tracker).m_AllocationCount > 0);
	CHECK(core::GetAllocationStats(tracker).m_LiveCount == 0);
	CHECK(cube.m_Size == SIZE);
	REQUIRE(cube.m_Rgba.size() == static_cast<size_t>(r::CUBE_FACE_COUNT) * SIZE * SIZE * 4);
	f32 brightest = 0.0f;
	f64 sum = 0.0;
	bool areAllFinite = true;

	for (size_t i = 0; i < cube.m_Rgba.size(); i += 4)
	{
		for (size_t channel = 0; channel < 3; ++channel)
		{
			const f32 value = cube.m_Rgba[i + channel];
			areAllFinite = areAllFinite && std::isfinite(value) && value >= 0.0f;
			brightest = std::fmax(brightest, value);
			sum += value;
		}
	}

	CHECK(areAllFinite);
	// A studio HDRI: soft boxes far above 1 (the light a bloom pass picks up) over a dim room.
	CHECK(brightest > 5.0f);
	const f64 mean = sum / static_cast<f64>(cube.m_Rgba.size() / 4 * 3);
	CHECK(mean > 0.05);
	CHECK(mean < 1.0);

	// The light survives the bake: irradiance from the brightest direction, and a specular mip, are not black.
	r::BakedIBL ibl;
	r::BuildIBL(cube, MakeSmallIBLDesc(), ibl);
	f32 irradiance = 0.0f;

	for (const core::Vec3 normal : { core::Vec3
	{
		.x = 0,
		.y = 1,
		.z = 0,
	},
									 core::Vec3
									 {
									 	.x = 0,
									 	.y = -1,
									 	.z = 0,
									 },
									 core::Vec3
									 {
									 	.x = 1,
									 	.y = 0,
									 	.z = 0,
									 },
									 core::Vec3
									 {
									 	.x = -1,
									 	.y = 0,
									 	.z = 0,
									 } })
	{
		irradiance = std::fmax(irradiance, EvaluateSh(ibl, normal, 1));
	}

	CHECK(irradiance > 0.05f);
	CHECK(ibl.m_PrefilteredSpecular[0] >= 0.0f);

	// A turned environment is another picture of the same light: other texels, the same total (the L0 coefficient is the mean
	// radiance over the sphere, weighted by solid angle, which a plain sum over cube texels is not).
	r::EnvironmentCube turned;
	REQUIRE(r::LoadEnvironmentCube(path.c_str(), 1.5f, SIZE, turned, false, allocator));
	CHECK(core::GetAllocationStats(tracker).m_LiveCount == 0);
	CHECK(core::GetAllocationStats(tracker).m_AllocationCount == core::GetAllocationStats(tracker).m_FreeCount);
	CHECK(turned.m_Rgba != cube.m_Rgba);
	r::BakedIBL turnedIBL;
	r::BuildIBL(turned, MakeSmallIBLDesc(), turnedIBL);
	CHECK(std::fabs(turnedIBL.m_ShIrradiance[0][1] - ibl.m_ShIrradiance[0][1]) < ibl.m_ShIrradiance[0][1] * 0.05f);
}

TEST_CASE("AnEnvironmentFileThatIsNotThereOrNotAnImageIsRefused")
{
	r::EnvironmentCube cube;
	CHECK(!r::LoadEnvironmentCube("no/such/environment.exr", 0.0f, 16, cube));
	CHECK(cube.m_Size == 0); // unchanged
	std::string path;
	// A folder outside the repository, with no assets in it or above it.
	const std::string outside = std::filesystem::temp_directory_path().string();
	CHECK(!r::FindStudioEnvironment(path, outside.c_str()));
}
