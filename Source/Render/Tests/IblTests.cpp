// Source/Render/Tests/IblTests.cpp
// Host-free tests of the image based lighting construction: cube addressing, the SH irradiance of a constant and of a sky
// environment, the prefiltered specular mips, the BRDF table and the equirectangular conversion.
#include <cmath>
#include <limits>
#include <vector>

#include "doctest/doctest.h"

#include "Render/Ibl.h"
#include "Render/ImageDecode.h"

using namespace render;

namespace
{
	EnvironmentCube MakeConstantCube(u32 size, f32 value)
	{
		EnvironmentCube cube;
		cube.m_Size = size;
		cube.m_Rgba.assign(static_cast<size_t>(CUBE_FACE_COUNT) * size * size * 4, value);
		return cube;
	}

	f32 EvaluateSh(const BakedIbl& ibl, core::Vec3 normal, u32 channel)
	{
		f32 basis[SH_COEFFICIENT_COUNT];
		EvaluateShBasis(normal, basis);
		f32 sum = 0.0f;
		for (u32 i = 0; i < SH_COEFFICIENT_COUNT; ++i)
		{
			sum += ibl.m_ShIrradiance[i][channel] * basis[i];
		}
		return sum;
	}

	IblDesc MakeSmallIblDesc()
	{
		return
		{ .m_SpecularSize = 16,
				 .m_SpecularMipCount = 4,
				 .m_SpecularSampleCount = 64,
				 .m_LutSize = 16,
				 .m_BrdfLutSampleCount = 64 };
	}
} // namespace

TEST_CASE("CubeTexelAndDirectionAreInverse")
{
	constexpr u32 SIZE = 8;
	EnvironmentCube cube;
	cube.m_Size = SIZE;
	cube.m_Rgba.assign(static_cast<size_t>(CUBE_FACE_COUNT) * SIZE * SIZE * 4, 0.0f);
	// Tag every texel with its own index, then look each one up through its direction.
	for (u32 index = 0; index < CUBE_FACE_COUNT * SIZE * SIZE; ++index)
	{
		cube.m_Rgba[index * 4] = static_cast<f32>(index);
	}
	u32 wrong = 0;
	for (u32 face = 0; face < CUBE_FACE_COUNT; ++face)
	{
		for (u32 row = 0; row < SIZE; ++row)
		{
			for (u32 column = 0; column < SIZE; ++column)
			{
				const core::Vec3 found = SampleCube(cube, CubeDirection(face, column, row, SIZE));
				wrong += static_cast<u32>(found.x) == (face * SIZE + row) * SIZE + column ? 0u : 1u;
			}
		}
	}
	CHECK(wrong == 0);
	// The face order is +X -X +Y -Y +Z -Z.
	CHECK(CubeDirection(0, SIZE / 2, SIZE / 2, SIZE).x > 0.9f);
	CHECK(CubeDirection(3, SIZE / 2, SIZE / 2, SIZE).y < -0.9f);
	CHECK(CubeDirection(5, SIZE / 2, SIZE / 2, SIZE).z < -0.9f);
}

TEST_CASE("ConstantEnvironmentGivesConstantIrradianceAndSpecular")
{
	BakedIbl ibl;
	BuildIbl(MakeConstantCube(16, 1.0f), MakeSmallIblDesc(), ibl);
	for (const core::Vec3 normal :
		 { core::Vec3{ 0, 1, 0 }, core::Vec3{ 0, -1, 0 }, core::Vec3{ 1, 0, 0 }, core::Normalize({ 1, 2, -3 }) })
	{
		CHECK(std::fabs(EvaluateSh(ibl, normal, 0) - 1.0f) < 0.02f); // radiance 1: albedo * 1
	}
	CHECK((ibl.m_SpecularMipCount == 4 && ibl.m_PrefilteredSpecular.size() == SpecularMipOffset(ibl, 4)));
	u32 notOne = 0;
	for (size_t i = 0; i < ibl.m_PrefilteredSpecular.size(); i += 4)
	{
		notOne += std::fabs(ibl.m_PrefilteredSpecular[i] - 1.0f) < 1e-3f ? 0u : 1u;
	}
	CHECK(notOne == 0);
}

