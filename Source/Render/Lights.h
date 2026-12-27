// Source/Render/Lights.h
// Direct lights (host-free): the light table, the glTF KHR_lights_punctual light math (attenuation, cone), the packing the shaders
// read, and the fit of a directional light's shadow map to a bounding sphere. The GPU side is in ModelViewer.h and
// Shaders/PBRLighting.hlsli; this file is tested on every compiler (Tests/LightTests.cpp).
//
// Units follow glTF: directional lights in lux (lm/m^2), point and spot lights in candela (lm/sr), colour linear RGBA (alpha unused).
// The shader treats lux as irradiance on a surface facing the light, so a Lambert surface of albedo a returns a * lux / pi *
// N.L, exactly like the image based diffuse term (whose SH coefficients are irradiance / pi). Exposure is applied later, by
// the post pass (Shaders/Post.hlsl).
//
// Usage:
//   LightTable lights = CreateLightTable();
//   LightHandle sun = AddLight(lights, MakeDirectionalLight({ -0.4f, -1.0f, -0.3f }, 3.0f));
//   ShaderLights packed;  PackLights(lights, packed);                 // what the fragment constants hold
//   const ShadowFit fit = FitDirectionalShadow(direction, boundingSphere, 2048);   // light view-projection, texel snapped

#pragma once

#include <cstddef>

#include "Core/BasicTypes.h"
#include "Core/HandlePool.h"
#include "Core/Math.h"
#include "Reflect/MetaTags.h"

namespace render
{
	// ------------------------------------------------------------------------------------------------ named values
	inline constexpr u32 MAX_LIGHTS = 64; // capacity of the table
	// lights the fragment constants carry (the first enabled ones, table order)
	inline constexpr u32 MAX_SHADER_LIGHTS = 8;
	inline constexpr f32 DEFAULT_SPOT_OUTER_CONE = 0.78539816f; // glTF default: pi / 4
	inline constexpr f32 DEFAULT_SPOT_INNER_CONE = 0.0f; // glTF default
	inline constexpr u32 DEFAULT_SHADOW_RESOLUTION = 2048;
	// one texel of the map is the room the centre snapping needs
	inline constexpr u32 MIN_SHADOW_FIT_RESOLUTION = 2;
	// KHR_lights_punctual reference: keeps 1 / (cos inner - cos outer) finite
	inline constexpr f32 MIN_CONE_COSINE_RANGE = 0.001f;
	// distance floor of the inverse-square term, in metres (point lights are not singular)
	inline constexpr f32 MIN_LIGHT_DISTANCE = 0.01f;
	// the same floor in radii of the model, for models small enough that a centimetre is far
	inline constexpr f32 MIN_LIGHT_DISTANCE_RADII = 0.01f;
	// the shadow volume reaches this many radii in front of the bounding sphere
	inline constexpr f32 SHADOW_DEPTH_MARGIN = 1.0f;

	META_ENUM()
	enum class LightType : u8
	{
		DIRECTIONAL,
		POINT,
		SPOT,
	};

	// One light. A directional light has no position; a point light has no direction.
	// Packed to 64 bytes in four 16-byte rows (no member crosses a row): colour; position + intensity; direction + range; the cone
	// angles, the three flags and one explicit padding word. The member order is the layout: change both together.
	META_STRUCT(inspect)

	struct LightRecord
	{
		f32 m_Color[4] = { 1.0f, 1.0f, 1.0f, 1.0f }; // linear RGBA, alpha unused

		// core::Vec3 is not a reflected type yet (Source/Core has no metagen target): position and direction stay out of the tables.
		META_PROPERTY(skip)
		core::Vec3 m_Position;

		f32 m_Intensity = 1.0f; // lux (directional) or candela (point, spot)

		// the way the light travels (glTF: local -Z of the node)
		META_PROPERTY(skip)
		core::Vec3 m_Direction = { 0.0f, -1.0f, 0.0f };

