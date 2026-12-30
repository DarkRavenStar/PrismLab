// Source/Render/Lights.cpp
// The light table, the punctual light math and the shadow fit; see Lights.h.

#include "Lights.h"

#include <algorithm>
#include <cmath>

namespace
{
	f32 Saturate(f32 value)
	{
		return std::clamp(value, 0.0f, 1.0f);
	}

// Any unit vector perpendicular to `axis` (axis is a unit vector).
	core::Vec3 AnyPerpendicular(core::Vec3 axis)
	{
		const core::Vec3 helper = std::fabs(axis.y) < 0.99f
			? core::Vec3
			{
				.x = 0.0f,
				.y = 1.0f,
				.z = 0.0f,
			}
			: core::Vec3
			{
				.x = 1.0f,
				.y = 0.0f,
				.z = 0.0f,
			};

		return core::Normalize(core::Cross(helper, axis));
	}
}  // namespace

namespace render
{
	LightTable CreateLightTable(u32 capacity, core::Allocator allocator)
	{
		return { .m_Pool = core::CreateHandlePool<LightRecord>(capacity, allocator) };
	}

	void DestroyLightTable(LightTable& table)
	{
		core::DestroyHandlePool(table.m_Pool);
	}

	LightHandle AddLight(LightTable& table, const LightRecord& light)
	{
		LightRecord stored = light;
		stored.m_Direction = core::Normalize(stored.m_Direction);

		if (core::Length(stored.m_Direction) == 0.0f)
		{
			stored.m_Direction =
			{
				.x = 0.0f,
				.y = -1.0f,
				.z = 0.0f,
			};
		}

		return core::AllocateHandle(table.m_Pool, stored);
	}

	bool RemoveLight(LightTable& table, LightHandle handle)
	{
		return core::FreeHandle(table.m_Pool, handle);
	}

	LightRecord* FindLight(LightTable& table, LightHandle handle)
	{
		return core::FindHandlePoolItem(table.m_Pool, handle);
	}

	void ClearLights(LightTable& table)
	{
		for (u32 i = 0; i < table.m_Pool.m_Slots.m_Capacity; ++i)
		{
			if (core::IsSlotInUse(table.m_Pool.m_Slots, i))
			{
				core::FreeHandle
				(
					table.m_Pool,
					{
						.m_Index = i,
						.m_Generation = core::GetSlotGeneration(table.m_Pool.m_Slots, i),
					}
				);
			}
		}
	}

	u32 LightCount(const LightTable& table)
	{
		return table.m_Pool.m_Slots.m_Count;
	}

	LightRecord MakeDirectionalLight(core::Vec3 direction, f32 lux, bool castsShadow)
	{
		LightRecord light;
		light.m_Type = LightType::DIRECTIONAL;
		light.m_Direction = core::Normalize(direction);
		light.m_Intensity = lux;
		light.m_CastsShadow = castsShadow;

		return light;
	}

	LightRecord MakeSunLight(core::Vec3 towardsSun, core::Vec3 radiance, f32 angularRadius, bool castsShadow)
	{
		const f32 solidAngle = 2.0f * core::PI * (1.0f - std::cos(angularRadius));
		const f32 peak = std::max({ radiance.x, radiance.y, radiance.z, 1e-6f });
		LightRecord light = MakeDirectionalLight(towardsSun * -1.0f, peak * solidAngle, castsShadow);

		light.m_Color[0] = radiance.x / peak;
		light.m_Color[1] = radiance.y / peak;
		light.m_Color[2] = radiance.z / peak;

		return light;
	}

	LightRecord MakePointLight(core::Vec3 position, f32 candela, f32 range)
	{
		LightRecord light;
		light.m_Type = LightType::POINT;
		light.m_Position = position;
		light.m_Intensity = candela;
		light.m_Range = range;

		return light;
	}

	LightRecord MakeSpotLight(core::Vec3 position, core::Vec3 direction, f32 candela, f32 innerAngle, f32 outerAngle, f32 range)
	{
		LightRecord light;
		light.m_Type = LightType::SPOT;
		light.m_Position = position;
		light.m_Direction = core::Normalize(direction);
		light.m_Intensity = candela;
		light.m_InnerConeAngle = innerAngle;
		light.m_OuterConeAngle = outerAngle;
		light.m_Range = range;

		return light;
	}

	f32 PunctualAttenuation(f32 distance, f32 range)
	{
		const f32 clamped = std::max(distance, MIN_LIGHT_DISTANCE);
		f32 window = 1.0f;

		if (range > 0.0f)
		{
			const f32 ratio = clamped / range;
			window = Saturate(1.0f - ratio * ratio * ratio * ratio);
		}

		return window / (clamped * clamped);
	}

	f32 SpotConeAttenuation(f32 cosAngle, f32 innerAngle, f32 outerAngle)
	{
		const f32 cosInner = std::cos(innerAngle);
		const f32 cosOuter = std::cos(outerAngle);
		const f32 scale = 1.0f / std::max(MIN_CONE_COSINE_RANGE, cosInner - cosOuter);
		const f32 offset = -cosOuter * scale;
		const f32 ramp = Saturate(cosAngle * scale + offset);

		return ramp * ramp;
	}

