// source/render/Ibl.cpp
// CPU construction of the image based lighting data; see Ibl.h.
#include "Ibl.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace render
{
namespace
{
constexpr f32 TWO_PI = 2.0f * core::PI;

f32 Saturate(f32 value)
{
    return std::fmin(std::fmax(value, 0.0f), 1.0f);
}

f32 SmoothStep(f32 low, f32 high, f32 value)
{
    const f32 t = Saturate((value - low) / (high - low));
    return t * t * (3.0f - 2.0f * t);
}

core::Vec3 Mix(core::Vec3 a, core::Vec3 b, f32 t)
{
    return a * (1.0f - t) + b * t;
}

// Van der Corput radical inverse in base 2: with i / n it forms the Hammersley set, the low-discrepancy samples of the
// importance sampling (deterministic, so both backends get the same bytes).
f32 RadicalInverse(u32 bits)
{
    bits = (bits << 16u) | (bits >> 16u);
    bits = ((bits & 0x55555555u) << 1u) | ((bits & 0xAAAAAAAAu) >> 1u);
    bits = ((bits & 0x33333333u) << 2u) | ((bits & 0xCCCCCCCCu) >> 2u);
    bits = ((bits & 0x0F0F0F0Fu) << 4u) | ((bits & 0xF0F0F0F0u) >> 4u);
    bits = ((bits & 0x00FF00FFu) << 8u) | ((bits & 0xFF00FF00u) >> 8u);
    return static_cast<f32>(bits) * 2.3283064365386963e-10f;
}

// The half vector of the GGX distribution for sample (u1, u2) around the +Z axis, in tangent space.
core::Vec3 ImportanceSampleGgx(f32 u1, f32 u2, f32 alpha)
{
    const f32 phi = TWO_PI * u1;
    const f32 cosTheta = std::sqrt((1.0f - u2) / (1.0f + (alpha * alpha - 1.0f) * u2));
    const f32 sinTheta = std::sqrt(std::fmax(0.0f, 1.0f - cosTheta * cosTheta));
    return { sinTheta * std::cos(phi), sinTheta * std::sin(phi), cosTheta };
}

// A tangent frame around `normal`: tangent and bitangent out.
void TangentFrame(core::Vec3 normal, core::Vec3& tangent, core::Vec3& bitangent)
{
    const core::Vec3 up =
        std::fabs(normal.m_Y) < 0.999f ? core::Vec3{ 0.0f, 1.0f, 0.0f } : core::Vec3{ 1.0f, 0.0f, 0.0f };
    tangent = Normalize(Cross(up, normal));
    bitangent = Cross(normal, tangent);
}

void StoreTexel(std::vector<f32>& texels, u64 index, core::Vec3 value)
{
    texels[index * 4 + 0] = value.m_X;
    texels[index * 4 + 1] = value.m_Y;
    texels[index * 4 + 2] = value.m_Z;
    texels[index * 4 + 3] = 1.0f;
}

// Face and texel of a direction on a cube of `size`: the inverse of CubeDirection.
void CubeTexelFromDirection(core::Vec3 direction, u32 size, u32& face, u32& column, u32& row)
{
    const f32 ax = std::fabs(direction.m_X);
    const f32 ay = std::fabs(direction.m_Y);
    const f32 az = std::fabs(direction.m_Z);
    f32 u = 0.0f;
    f32 v = 0.0f;
    f32 major = 0.0f;
    if (ax >= ay && ax >= az)
    {
        major = ax;
        face = direction.m_X > 0.0f ? 0 : 1;
        u = direction.m_X > 0.0f ? -direction.m_Z : direction.m_Z;
        v = -direction.m_Y;
    }
    else if (ay >= az)
    {
        major = ay;
        face = direction.m_Y > 0.0f ? 2 : 3;
        u = direction.m_X;
        v = direction.m_Y > 0.0f ? direction.m_Z : -direction.m_Z;
    }
    else
    {
        major = az;
        face = direction.m_Z > 0.0f ? 4 : 5;
        u = direction.m_Z > 0.0f ? direction.m_X : -direction.m_X;
        v = -direction.m_Y;
    }
    const f32 fu = (u / major) * 0.5f + 0.5f;
    const f32 fv = (v / major) * 0.5f + 0.5f;
    const f32 last = static_cast<f32>(size - 1);
    column = static_cast<u32>(std::fmin(std::fmax(fu * static_cast<f32>(size), 0.0f), last));
    row = static_cast<u32>(std::fmin(std::fmax(fv * static_cast<f32>(size), 0.0f), last));
}

core::Vec3 ReadTexel(const std::vector<f32>& texels, u64 index)
{
    return { texels[index * 4], texels[index * 4 + 1], texels[index * 4 + 2] };
}

// Solid angle of one texel of a cube of `size` (u, v in -1..1 on the face plane).
f32 TexelSolidAngle(u32 column, u32 row, u32 size)
{
    const f32 inverse = 1.0f / static_cast<f32>(size);
    const f32 u = 2.0f * (static_cast<f32>(column) + 0.5f) * inverse - 1.0f;
    const f32 v = 2.0f * (static_cast<f32>(row) + 0.5f) * inverse - 1.0f;
    const f32 area = 4.0f * inverse * inverse;
    return area / std::pow(1.0f + u * u + v * v, 1.5f);
}

// One filtered specular mip: for every texel, GGX importance samples around the reflection direction (N = V = R).
void PrefilterMip(const EnvironmentCube& source, f32 roughness, u32 size, u32 sampleCount, f32* destination)
{
    const f32 alpha = roughness * roughness;
    for (u32 face = 0; face < CUBE_FACE_COUNT; ++face)
    {
        for (u32 row = 0; row < size; ++row)
        {
            for (u32 column = 0; column < size; ++column)
            {
                const core::Vec3 normal = CubeDirection(face, column, row, size);
                core::Vec3 tangent;
                core::Vec3 bitangent;
                TangentFrame(normal, tangent, bitangent);
                core::Vec3 sum = {};
                f32 weight = 0.0f;
                for (u32 i = 0; i < sampleCount; ++i)
                {
                    const core::Vec3 h = ImportanceSampleGgx
                    (
                        (static_cast<f32>(i) + 0.5f) / static_cast<f32>(sampleCount),
                        RadicalInverse(i),
                        alpha
                    );
                    const core::Vec3 half = tangent * h.m_X + bitangent * h.m_Y + normal * h.m_Z;
                    const core::Vec3 light = half * (2.0f * Dot(normal, half)) - normal;
                    const f32 normalDotLight = Dot(normal, light);
                    if (normalDotLight > 0.0f)
                    {
                        sum = sum + SampleCube(source, light) * normalDotLight;
                        weight += normalDotLight;
                    }
                }
                const core::Vec3 value = weight > 0.0f ? sum * (1.0f / weight) : SampleCube(source, normal);
                const u64 index = (static_cast<u64>(face) * size + row) * size + column;
                destination[index * 4 + 0] = value.m_X;
                destination[index * 4 + 1] = value.m_Y;
                destination[index * 4 + 2] = value.m_Z;
                destination[index * 4 + 3] = 1.0f;
            }
        }
    }
}

// Split-sum environment BRDF for one (NdotV, roughness): the scale and bias applied to F0.
void IntegrateBrdf(f32 normalDotView, f32 roughness, u32 sampleCount, f32& scale, f32& bias)
{
    const core::Vec3 view = { std::sqrt(1.0f - normalDotView * normalDotView), 0.0f, normalDotView };
    const f32 alpha = roughness * roughness;
    const f32 k = alpha * 0.5f;  // Smith-Schlick-GGX k for image based lighting
    f32 sumScale = 0.0f;
    f32 sumBias = 0.0f;
    for (u32 i = 0; i < sampleCount; ++i)
    {
        const core::Vec3 h =
            ImportanceSampleGgx((static_cast<f32>(i) + 0.5f) / static_cast<f32>(sampleCount), RadicalInverse(i), alpha);
        const core::Vec3 light = h * (2.0f * Dot(view, h)) - view;
        const f32 normalDotLight = Saturate(light.m_Z);
        const f32 normalDotHalf = Saturate(h.m_Z);
        const f32 viewDotHalf = Saturate(Dot(view, h));
        if (normalDotLight > 0.0f)
        {
            const f32 geometryLight = normalDotLight / (normalDotLight * (1.0f - k) + k);
            const f32 geometryView = normalDotView / (normalDotView * (1.0f - k) + k);
            const f32 visibility =
                geometryLight * geometryView * viewDotHalf / std::fmax(normalDotHalf * normalDotView, 1e-5f);
            const f32 fresnel = std::pow(1.0f - viewDotHalf, 5.0f);
            sumScale += (1.0f - fresnel) * visibility;
            sumBias += fresnel * visibility;
        }
    }
    scale = sumScale / static_cast<f32>(sampleCount);
    bias = sumBias / static_cast<f32>(sampleCount);
}
}  // namespace

core::Vec3 EvaluateSky(const SkyDesc& sky, core::Vec3 direction)
{
    const f32 up = direction.m_Y;
    const core::Vec3 horizon = Vec3Of(sky.m_Horizon);
    const core::Vec3 color = up >= 0.0f ? Mix(horizon, Vec3Of(sky.m_Zenith), std::pow(Saturate(up), 0.5f))
                                        : Mix(horizon, Vec3Of(sky.m_Ground), SmoothStep(0.0f, 0.3f, -up));
    const f32 angle = std::acos(std::fmin(std::fmax(Dot(direction, Normalize(Vec3Of(sky.m_SunDirection))), -1.0f), 1.0f));
    const f32 sun = 1.0f - SmoothStep(sky.m_SunAngularRadius, 2.0f * sky.m_SunAngularRadius, angle);
    return color + Vec3Of(sky.m_SunRadiance) * sun;
}

core::Vec3 CubeDirection(u32 face, u32 column, u32 row, u32 size)
{
    const f32 u = 2.0f * (static_cast<f32>(column) + 0.5f) / static_cast<f32>(size) - 1.0f;
    const f32 v = 2.0f * (static_cast<f32>(row) + 0.5f) / static_cast<f32>(size) - 1.0f;
    core::Vec3 d = {};
    switch (face)
    {
        case 0:
            d = { 1.0f, -v, -u };
            break;
        case 1:
            d = { -1.0f, -v, u };
            break;
        case 2:
            d = { u, 1.0f, v };
            break;
        case 3:
            d = { u, -1.0f, -v };
            break;
        case 4:
            d = { u, -v, 1.0f };
            break;
        default:
            d = { -u, -v, -1.0f };
            break;
    }
    return Normalize(d);
}

core::Vec3 SampleCube(const EnvironmentCube& cube, core::Vec3 direction)
{
    u32 face = 0;
    u32 column = 0;
    u32 row = 0;
    CubeTexelFromDirection(direction, cube.m_Size, face, column, row);
    return ReadTexel(cube.m_Rgba, (static_cast<u64>(face) * cube.m_Size + row) * cube.m_Size + column);
}

void RenderSkyToCube(const SkyDesc& sky, u32 size, EnvironmentCube& cube)
{
    cube.m_Size = size;
    cube.m_Rgba.assign(static_cast<size_t>(CUBE_FACE_COUNT) * size * size * 4, 1.0f);
    for (u32 face = 0; face < CUBE_FACE_COUNT; ++face)
    {
        for (u32 row = 0; row < size; ++row)
        {
            for (u32 column = 0; column < size; ++column)
            {
                StoreTexel
                (
                    cube.m_Rgba,
                    (static_cast<u64>(face) * size + row) * size + column,
                    EvaluateSky(sky, CubeDirection(face, column, row, size))
                );
            }
        }
    }
}

void ConvertEquirectangularToCube(
    const f32* rgb,
    u32 width,
    u32 height,
    f32 yawRadians,
    u32 size,
    EnvironmentCube& cube
)
{
    cube.m_Size = size;
    cube.m_Rgba.assign(static_cast<size_t>(CUBE_FACE_COUNT) * size * size * 4, 1.0f);
    const f32 cosYaw = std::cos(-yawRadians);
    const f32 sinYaw = std::sin(-yawRadians);
    const i32 w = static_cast<i32>(width);
    for (u32 face = 0; face < CUBE_FACE_COUNT; ++face)
    {
        for (u32 row = 0; row < size; ++row)
        {
            for (u32 column = 0; column < size; ++column)
            {
                core::Vec3 d = CubeDirection(face, column, row, size);
                d = { cosYaw * d.m_X + sinYaw * d.m_Z, d.m_Y, -sinYaw * d.m_X + cosYaw * d.m_Z };
                const f32 u = std::atan2(d.m_X, -d.m_Z) / TWO_PI + 0.5f;
                const f32 v = 0.5f - std::asin(std::fmin(std::fmax(d.m_Y, -1.0f), 1.0f)) / core::PI;
                // Bilinear lookup, wrapping around in longitude.
                const f32 x = u * static_cast<f32>(width) - 0.5f;
                const f32 y =
                    std::fmin(std::fmax(v * static_cast<f32>(height) - 0.5f, 0.0f), static_cast<f32>(height - 1));
                const i32 x0 = static_cast<i32>(std::floor(x));
                const i32 y0 = static_cast<i32>(std::floor(y));
                const i32 y1 = std::min(y0 + 1, static_cast<i32>(height) - 1);
                const f32 fx = x - static_cast<f32>(x0);
                const f32 fy = y - static_cast<f32>(y0);
                core::Vec3 value = {};
                for (u32 corner = 0; corner < 4; ++corner)
                {
                    const i32 cx = ((x0 + static_cast<i32>(corner & 1u)) % w + w) % w;
                    const i32 cy = (corner & 2u) ? y1 : y0;
                    const f32 weight = ((corner & 1u) ? fx : 1.0f - fx) * ((corner & 2u) ? fy : 1.0f - fy);
                    const f32* pixel = rgb + (static_cast<size_t>(cy) * width + static_cast<size_t>(cx)) * 3;
                    value = value + core::Vec3{ pixel[0], pixel[1], pixel[2] } * weight;
                }
                StoreTexel(cube.m_Rgba, (static_cast<u64>(face) * size + row) * size + column, value);
            }
        }
    }
}

void EvaluateShBasis(core::Vec3 direction, f32 (&basis)[SH_COEFFICIENT_COUNT])
{
    basis[0] = 0.282095f;
    basis[1] = 0.488603f * direction.m_Y;
    basis[2] = 0.488603f * direction.m_Z;
    basis[3] = 0.488603f * direction.m_X;
    basis[4] = 1.092548f * direction.m_X * direction.m_Y;
    basis[5] = 1.092548f * direction.m_Y * direction.m_Z;
    basis[6] = 0.315392f * (3.0f * direction.m_Z * direction.m_Z - 1.0f);
    basis[7] = 1.092548f * direction.m_X * direction.m_Z;
    basis[8] = 0.546274f * (direction.m_X * direction.m_X - direction.m_Y * direction.m_Y);
}

u16 FloatToHalf(f32 value)
{
    u32 bits;
    std::memcpy(&bits, &value, sizeof bits);
    const u32 sign = (bits >> 16) & 0x8000u;
    const i32 exponent = static_cast<i32>((bits >> 23) & 0xffu) - 127 + 15;
    u32 mantissa = bits & 0x7fffffu;
    if (((bits >> 23) & 0xffu) == 0xffu)  // infinity or NaN
    {
        return static_cast<u16>(sign | 0x7c00u | (mantissa != 0 ? 0x200u : 0u));
    }
    if (exponent >= 31)
    {
        return static_cast<u16>(sign | 0x7c00u);
    }
    if (exponent <= 0)
    {
        if (exponent < -10)
        {
            return static_cast<u16>(sign);
        }
        mantissa |= 0x800000u;  // a subnormal half: shift the implicit one in
        const u32 shift = static_cast<u32>(14 - exponent);
        const u32 half = mantissa >> shift;
        const u32 remainder = mantissa & ((1u << shift) - 1u);
        const u32 halfway = 1u << (shift - 1u);
        return static_cast<u16>
        (
            sign | (half + ((remainder > halfway || (remainder == halfway && (half & 1u))) ? 1u : 0u))
        );
    }
    u32 half = sign | (static_cast<u32>(exponent) << 10) | (mantissa >> 13);
    const u32 remainder = mantissa & 0x1fffu;
    half += (remainder > 0x1000u || (remainder == 0x1000u && (half & 1u))) ? 1u : 0u;  // may carry into the exponent
    return static_cast<u16>(half);
}

u32 SpecularMipSize(const PrecomputedEnvironmentLighting& ibl, u32 mip)
{
    return std::max(1u, ibl.m_SpecularSize >> mip);
}

u64 SpecularMipOffset(const PrecomputedEnvironmentLighting& ibl, u32 mip)
{
    u64 offset = 0;
    for (u32 i = 0; i < mip; ++i)
    {
        const u64 size = SpecularMipSize(ibl, i);
        offset += static_cast<u64>(CUBE_FACE_COUNT) * size * size * 4;
    }
    return offset;
}

void BuildEnvironmentLighting(const EnvironmentCube& source, const IblDesc& desc, PrecomputedEnvironmentLighting& out)
{
    out = PrecomputedEnvironmentLighting{};
    // Diffuse: project the radiance onto the 9 SH basis functions (weighted by solid angle), then fold in the cosine lobe
    // (A0 = pi, A1 = 2 pi / 3, A2 = pi / 4) and the Lambert 1 / pi, so the shader only evaluates sum(c_i * basis_i(n)).
    f32 projected[SH_COEFFICIENT_COUNT][3] = {};
    for (u32 face = 0; face < CUBE_FACE_COUNT; ++face)
    {
        for (u32 row = 0; row < source.m_Size; ++row)
        {
            for (u32 column = 0; column < source.m_Size; ++column)
            {
                const core::Vec3 direction = CubeDirection(face, column, row, source.m_Size);
                const u64 index = (static_cast<u64>(face) * source.m_Size + row) * source.m_Size + column;
                const core::Vec3 radiance = ReadTexel(source.m_Rgba, index);
                const f32 weight = TexelSolidAngle(column, row, source.m_Size);
                f32 basis[SH_COEFFICIENT_COUNT];
                EvaluateShBasis(direction, basis);
                for (u32 i = 0; i < SH_COEFFICIENT_COUNT; ++i)
                {
                    projected[i][0] += radiance.m_X * basis[i] * weight;
                    projected[i][1] += radiance.m_Y * basis[i] * weight;
                    projected[i][2] += radiance.m_Z * basis[i] * weight;
                }
            }
        }
    }
    const f32 lobe[SH_COEFFICIENT_COUNT] = {
        core::PI,        2.0f * core::PI / 3.0f, 2.0f * core::PI / 3.0f, 2.0f * core::PI / 3.0f, core::PI / 4.0f,
        core::PI / 4.0f, core::PI / 4.0f,        core::PI / 4.0f,        core::PI / 4.0f,
    };
    for (u32 i = 0; i < SH_COEFFICIENT_COUNT; ++i)
    {
        for (u32 c = 0; c < 3; ++c)
        {
            out.m_DiffuseLightCoefficients[i][c] = projected[i][c] * lobe[i] / core::PI;
        }
    }
    // Specular: mip 0 is the mirror (the source resampled), the others are GGX-filtered for rising roughness.
    out.m_SpecularSize = desc.m_SpecularSize;
    out.m_SpecularMipCount = std::max(1u, desc.m_SpecularMipCount);
    out.m_PrefilteredSpecular.assign(SpecularMipOffset(out, out.m_SpecularMipCount), 0.0f);
    for (u32 mip = 0; mip < out.m_SpecularMipCount; ++mip)
    {
        const f32 roughness =
            out.m_SpecularMipCount > 1 ? static_cast<f32>(mip) / static_cast<f32>(out.m_SpecularMipCount - 1) : 0.0f;
        PrefilterMip
        (
            source,
            roughness,
            SpecularMipSize(out, mip),
            roughness == 0.0f ? 1u : desc.m_SpecularSampleCount,
            out.m_PrefilteredSpecular.data() + SpecularMipOffset(out, mip)
        );
    }
    // The BRDF table: row = NdotV, column = roughness, texel centres.
    out.m_LutSize = desc.m_LutSize;
    out.m_ReflectionLookupTable.assign(static_cast<size_t>(desc.m_LutSize) * desc.m_LutSize * 2, 0.0f);
    for (u32 row = 0; row < desc.m_LutSize; ++row)
    {
        const f32 normalDotView = std::fmax((static_cast<f32>(row) + 0.5f) / static_cast<f32>(desc.m_LutSize), 1e-3f);
        for (u32 column = 0; column < desc.m_LutSize; ++column)
        {
            const f32 roughness =
                std::fmax((static_cast<f32>(column) + 0.5f) / static_cast<f32>(desc.m_LutSize), 0.02f);
            f32 scale = 0.0f;
            f32 bias = 0.0f;
            IntegrateBrdf(normalDotView, roughness, desc.m_BrdfLutSampleCount, scale, bias);
            out.m_ReflectionLookupTable[(static_cast<size_t>(row) * desc.m_LutSize + column) * 2 + 0] = scale;
            out.m_ReflectionLookupTable[(static_cast<size_t>(row) * desc.m_LutSize + column) * 2 + 1] = bias;
        }
    }
}
}  // namespace render
