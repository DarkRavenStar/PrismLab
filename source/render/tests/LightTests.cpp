// source/render/tests/LightTests.cpp
// Host-free tests of the direct light math: punctual attenuation and its range window, the spot cone ramp, the light table with
// stale handles, the shader packing, and the directional shadow fit (the bounding sphere lands inside the shadow volume, texel
// snapping makes the map translation stable).
#include <cmath>

#include <render/Lights.h>
#include <test/TestFramework.h>

using namespace render;

namespace
{
constexpr f32 TOLERANCE = 1e-5f;

bool Near(f32 a, f32 b, f32 tolerance = TOLERANCE)
{
    return std::fabs(a - b) <= tolerance;
}
}  // namespace

TEST_CASE(PunctualAttenuationIsInverseSquareWithoutRange)
{
    TEST_CHECK(Near(PunctualAttenuation(1.0f, 0.0f), 1.0f));
    TEST_CHECK(Near(PunctualAttenuation(2.0f, 0.0f), 0.25f));
    TEST_CHECK(Near(PunctualAttenuation(10.0f, 0.0f), 0.01f));
    TEST_CHECK(std::isfinite(PunctualAttenuation(0.0f, 0.0f)));  // the distance floor keeps the centre finite
}

TEST_CASE(PunctualAttenuationRangeWindowReachesZeroAtTheRange)
{
    const f32 range = 5.0f;
    TEST_CHECK(PunctualAttenuation(range, range) == 0.0f);
    TEST_CHECK(PunctualAttenuation(range * 2.0f, range) == 0.0f);
    // Near the light the window is almost 1, so the result is almost the pure inverse square.
    TEST_CHECK(Near(PunctualAttenuation(0.5f, range), 4.0f, 0.01f));
    // At half the range the window is (1 - 1/16)^2 = 0.87890625.
    TEST_CHECK(Near(PunctualAttenuation(2.5f, range), 0.87890625f / 6.25f));
    // Monotonic: farther is never brighter.
    f32 previous = PunctualAttenuation(0.5f, range);
    for (f32 distance = 0.75f; distance < range; distance += 0.25f)
    {
        const f32 current = PunctualAttenuation(distance, range);
        TEST_CHECK(current <= previous);
        previous = current;
    }
}

TEST_CASE(SpotConeIsOneInsideTheInnerAndZeroOutsideTheOuterCone)
{
    const f32 inner = 0.3f;
    const f32 outer = 0.6f;
    TEST_CHECK(Near(SpotConeAttenuation(1.0f, inner, outer), 1.0f));
    TEST_CHECK(Near(SpotConeAttenuation(std::cos(inner), inner, outer), 1.0f));
    TEST_CHECK(Near(SpotConeAttenuation(std::cos(outer), inner, outer), 0.0f));  // rounding may leave a tiny remainder
    TEST_CHECK(SpotConeAttenuation(std::cos(outer + 0.2f), inner, outer) == 0.0f);
    const f32 middle = SpotConeAttenuation(std::cos(0.45f), inner, outer);
    TEST_CHECK(middle > 0.0f && middle < 1.0f);
    // Monotonic across the ramp.
    TEST_CHECK(SpotConeAttenuation(std::cos(0.4f), inner, outer) > SpotConeAttenuation(std::cos(0.5f), inner, outer));
    // An inner angle equal to the outer one is a hard edge, not a division by zero.
    TEST_CHECK(std::isfinite(SpotConeAttenuation(std::cos(0.5f), 0.5f, 0.5f)));
}