	bool LightIrradianceAt(const LightRecord& light, core::Vec3 point, f32 (&rgb)[3])
	{
		rgb[0] = rgb[1] = rgb[2] = 0.0f;

		if (!light.m_IsEnabled)
		{
			return false;
		}

		f32 scale = light.m_Intensity;

		if (light.m_Type != LightType::DIRECTIONAL)
		{
			const core::Vec3 fromLight = point - light.m_Position;
			const f32 distance = core::Length(fromLight);
			scale *= PunctualAttenuation(distance, light.m_Range);

			if (light.m_Type == LightType::SPOT && distance > 0.0f)
			{
				const f32 cosAngle = core::Dot(fromLight * (1.0f / distance), light.m_Direction);
				scale *= SpotConeAttenuation(cosAngle, light.m_InnerConeAngle, light.m_OuterConeAngle);
			}
		}

		for (u32 c = 0; c < 3; ++c)
		{
			rgb[c] = light.m_Color[c] * scale;
		}

		return scale > 0.0f;
	}

	u32 PackLights(const LightTable& table, ShaderLights& out)
	{
		out = {};

		for (u32 i = 0; i < table.m_Pool.m_Slots.m_Capacity && out.m_Count < MAX_SHADER_LIGHTS; ++i)
		{
			const bool isSlotInUse = core::IsSlotInUse(table.m_Pool.m_Slots, i);

			if (!isSlotInUse)
			{
				continue;
			}

			const LightRecord& light = table.m_Pool.m_Items[i];

			if (!light.m_IsEnabled)
			{
				continue;
			}

			ShaderLight& packed = out.m_Lights[out.m_Count++];
			packed.m_PositionRange[0] = light.m_Position.x;
			packed.m_PositionRange[1] = light.m_Position.y;
			packed.m_PositionRange[2] = light.m_Position.z;
			packed.m_PositionRange[3] = light.m_Range;
			packed.m_DirectionType[0] = light.m_Direction.x;
			packed.m_DirectionType[1] = light.m_Direction.y;
			packed.m_DirectionType[2] = light.m_Direction.z;
			packed.m_DirectionType[3] = static_cast<f32>(light.m_Type);

			for (u32 c = 0; c < 3; ++c)
			{
				packed.m_ColorIntensity[c] = light.m_Color[c] * light.m_Intensity;
			}

			packed.m_ColorIntensity[3] = 0.0f;
			const f32 cosInner = std::cos(light.m_InnerConeAngle);
			const f32 cosOuter = std::cos(light.m_OuterConeAngle);
			const f32 scale = 1.0f / std::max(MIN_CONE_COSINE_RANGE, cosInner - cosOuter);
			packed.m_SpotScaleOffset[0] = scale;
			packed.m_SpotScaleOffset[1] = -cosOuter * scale;
			const bool isShadowCasterFree = core::IsNullHandle(out.m_ShadowCaster);
			const bool isShadowCaster = light.m_Type == LightType::DIRECTIONAL && light.m_CastsShadow && isShadowCasterFree;

			packed.m_SpotScaleOffset[2] = isShadowCaster ? 1.0f : 0.0f;
			packed.m_SpotScaleOffset[3] = 0.0f;

			if (isShadowCaster)
			{
				out.m_ShadowCaster =
				{
					.m_Index = i,
					.m_Generation = core::GetSlotGeneration(table.m_Pool.m_Slots, i),
				};
			}
		}

		return out.m_Count;
	}

	ShadowFit FitDirectionalShadow(core::Vec3 direction, const core::Sphere& bounds, u32 resolution)
	{
		ShadowFit fit;
		const core::Vec3 forward = core::Normalize(direction);

		const f32 forwardLength = core::Length(forward);

		if (forwardLength == 0.0f || bounds.m_Radius <= 0.0f || resolution < MIN_SHADOW_FIT_RESOLUTION)
		{
			return fit;
		}

		// Light-space basis. The view matrix has no translation: the snapped centre below decides where the box sits.
		const core::Vec3 right = AnyPerpendicular(forward);
		const core::Vec3 up = core::Cross(forward, right);
		core::Mat4 viewMatrix;
		const f32 view[16] =
		{
			right.x,
			right.y,
			right.z,
			0.0f,
			up.x,
			up.y,
			up.z,
			0.0f,
			-forward.x,
			-forward.y,
			-forward.z,
			0.0f,
			0.0f,
			0.0f,
			0.0f,
			1.0f,
		};

		for (u32 i = 0; i < 16; ++i)
		{
			viewMatrix.m_Values[i] = view[i];
		}

		const f32 radius = bounds.m_Radius;
		// Snapping moves the box up to one texel below the centre, so it is one texel wider than the sphere: the sphere then
		// spans resolution - 1 texels and the box all of them.
		const f32 texel = 2.0f * radius / static_cast<f32>(resolution - 1);
		const core::Vec3 centerInLight = core::ProjectPoint(viewMatrix, bounds.m_Center);
		const f32 snappedX = std::floor(centerInLight.x / texel) * texel;
		const f32 snappedY = std::floor(centerInLight.y / texel) * texel;
		// View space looks down -Z. The sphere spans z in [centre - r, centre + r]; the box reaches SHADOW_DEPTH_MARGIN radii
		// further towards the light so that casters between the light and the sphere are not clipped.
		const f32 nearPlane = -(centerInLight.z + radius * (1.0f + SHADOW_DEPTH_MARGIN));
		const f32 farPlane = -(centerInLight.z - radius);
		const core::Mat4 projection = core::Orthographic
		(
			snappedX - radius,
			snappedX + radius + texel,
			snappedY - radius,
			snappedY + radius + texel,
			nearPlane,
			farPlane
		);

		fit.m_ViewProjection = core::Multiply(projection, viewMatrix);
		fit.m_WorldUnitsPerTexel = texel;
		fit.m_DepthRange = farPlane - nearPlane;
		fit.m_Resolution = resolution;

		return fit;
	}
} // namespace render