		f32 m_Range = 0.0f; // metres, 0 = unlimited (pure inverse square)
		f32 m_InnerConeAngle = DEFAULT_SPOT_INNER_CONE; // radians from the axis
		f32 m_OuterConeAngle = DEFAULT_SPOT_OUTER_CONE;
		LightType m_Type = LightType::DIRECTIONAL;
		bool m_IsEnabled = true;
		// honoured for directional lights (the first one that asks wins)
		bool m_CastsShadow = false;

		META_PROPERTY(skip)
		u8 m_Padding = 0; // keeps the record at 64 bytes (rows of 16)

		META_PROPERTY(skip)
		u32 m_ReservedWord = 0; // fills the fourth row
	};

	static_assert(sizeof(LightRecord) == 64, "four 16-byte rows");
	static_assert(offsetof(LightRecord, m_Position) == 16, "position starts the second row");
	static_assert(offsetof(LightRecord, m_Direction) == 32, "direction starts the third row");
	static_assert(offsetof(LightRecord, m_InnerConeAngle) == 48, "cone angles and flags in the fourth row");

	using LightHandle = core::Handle<LightRecord>;

	struct LightTable
	{
		core::HandlePool<LightRecord> m_Pool;
	};

	LightTable CreateLightTable(u32 capacity = MAX_LIGHTS, core::Allocator allocator = core::HeapAllocator());

	void DestroyLightTable(LightTable& table);

	LightHandle AddLight(LightTable& table, const LightRecord& light); // null handle when full

	bool RemoveLight(LightTable& table, LightHandle handle); // false for a stale handle

	// Returns null for a stale handle; the pointer refers to storage owned by the table.
	LightRecord* FindLight(LightTable& table, LightHandle handle);

	void ClearLights(LightTable& table);

	u32 LightCount(const LightTable& table);

	// direction points along the light's travel; the returned direction is normalized, or zero for a zero input.
	LightRecord MakeDirectionalLight(core::Vec3 direction, f32 lux, bool castsShadow = true);

	// A directional light that matches a disc of radiance `radiance` (linear RGB, as in IBL.h SkyDesc) seen under `angularRadius`
	// radians: illuminance = radiance x solid angle of the disc. `towardsSun` points from the surface to the sun.
	LightRecord MakeSunLight(core::Vec3 towardsSun, core::Vec3 radiance, f32 angularRadius, bool castsShadow = true);

	LightRecord MakePointLight(core::Vec3 position, f32 candela, f32 range = 0.0f);

	// direction points along the light's travel; cone angles are in radians and range is in metres (0 means unlimited).
	LightRecord MakeSpotLight
	(
		core::Vec3 position,
		core::Vec3 direction,
		f32 candela,
		f32 innerAngle,
		f32 outerAngle,
		f32 range = 0.0f
	);

	// ------------------------------------------------------------------------------------------------ light math
	// KHR_lights_punctual range window: 1 / d^2 times clamp(1 - (d / range)^4, 0, 1). range <= 0 means unlimited.
	f32 PunctualAttenuation(f32 distance, f32 range);

	// KHR_lights_punctual spot cone: 0 outside the outer cone, 1 inside the inner cone, between them the squared linear ramp of the
	// reference implementation. `cosAngle` is the cosine of the angle between the spot axis and the direction from the light to the point.
	f32 SpotConeAttenuation(f32 cosAngle, f32 innerAngle, f32 outerAngle);

	// What a light delivers at `point` before the BRDF and N.L: lux for a directional light, candela x attenuation x cone for the
	// others, times the colour, in `rgb`. False when the light is disabled or reaches nothing.
	bool LightIrradianceAt(const LightRecord& light, core::Vec3 point, f32 (&rgb)[3]);

	// ------------------------------------------------------------------------------------------------ shader packing
	// One light as the fragment constants hold it (4 float4, 64 bytes; PBRLighting.hlsli declares the same layout).
	struct ShaderLight
	{
		f32 m_PositionRange[4]; // xyz position, w range (0 = unlimited)
		// xyz unit direction the light travels, w type (0 directional, 1 point, 2 spot)
		f32 m_DirectionType[4];
		f32 m_ColorIntensity[4]; // rgb colour x intensity
		// x scale, y offset of the cone ramp (saturate(cos * scale + offset)^2), z 1 = uses the shadow map
		f32 m_SpotScaleOffset[4];
	};