TEST_CASE(LightIrradianceFollowsTheLightType)
{
    f32 rgb[3];
    const LightRecord sun = MakeDirectionalLight({ 0.0f, -1.0f, 0.0f }, 3.0f);
    TEST_CHECK(LightIrradianceAt(sun, { 100.0f, 0.0f, -7.0f }, rgb));
    TEST_CHECK(Near(rgb[0], 3.0f) && Near(rgb[1], 3.0f) && Near(rgb[2], 3.0f));  // lux does not fall off
    LightRecord point = MakePointLight({ 0.0f, 2.0f, 0.0f }, 8.0f);
    point.m_Color[0] = 1.0f;
    point.m_Color[1] = 0.5f;
    point.m_Color[2] = 0.0f;
    TEST_CHECK(LightIrradianceAt(point, { 0.0f, 0.0f, 0.0f }, rgb));
    TEST_CHECK(Near(rgb[0], 2.0f) && Near(rgb[1], 1.0f) && Near(rgb[2], 0.0f));  // 8 cd at 2 m = 2 lux
    const LightRecord spot = MakeSpotLight({ 0.0f, 2.0f, 0.0f }, { 0.0f, -1.0f, 0.0f }, 8.0f, 0.2f, 0.4f);
    TEST_CHECK(LightIrradianceAt(spot, { 0.0f, 0.0f, 0.0f }, rgb));
    TEST_CHECK(Near(rgb[0], 2.0f));
    TEST_CHECK(!LightIrradianceAt(spot, { 4.0f, 0.0f, 0.0f }, rgb));  // 63 degrees off the axis: outside the cone
    LightRecord off = sun;
    off.m_IsEnabled = false;
    TEST_CHECK(!LightIrradianceAt(off, { 0.0f, 0.0f, 0.0f }, rgb));
}

TEST_CASE(LightTableHandlesDetectStaleUse)
{
    LightTable table = CreateLightTable(2);
    const LightHandle first = AddLight(table, MakePointLight({}, 1.0f));
    const LightHandle second = AddLight(table, MakePointLight({}, 2.0f));
    TEST_REQUIRE(!core::IsInvalidHandle(first) && !core::IsInvalidHandle(second));
    TEST_CHECK(core::IsInvalidHandle(AddLight(table, MakePointLight({}, 3.0f))));  // full
    TEST_CHECK(LightCount(table) == 2);
    TEST_CHECK(RemoveLight(table, first));
    TEST_CHECK(!RemoveLight(table, first));  // stale
    TEST_CHECK(FindLight(table, first) == nullptr);
    const LightHandle reused = AddLight(table, MakePointLight({}, 4.0f));
    TEST_CHECK(reused.m_Index == first.m_Index && reused.m_Generation != first.m_Generation);
    TEST_CHECK(FindLight(table, first) == nullptr && FindLight(table, reused) != nullptr);
    ClearLights(table);
    TEST_CHECK(LightCount(table) == 0);
    DestroyLightTable(table);
}

TEST_CASE(PackLightsSkipsDisabledAndPicksOneShadowCaster)
{
    LightTable table = CreateLightTable();
    const LightHandle fill = AddLight(table, MakeDirectionalLight({ 1.0f, -1.0f, 0.0f }, 1.0f, false));
    LightRecord hidden = MakePointLight({ 0.0f, 1.0f, 0.0f }, 5.0f);
    hidden.m_IsEnabled = false;
    AddLight(table, hidden);
    const LightHandle sun = AddLight(table, MakeDirectionalLight({ 0.0f, -2.0f, 0.0f }, 4.0f, true));
    AddLight(table, MakeDirectionalLight({ 0.0f, -1.0f, 1.0f }, 2.0f, true));  // second caster: ignored
    ShaderLights packed;
    TEST_CHECK(PackLights(table, packed) == 3);
    TEST_CHECK(packed.m_ShadowCaster == sun);
    TEST_CHECK(packed.m_Lights[0].m_SpotScaleOffset[2] == 0.0f);
    TEST_CHECK(packed.m_Lights[1].m_SpotScaleOffset[2] == 1.0f);
    TEST_CHECK(packed.m_Lights[2].m_SpotScaleOffset[2] == 0.0f);
    TEST_CHECK(Near(packed.m_Lights[1].m_DirectionType[1], -1.0f));  // normalised on insert
    TEST_CHECK(Near(packed.m_Lights[1].m_ColorIntensity[0], 4.0f));
    TEST_CHECK(!(packed.m_ShadowCaster == fill));
    for (u32 i = 0; i < 2 * MAX_SHADER_LIGHTS; ++i)
    {
        AddLight(table, MakePointLight({}, 1.0f));
    }
    TEST_CHECK(PackLights(table, packed) == MAX_SHADER_LIGHTS);  // the constants hold a fixed number
    DestroyLightTable(table);
}