TEST_CASE("BrdfTableIsAnEnergyBoundedSplitSum")
{
	BakedIbl ibl;
	BuildIbl(MakeConstantCube(4, 1.0f), MakeSmallIblDesc(), ibl);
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
	EnvironmentCube cube;
	RenderSkyToCube({}, 32, cube);
	BakedIbl ibl;
	BuildIbl(cube, MakeSmallIblDesc(), ibl);
	CHECK(EvaluateSh(ibl, { 0, 1, 0 }, 2) > EvaluateSh(ibl, { 0, -1, 0 }, 2)); // blue channel: sky versus ground
	// The prefiltered mirror mip reproduces the sky: straight up equals the sky colour there.
	const core::Vec3 sky = EvaluateSky({}, { 0, 1, 0 });
	u32 face = 2; // +Y
	const size_t center = (static_cast<size_t>(face) * 16 + 8) * 16 + 8;
	CHECK(std::fabs(ibl.m_PrefilteredSpecular[center * 4 + 2] - sky.z) < 0.2f);
	// Rougher mips are smoother: the sun's peak shrinks as roughness rises.
	f32 peak[4] = {};
	for (u32 mip = 0; mip < 4; ++mip)
	{
		const f32* texels = ibl.m_PrefilteredSpecular.data() + SpecularMipOffset(ibl, mip);
		const size_t count =
			static_cast<size_t>(CUBE_FACE_COUNT) * SpecularMipSize(ibl, mip) * SpecularMipSize(ibl, mip);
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
	EnvironmentCube cube;
	ConvertEquirectangularToCube(rgb.data(), width, height, 0.0f, 16, cube);
	const core::Vec3 up = SampleCube(cube, { 0, 1, 0 });
	const core::Vec3 down = SampleCube(cube, { 0, -1, 0 });
	const core::Vec3 side = SampleCube(cube, { 0, 0, -1 });
	CHECK((up.x > 0.8f && up.z < 0.2f));
	CHECK((down.z > 0.8f && down.x < 0.2f));
	CHECK(side.y > 0.5f);
}

TEST_CASE("HalfFloatConversionMatchesIeee")
{
	CHECK(FloatToHalf(1.0f) == 0x3c00);
	CHECK(FloatToHalf(0.5f) == 0x3800);
	CHECK(FloatToHalf(-2.0f) == 0xc000);
	CHECK(FloatToHalf(0.0f) == 0);
	CHECK(FloatToHalf(65504.0f) == 0x7bff); // the largest half
	CHECK(FloatToHalf(1.0e6f) == 0x7c00); // overflow: infinity
	CHECK(FloatToHalf(6.103515625e-5f) == 0x0400); // the smallest normal half
	CHECK(FloatToHalf(5.9604645e-8f) == 0x0001); // the smallest subnormal half
	CHECK(FloatToHalf(1.0e-9f) == 0); // below it: zero
}

TEST_CASE("Rg11B10PackingPutsRedLowAndRoundsEachChannel")
{
	// 1.0 is exponent 15 above 6 mantissa bits (red, green) or 5 (blue); red takes the low bits.
	CHECK(PackRg11B10(1.0f, 0.0f, 0.0f) == 0x3c0u);
	CHECK(PackRg11B10(0.0f, 1.0f, 0.0f) == 0x3c0u << 11);
	CHECK(PackRg11B10(0.0f, 0.0f, 1.0f) == 0x1e0u << 22);
	CHECK(PackRg11B10(1.0f, 0.5f, 2.0f) == (0x3c0u | (0x380u << 11) | (0x200u << 22)));
	// No sign and no NaN: both are 0.
	CHECK(PackRg11B10(-1.0f, -0.0f, std::numeric_limits<f32>::quiet_NaN()) == 0u);
	// Too bright stays finite: the largest number of each channel, also where only rounding would reach infinity.
	constexpr u32 LARGEST = 0x7bfu | (0x7bfu << 11) | (0x3dfu << 22);
	CHECK(PackRg11B10(65024.0f, 65024.0f, 64512.0f) == LARGEST);
	CHECK(PackRg11B10(1.0e6f, std::numeric_limits<f32>::infinity(), 65500.0f) == LARGEST);
	CHECK(PackRg11B10(65535.0f, 65400.0f, 65100.0f) == LARGEST);
	// Smallest normal (2^-14) and smallest subnormals (2^-20, blue 2^-19); far below them is 0.
	CHECK(PackRg11B10(6.103515625e-5f, 0.0f, 0.0f) == 0x40u);
	CHECK(PackRg11B10(9.5367431640625e-7f, 0.0f, 0.0f) == 1u);
	CHECK(PackRg11B10(0.0f, 0.0f, 1.9073486328125e-6f) == 1u << 22);
	CHECK(PackRg11B10(1.0e-9f, 1.0e-9f, 1.0e-9f) == 0u);
	// Nearest, ties to even: 1 + 1/128 and 1 + 3/128 lie halfway between two red values.
	CHECK(PackRg11B10(1.0078125f, 0.0f, 0.0f) == 0x3c0u);
	CHECK(PackRg11B10(1.0234375f, 0.0f, 0.0f) == 0x3c2u);
	CHECK(PackRg11B10(1.01f, 0.0f, 0.0f) == 0x3c1u);
	CHECK(PackRg11B10(0.0f, 0.0f, 1.015625f) == 0x1e0u << 22);
	// Rounding carries into the exponent: just under 2 becomes 2.
	CHECK(PackRg11B10(1.999f, 0.0f, 0.0f) == 0x400u);
}

TEST_CASE("ExrHeaderLargerThanTheImageLimitIsRefused")
{
	// A header alone: the attributes every OpenEXR file must have, with one half channel and no pixel data.
	const auto makeHeader = [](i32 width, i32 height)
	{
		std::vector<u8> bytes = { 0x76, 0x2f, 0x31, 0x01, 2, 0, 0, 0 }; // magic number, version 2, no flags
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
	CHECK(render::IsExrWithinPixelLimit(atTheLimit.data(), atTheLimit.size()));
	const std::vector<u8> oneRowMore = makeHeader(8192, 8193);
	CHECK(!render::IsExrWithinPixelLimit(oneRowMore.data(), oneRowMore.size()));

	const std::vector<u8> huge = makeHeader(100000, 100000);
	CHECK(!render::IsExrWithinPixelLimit(huge.data(), huge.size()));
	u32 width = 0;
	u32 height = 0;
	std::vector<f32> rgb;
	CHECK(!render::DecodeExrImage(huge.data(), huge.size(), width, height, rgb));
	CHECK(rgb.empty());

	CHECK(!render::IsExrWithinPixelLimit(nullptr, 0));
}
