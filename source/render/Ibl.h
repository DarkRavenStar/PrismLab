// source/render/Ibl.h
// Image based lighting data, built on the CPU (host-free, deterministic, the same bytes feed Direct3D 12 and Vulkan):
//   * a source environment as a cube map of linear radiance, from a procedural sky or an equirectangular .hdr image;
//   * diffuse irradiance as 9 spherical-harmonics coefficients (the shader evaluates a quadratic polynomial, no texture);
//   * a specular cube map prefiltered with the GGX distribution, one roughness per mip level (importance sampling);
//   * the split-sum BRDF lookup table (scale and bias of F0 over NdotV and roughness).
// Cube faces follow the Direct3D/Vulkan order +X -X +Y -Y +Z -Z, texel row 0 on top; CubeDirection() is the one place that
// defines which direction a texel stands for, and the shaders sample with that same direction.
#pragma once

#include <vector>

#include <core/BasicTypes.h>
#include <core/Math.h>
#include <reflect/MetaTags.h>

namespace render
{
constexpr u32 CUBE_FACE_COUNT = 6;
constexpr u32 SH_COEFFICIENT_COUNT = 9;

// Linear RGB radiance of a simple sky: zenith/horizon/ground gradient plus a soft sun disc.
struct SkyDesc
{
    core::Vec3 m_Zenith = { 0.10f, 0.25f, 0.60f };
    core::Vec3 m_Horizon = { 0.65f, 0.75f, 0.90f };
    core::Vec3 m_Ground = { 0.12f, 0.10f, 0.08f };
    core::Vec3 m_SunDirection = { 0.4f, 0.7f, 0.3f };  // towards the sun; normalised on use
    core::Vec3 m_SunRadiance = { 40.0f, 36.0f, 30.0f };
    f32 m_SunAngularRadius = 0.12f;  // radians; the disc fades out over the same width again
};

core::Vec3 EvaluateSky(const SkyDesc& sky, core::Vec3 direction);

// Linear radiance in 6 faces of size x size texels, 4 floats per texel (alpha unused, 1).
struct EnvironmentCube
{
    u32 m_Size = 0;
    std::vector<f32> m_Rgba;  // face-major: ((face * size + row) * size + column) * 4
};

// The direction the centre of texel (column, row) of `face` looks along, normalised.
core::Vec3 CubeDirection(u32 face, u32 column, u32 row, u32 size);

// Nearest-texel lookup of the radiance seen along `direction`.
core::Vec3 SampleCube(const EnvironmentCube& cube, core::Vec3 direction);

void RenderSkyToCube(const SkyDesc& sky, u32 size, EnvironmentCube& cube);

// Equirectangular image (3 floats per pixel, row 0 on top, longitude 0 at the image centre looking down -Z, like most HDRI
// files) to a cube map; `yawRadians` turns the environment around the up (+Y) axis.
void ConvertEquirectangularToCube
(
    const f32* rgb,
    u32 width,
    u32 height,
    f32 yawRadians,
    u32 size,
    EnvironmentCube& cube
);

META_STRUCT(inspect)
struct IblDesc
{
    META_PROPERTY(min = 4, max = 1024, tooltip = "Edge of mip 0 of the specular cube")
    u32 m_SpecularSize = 64;  // edge of mip 0 of the specular cube
    META_PROPERTY(min = 1, max = 12, tooltip = "Mip i is prefiltered for roughness i / (count - 1)")
    u32 m_SpecularMipCount = 6;  // mip i is prefiltered for roughness i / (m_SpecularMips - 1)
    META_PROPERTY(min = 1, max = 4096, tooltip = "GGX importance samples per texel")
    u32 m_SpecularSampleCount = 96;  // GGX importance samples per texel
    META_PROPERTY(min = 4, max = 1024, tooltip = "Edge of the BRDF lookup table")
    u32 m_LutSize = 64;
    META_PROPERTY(min = 1, max = 4096, tooltip = "Samples per texel of the BRDF lookup table")
    u32 m_BrdfLutSampleCount = 128;
};

struct BakedIbl
{
    // E(n) / pi for the cosine lobe: radiance * albedo = albedo * sum(m_Sh[i] * basis_i(n)); rgb in xyz, w unused.
    f32 m_ShIrradiance[SH_COEFFICIENT_COUNT][4] = {};
    u32 m_SpecularSize = 0;
    u32 m_SpecularMipCount = 0;
    std::vector<f32> m_PrefilteredSpecular;  // mips in order, each CUBE_FACE_COUNT * size * size texels of 4 floats
    u32 m_LutSize = 0;
    std::vector<f32> m_BrdfLut;  // row = NdotV (0..1), column = roughness (0..1), 2 floats: scale, bias
};

// Evaluates the 9 real SH basis functions for a unit direction.
void EvaluateShBasis(core::Vec3 direction, f32 (&basis)[SH_COEFFICIENT_COUNT]);

// Builds irradiance SH, prefiltered specular mips and the BRDF table from `source`.
void BuildIbl(const EnvironmentCube& source, const IblDesc& desc, BakedIbl& out);

// IEEE half precision (round to nearest even, saturates to infinity, flushes values below the smallest half to zero) for
// uploading the float tables as RGBA16F textures.
u16 FloatToHalf(f32 value);

// Offset in floats of mip `mip` inside BakedIbl::m_Specular, and its edge in texels.
u64 SpecularMipOffset(const BakedIbl& ibl, u32 mip);
u32 SpecularMipSize(const BakedIbl& ibl, u32 mip);
}  // namespace render