TEST_CASE(ShadowFitContainsTheBoundingSphere)
{
    const core::Sphere bounds = { { 1.0f, 2.0f, -3.0f }, 4.0f };
    const core::Vec3 direction = core::Normalize({ -0.4f, -1.0f, -0.3f });
    const ShadowFit fit = FitDirectionalShadow(direction, bounds, 1024);
    TEST_REQUIRE(fit.m_Resolution == 1024);
    TEST_CHECK(Near(fit.m_WorldUnitsPerTexel, 8.0f / 1024.0f));
    // Sample points on the sphere: every one is inside x, y in [-1, 1] and depth in [0, 1].
    const core::Vec3 axes[6] = { { 1, 0, 0 }, { -1, 0, 0 }, { 0, 1, 0 }, { 0, -1, 0 }, { 0, 0, 1 }, { 0, 0, -1 } };
    for (const core::Vec3& axis : axes)
    {
        const core::Vec3 ndc = core::ProjectPoint(fit.m_ViewProjection, bounds.m_Center + axis * bounds.m_Radius * 0.999f);
        TEST_CHECK(std::fabs(ndc.m_X) <= 1.0f && std::fabs(ndc.m_Y) <= 1.0f);
        TEST_CHECK(ndc.m_Z >= 0.0f && ndc.m_Z <= 1.0f);
    }
    // Depth increases away from the light.
    const core::Vec3 nearPoint = core::ProjectPoint(fit.m_ViewProjection, bounds.m_Center - direction * bounds.m_Radius);
    const core::Vec3 farPoint = core::ProjectPoint(fit.m_ViewProjection, bounds.m_Center + direction * bounds.m_Radius);
    TEST_CHECK(nearPoint.m_Z < farPoint.m_Z);
    // Casters between the light and the sphere (one radius in front) are still inside the depth range.
    const core::Vec3 caster = core::ProjectPoint(fit.m_ViewProjection, bounds.m_Center - direction * bounds.m_Radius * 1.9f);
    TEST_CHECK(caster.m_Z >= 0.0f);
    TEST_CHECK(Near(fit.m_DepthRange, bounds.m_Radius * (3.0f + SHADOW_DEPTH_MARGIN - 1.0f), 1e-3f));
}

TEST_CASE(ShadowFitSnapsToWholeTexels)
{
    const core::Vec3 direction = core::Normalize({ 0.3f, -1.0f, 0.2f });
    const u32 resolution = 512;
    const core::Sphere a = { { 0.0f, 0.0f, 0.0f }, 2.0f };
    const f32 texel = 2.0f * a.m_Radius / static_cast<f32>(resolution);
    // A point of the scene lands on the same texel grid phase wherever the sphere centre moves by less than a texel.
    const core::Vec3 probe = { 0.37f, 0.11f, -0.52f };
    const ShadowFit base = FitDirectionalShadow(direction, a, resolution);
    const core::Vec3 baseNdc = core::ProjectPoint(base.m_ViewProjection, probe);
    for (u32 step = 1; step < 8; ++step)
    {
        const core::Sphere moved = { { texel * 0.1f * static_cast<f32>(step), 0.0f, 0.0f }, 2.0f };
        const ShadowFit fit = FitDirectionalShadow(direction, moved, resolution);
        const core::Vec3 ndc = core::ProjectPoint(fit.m_ViewProjection, probe);
        // Within a texel the box has either not moved at all or moved by exactly whole texels.
        const f32 shiftInTexels = (ndc.m_X - baseNdc.m_X) * 0.5f * static_cast<f32>(resolution);
        TEST_CHECK(Near(shiftInTexels, std::round(shiftInTexels), 1e-2f));
        const f32 shiftInTexelsY = (ndc.m_Y - baseNdc.m_Y) * 0.5f * static_cast<f32>(resolution);
        TEST_CHECK(Near(shiftInTexelsY, std::round(shiftInTexelsY), 1e-2f));
    }
    // Degenerate input gives an empty fit.
    TEST_CHECK(FitDirectionalShadow({}, a, resolution).m_Resolution == 0);
    TEST_CHECK(FitDirectionalShadow(direction, { {}, 0.0f }, resolution).m_Resolution == 0);
    TEST_CHECK(FitDirectionalShadow(direction, a, 0).m_Resolution == 0);
}

