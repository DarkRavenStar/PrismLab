// source/render/tests/IblTests.cpp
// Host-free tests of the image based lighting construction: cube addressing, the SH irradiance of a constant and of a sky
// environment, the prefiltered specular mips, the BRDF table and the equirectangular conversion.
#include <cmath>
#include <vector>

#include <render/Ibl.h>
#include <test/TestFramework.h>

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

f32 EvaluateSh(const PrecomputedEnvironmentLighting& ibl, core::Vec3 normal, u32 channel)
{
    f32 basis[SH_COEFFICIENT_COUNT];
    EvaluateShBasis(normal, basis);
    f32 sum = 0.0f;
    for (u32 i = 0; i < SH_COEFFICIENT_COUNT; ++i)
    {
        sum += ibl.m_DiffuseLightCoefficients[i][channel] * basis[i];
    }
    return sum;
}

IblDesc MakeSmallIblDesc()
{
    return { .m_SpecularSize = 16,
             .m_SpecularMipCount = 4,
             .m_SpecularSampleCount = 64,
             .m_LutSize = 16,
             .m_BrdfLutSampleCount = 64 };
}
}  // namespace

TEST_CASE(CubeTexelAndDirectionAreInverse)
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
                wrong += static_cast<u32>(found.m_X) == (face * SIZE + row) * SIZE + column ? 0u : 1u;
            }
        }
    }
    TEST_CHECK(wrong == 0);
    // The face order is +X -X +Y -Y +Z -Z.
    TEST_CHECK(CubeDirection(0, SIZE / 2, SIZE / 2, SIZE).m_X > 0.9f);
    TEST_CHECK(CubeDirection(3, SIZE / 2, SIZE / 2, SIZE).m_Y < -0.9f);
    TEST_CHECK(CubeDirection(5, SIZE / 2, SIZE / 2, SIZE).m_Z < -0.9f);
}

TEST_CASE(ConstantEnvironmentGivesConstantIrradianceAndSpecular)
{
    PrecomputedEnvironmentLighting ibl;
    BuildEnvironmentLighting(MakeConstantCube(16, 1.0f), MakeSmallIblDesc(), ibl);
    for (const core::Vec3 normal :
         { core::Vec3{ 0, 1, 0 }, core::Vec3{ 0, -1, 0 }, core::Vec3{ 1, 0, 0 }, core::Normalize({ 1, 2, -3 }) })
    {
        TEST_CHECK(std::fabs(EvaluateSh(ibl, normal, 0) - 1.0f) < 0.02f);  // radiance 1: albedo * 1
    }
    TEST_CHECK(ibl.m_SpecularMipCount == 4 && ibl.m_PrefilteredSpecular.size() == SpecularMipOffset(ibl, 4));
    u32 notOne = 0;
    for (size_t i = 0; i < ibl.m_PrefilteredSpecular.size(); i += 4)
    {
        notOne += std::fabs(ibl.m_PrefilteredSpecular[i] - 1.0f) < 1e-3f ? 0u : 1u;
    }
    TEST_CHECK(notOne == 0);
}

TEST_CASE(BrdfTableIsAnEnergyBoundedSplitSum)
{
    PrecomputedEnvironmentLighting ibl;
    BuildEnvironmentLighting(MakeConstantCube(4, 1.0f), MakeSmallIblDesc(), ibl);
    const u32 size = ibl.m_LutSize;
    for (u32 i = 0; i < size * size; ++i)
    {
        const f32 scale = ibl.m_ReflectionLookupTable[i * 2];
        const f32 bias = ibl.m_ReflectionLookupTable[i * 2 + 1];
        TEST_CHECK(scale >= 0.0f && bias >= 0.0f && scale + bias <= 1.05f);
    }
    // Smooth surface seen head-on: almost all reflected energy goes through the scale term.
    TEST_CHECK(ibl.m_ReflectionLookupTable[((size - 1) * size + 0) * 2] > 0.9f);
    // A rough surface seen at a grazing angle gains much more through the bias term than a smooth one head-on.
    TEST_CHECK(ibl.m_ReflectionLookupTable[(0 * size + (size - 1)) * 2 + 1] > ibl.m_ReflectionLookupTable[((size - 1) * size + 0) * 2 + 1]);
}

TEST_CASE(SkyIrradianceIsBrighterTowardsTheSkyThanTowardsTheGround)
{
    EnvironmentCube cube;
    RenderSkyToCube({}, 32, cube);
    PrecomputedEnvironmentLighting ibl;
    BuildEnvironmentLighting(cube, MakeSmallIblDesc(), ibl);
    TEST_CHECK(EvaluateSh(ibl, { 0, 1, 0 }, 2) > EvaluateSh(ibl, { 0, -1, 0 }, 2));  // blue channel: sky versus ground
    // The prefiltered mirror mip reproduces the sky: straight up equals the sky colour there.
    const core::Vec3 sky = EvaluateSky({}, { 0, 1, 0 });
    u32 face = 2;  // +Y
    const size_t center = (static_cast<size_t>(face) * 16 + 8) * 16 + 8;
    TEST_CHECK(std::fabs(ibl.m_PrefilteredSpecular[center * 4 + 2] - sky.m_Z) < 0.2f);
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
    TEST_CHECK(peak[0] > peak[1] && peak[1] > peak[2] && peak[2] > peak[3]);
}

TEST_CASE(EquirectangularImageBecomesACubeThatSeesTheSameDirections)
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
    TEST_CHECK(up.m_X > 0.8f && up.m_Z < 0.2f);
    TEST_CHECK(down.m_Z > 0.8f && down.m_X < 0.2f);
    TEST_CHECK(side.m_Y > 0.5f);
}

TEST_CASE(HalfFloatConversionMatchesIeee)
{
    TEST_CHECK(FloatToHalf(1.0f) == 0x3c00);
    TEST_CHECK(FloatToHalf(0.5f) == 0x3800);
    TEST_CHECK(FloatToHalf(-2.0f) == 0xc000);
    TEST_CHECK(FloatToHalf(0.0f) == 0);
    TEST_CHECK(FloatToHalf(65504.0f) == 0x7bff);  // the largest half
    TEST_CHECK(FloatToHalf(1.0e6f) == 0x7c00);  // overflow: infinity
    TEST_CHECK(FloatToHalf(6.103515625e-5f) == 0x0400);  // the smallest normal half
    TEST_CHECK(FloatToHalf(5.9604645e-8f) == 0x0001);  // the smallest subnormal half
    TEST_CHECK(FloatToHalf(1.0e-9f) == 0);  // below it: zero
}