	static_assert(sizeof(ShaderLight) == 64);

	struct ShaderLights
	{
		u32 m_Count = 0;
		ShaderLight m_Lights[MAX_SHADER_LIGHTS] = {};
		LightHandle m_ShadowCaster; // the directional light whose shadow map is used, null = none
	};

	// Packs the enabled lights (table order, at most MAX_SHADER_LIGHTS). Returns how many were packed.
	u32 PackLights(const LightTable& table, ShaderLights& out);

	inline constexpr u32 MAX_SHADOW_PCF_RADIUS = 3; // the filter is a (2r+1)^2 box of taps
	inline constexpr u32 MIN_VIEWER_SHADOW_RESOLUTION = 64; // texels per side that ViewerSetShadowSettings accepts
	inline constexpr u32 MAX_VIEWER_SHADOW_RESOLUTION = 8192;

	// Shadow map of the first shadow-casting directional light (Lights.h FitDirectionalShadow). Biases are in shadow-map texels, so
	// they stay right when the resolution changes: the constant bias moves the receiver's depth towards the light by that many
	// texels of world depth, the normal bias pushes the receiver along its normal (less where the surface faces the light).
	META_STRUCT(inspect)

	struct ShadowSettings
	{
		META_PROPERTY(tooltip = "Render the shadow map of the first shadow-casting directional light")
		bool m_IsEnabled = true;

		META_PROPERTY(min = 64, max = 8192, tooltip = "Shadow map size in texels")
		u32 m_Resolution = DEFAULT_SHADOW_RESOLUTION;

		META_PROPERTY
		(
			ui.drag,
			min = 0.0f,
			max = 8.0f,
			step = 0.1f,
			tooltip = "Receiver depth moved towards the light, in texels of world depth"
		)
		f32 m_DepthBiasTexels = 2.0f;

		META_PROPERTY(ui.drag, min = 0.0f, max = 8.0f, step = 0.1f, tooltip = "Receiver pushed along its normal, in texels")
		f32 m_NormalBiasTexels = 2.0f;

		META_PROPERTY(min = 0, max = 3, tooltip = "Filter radius in texels: a (2r+1)^2 box of taps")
		u32 m_PcfRadius = 1; // 0 = one tap, 1 = 3 x 3, up to MAX_SHADOW_PCF_RADIUS
	};

	// ------------------------------------------------------------------------------------------------ shadow map
	// A directional light's orthographic shadow map around a bounding sphere. The texel size is fixed by the sphere radius and the
	// resolution; the centre is snapped to whole texels in light space, so a moving or rotating camera never makes edges shimmer.
	// The box is one texel wider than the sphere, so the whole sphere stays inside it wherever the centre falls in its texel.
	struct ShadowFit
	{
		// world to light clip space (depth 0 near, 1 far, same convention as core::Perspective)
		core::Mat4 m_ViewProjection;
		f32 m_WorldUnitsPerTexel = 0.0f;
		// world distance from the near to the far plane (converts a depth bias to metres)
		f32 m_DepthRange = 0.0f;
		u32 m_Resolution = 0;
	};

	// Add one D16 depth step for quantization when the depth bias is enabled. Zero still disables it.
	constexpr f32 ShadowDepthBias(f32 biasTexels, const ShadowFit& fit)
	{
		constexpr f32 DEPTH_STEP = 1.0f / 65535.0f;

		return biasTexels > 0.0f && fit.m_DepthRange > 0.0f
			? biasTexels * fit.m_WorldUnitsPerTexel / fit.m_DepthRange + DEPTH_STEP
			: 0.0f;
	}

	// `direction` is the way the light travels. Returns a zero ShadowFit (m_Resolution 0) for a zero direction or radius, or a
	// resolution below MIN_SHADOW_FIT_RESOLUTION.
	ShadowFit FitDirectionalShadow(core::Vec3 direction, const core::Sphere& bounds, u32 resolution);
} // namespace render