TEST_CASE(OrthographicMapsTheBoxToTheClipCube)
{
    const core::Mat4 m = core::Orthographic(-2.0f, 6.0f, -1.0f, 3.0f, 1.0f, 11.0f);
    const core::Vec3 nearCorner = core::ProjectPoint(m, { -2.0f, -1.0f, -1.0f });
    const core::Vec3 farCorner = core::ProjectPoint(m, { 6.0f, 3.0f, -11.0f });
    TEST_CHECK(Near(nearCorner.m_X, -1.0f) && Near(nearCorner.m_Y, -1.0f) && Near(nearCorner.m_Z, 0.0f));
    TEST_CHECK(Near(farCorner.m_X, 1.0f) && Near(farCorner.m_Y, 1.0f) && Near(farCorner.m_Z, 1.0f));
}

#if defined(PRISMLAB_HAS_REFLECT)
#include <reflect/Json.h>
#include <reflect/Registry.h>

REFLECT_DECLARE_MODULE(prismlab_render_core);

// The light and shadow settings are reflected (metagen): the inspector reads their fields and they serialise to JSON.
TEST_CASE(LightAndShadowSettingsAreReflectedAndSerialise)
{
    reflect::Registry registry = reflect::MakeRegistry();
    REFLECT_MODULE_FUNCTION(prismlab_render_core)(registry);
    std::string errors;
    const bool isFinalized = reflect::FinalizeRegistry(registry, &errors);
    TEST_CHECK_MESSAGE(isFinalized, errors.c_str());
    TEST_REQUIRE(isFinalized);
    const reflect::TypeInfo* shadowType = reflect::TypeOf<ShadowSettings>(registry);
    const reflect::TypeInfo* lightType = reflect::TypeOf<LightRecord>(registry);
    TEST_REQUIRE(shadowType != nullptr && lightType != nullptr);
    TEST_CHECK(reflect::FindField(*shadowType, "m_NormalBiasTexels") != nullptr);
    TEST_CHECK(reflect::FindField(*lightType, "m_Intensity") != nullptr);
    ShadowSettings shadow;
    shadow.m_PcfRadius = 2;
    shadow.m_DepthBiasTexels = 3.5f;
    std::string text;
    reflect::WriteJson(text, &shadow, *shadowType);
    ShadowSettings restored;
    restored.m_PcfRadius = 0;
    TEST_REQUIRE(reflect::ReadJson(text, &restored, *shadowType).m_IsOk);
    TEST_CHECK(restored.m_PcfRadius == 2 && restored.m_DepthBiasTexels == 3.5f);
    LightRecord spot = MakeSpotLight({ 1.0f, 2.0f, 3.0f }, { 0.0f, -1.0f, 0.0f }, 40.0f, 0.2f, 0.5f, 12.0f);
    reflect::WriteJson(text, &spot, *lightType);
    LightRecord back;
    TEST_REQUIRE(reflect::ReadJson(text, &back, *lightType).m_IsOk);
    TEST_CHECK(back.m_Type == LightType::SPOT && back.m_Intensity == 40.0f && back.m_Range == 12.0f);
    TEST_CHECK(back.m_OuterConeAngle == 0.5f);
    TEST_CHECK(reflect::FindField(*lightType, "m_Position") == nullptr);  // Vec3 members are skipped, see Lights.h
}
#endif
