// Source/Render/Tests/LightTests.cpp
// Host-free tests of the direct light math: punctual attenuation and its range window, the spot cone ramp, the light table with
// stale handles, the shader packing, and the directional shadow fit (the bounding sphere lands inside the shadow volume, texel
// snapping makes the map translation stable).
#include <cmath>

#include "doctest/doctest.h"

#include "Core/Study/TrackingAllocator.h"
#include "Graph/Graph.h"
#include "Render/Lights.h"
#include "Render/RenderTables.h"

using namespace render;

namespace
{
	constexpr f32 TOLERANCE = 1e-5f;

	bool Near(f32 a, f32 b, f32 tolerance = TOLERANCE)
	{
		return std::fabs(a - b) <= tolerance;
	}
} // namespace

TEST_CASE("PunctualAttenuationIsInverseSquareWithoutRange")
{
	CHECK(Near(PunctualAttenuation(1.0f, 0.0f), 1.0f));
	CHECK(Near(PunctualAttenuation(2.0f, 0.0f), 0.25f));
	CHECK(Near(PunctualAttenuation(10.0f, 0.0f), 0.01f));
	// the distance floor keeps the centre finite
	CHECK(std::isfinite(PunctualAttenuation(0.0f, 0.0f)));
}

TEST_CASE("PunctualAttenuationRangeWindowReachesZeroAtTheRange")
{
	const f32 range = 5.0f;
	CHECK(PunctualAttenuation(range, range) == 0.0f);
	CHECK(PunctualAttenuation(range * 2.0f, range) == 0.0f);
	// Near the light the window is almost 1, so the result is almost the pure inverse square.
	CHECK(Near(PunctualAttenuation(0.5f, range), 4.0f, 0.01f));
	// At half the range the window is (1 - 1/16)^2 = 0.87890625.
	CHECK(Near(PunctualAttenuation(2.5f, range), 0.87890625f / 6.25f));
	// Monotonic: farther is never brighter.
	f32 previous = PunctualAttenuation(0.5f, range);

	for (f32 distance = 0.75f; distance < range; distance += 0.25f)
	{
		const f32 current = PunctualAttenuation(distance, range);
		CHECK(current <= previous);
		previous = current;
	}
}

TEST_CASE("SpotConeIsOneInsideTheInnerAndZeroOutsideTheOuterCone")
{
	const f32 inner = 0.3f;
	const f32 outer = 0.6f;
	CHECK(Near(SpotConeAttenuation(1.0f, inner, outer), 1.0f));
	CHECK(Near(SpotConeAttenuation(std::cos(inner), inner, outer), 1.0f));
	// rounding may leave a tiny remainder
	CHECK(Near(SpotConeAttenuation(std::cos(outer), inner, outer), 0.0f));

	CHECK(SpotConeAttenuation(std::cos(outer + 0.2f), inner, outer) == 0.0f);
	const f32 middle = SpotConeAttenuation(std::cos(0.45f), inner, outer);
	CHECK((middle > 0.0f && middle < 1.0f));
	// Monotonic across the ramp.
	CHECK
	(
		SpotConeAttenuation(std::cos(0.4f), inner, outer) >
		SpotConeAttenuation(std::cos(0.5f), inner, outer)
	);

	// An inner angle equal to the outer one is a hard edge, not a division by zero.
	CHECK(std::isfinite(SpotConeAttenuation(std::cos(0.5f), 0.5f, 0.5f)));
}

TEST_CASE("LightIrradianceFollowsTheLightType")
{
	f32 rgb[3];
	const LightRecord sun = MakeDirectionalLight
	(
		{
			.x = 0.0f,
			.y = -1.0f,
			.z = 0.0f,
		},
		3.0f
	);

	CHECK(LightIrradianceAt(sun, { 100.0f, 0.0f, -7.0f }, rgb));
	// lux does not fall off
	CHECK((Near(rgb[0], 3.0f) && Near(rgb[1], 3.0f) && Near(rgb[2], 3.0f)));

	LightRecord point = MakePointLight
	(
		{
			.x = 0.0f,
			.y = 2.0f,
			.z = 0.0f,
		},
		8.0f
	);

	point.m_Color[0] = 1.0f;
	point.m_Color[1] = 0.5f;
	point.m_Color[2] = 0.0f;
	CHECK(LightIrradianceAt(point, { 0.0f, 0.0f, 0.0f }, rgb));
	CHECK((Near(rgb[0], 2.0f) && Near(rgb[1], 1.0f) && Near(rgb[2], 0.0f))); // 8 cd at 2 m = 2 lux
	const LightRecord spot = MakeSpotLight
	(
		{
			.x = 0.0f,
			.y = 2.0f,
			.z = 0.0f,
		},
		{
			.x = 0.0f,
			.y = -1.0f,
			.z = 0.0f,
		},
		8.0f,
		0.2f,
		0.4f
	);

	CHECK(LightIrradianceAt(spot, { 0.0f, 0.0f, 0.0f }, rgb));
	CHECK(Near(rgb[0], 2.0f));
	// 63 degrees off the axis: outside the cone
	CHECK(!LightIrradianceAt(spot, { 4.0f, 0.0f, 0.0f }, rgb));

	LightRecord off = sun;
	off.m_IsEnabled = false;
	CHECK(!LightIrradianceAt(off, { 0.0f, 0.0f, 0.0f }, rgb));
}

TEST_CASE("LightTableHandlesDetectStaleUse")
{
	LightTable table = CreateLightTable(2);
	const LightHandle first = AddLight(table, MakePointLight({}, 1.0f));
	const LightHandle second = AddLight(table, MakePointLight({}, 2.0f));
	REQUIRE((!core::IsNullHandle(first) && !core::IsNullHandle(second)));
	CHECK(core::IsNullHandle(AddLight(table, MakePointLight({}, 3.0f)))); // full
	CHECK(LightCount(table) == 2);
	CHECK(RemoveLight(table, first));
	CHECK(!RemoveLight(table, first)); // stale
	CHECK(FindLight(table, first) == nullptr);
	const LightHandle reused = AddLight(table, MakePointLight({}, 4.0f));
	CHECK((reused.m_Index == first.m_Index && reused.m_Generation != first.m_Generation));
	CHECK((FindLight(table, first) == nullptr && FindLight(table, reused) != nullptr));
	ClearLights(table);
	CHECK(LightCount(table) == 0);
	DestroyLightTable(table);
}

TEST_CASE("PackLightsSkipsDisabledAndPicksOneShadowCaster")
{
	LightTable table = CreateLightTable();
	const LightHandle fill = AddLight
	(
		table,
		MakeDirectionalLight
		(
			{
				.x = 1.0f,
				.y = -1.0f,
				.z = 0.0f,
			},
			1.0f,
			false
		)
	);

	LightRecord hidden = MakePointLight
	(
		{
			.x = 0.0f,
			.y = 1.0f,
			.z = 0.0f,
		},
		5.0f
	);

	hidden.m_IsEnabled = false;
	AddLight(table, hidden);
	const LightHandle sun = AddLight
	(
		table,
		MakeDirectionalLight
		(
			{
				.x = 0.0f,
				.y = -2.0f,
				.z = 0.0f,
			},
			4.0f,
			true
		)
	);

	// second caster: ignored
	AddLight
	(
		table,
		MakeDirectionalLight
		(
			{
				.x = 0.0f,
				.y = -1.0f,
				.z = 1.0f,
			},
			2.0f,
			true
		)
	);

	ShaderLights packed;
	CHECK(PackLights(table, packed) == 3);
	CHECK(packed.m_ShadowCaster == sun);
	CHECK(packed.m_Lights[0].m_SpotScaleOffset[2] == 0.0f);
	CHECK(packed.m_Lights[1].m_SpotScaleOffset[2] == 1.0f);
	CHECK(packed.m_Lights[2].m_SpotScaleOffset[2] == 0.0f);
	CHECK(Near(packed.m_Lights[1].m_DirectionType[1], -1.0f)); // normalised on insert
	CHECK(Near(packed.m_Lights[1].m_ColorIntensity[0], 4.0f));
	CHECK(!(packed.m_ShadowCaster == fill));

	for (u32 i = 0; i < 2 * MAX_SHADER_LIGHTS; ++i)
	{
		AddLight(table, MakePointLight({}, 1.0f));
	}

	CHECK(PackLights(table, packed) == MAX_SHADER_LIGHTS); // the constants hold a fixed number
	DestroyLightTable(table);
}

TEST_CASE("ShadowDepthBiasAccountsForD16Quantization")
{
	ShadowFit fit = {};
	fit.m_WorldUnitsPerTexel = 0.01f;
	fit.m_DepthRange = 10.0f;
	CHECK(ShadowDepthBias(0.0f, fit) == 0.0f);
	CHECK(Near(ShadowDepthBias(2.0f, fit), 0.002f + 1.0f / 65535.0f, 1e-8f));
	CHECK(ShadowDepthBias(2.0f, {}) == 0.0f);
}

TEST_CASE("ShadowFitContainsTheBoundingSphere")
{
	const core::Sphere bounds =
	{
		.m_Center =
		{
		    .x = 1.0f,
		    .y = 2.0f,
		    .z = -3.0f,
		},
		.m_Radius = 4.0f,
	};

	const core::Vec3 direction = core::Normalize({
		.x = -0.4f,
		.y = -1.0f,
		.z = -0.3f,
	});

	const ShadowFit fit = FitDirectionalShadow(direction, bounds, 1024);
	REQUIRE(fit.m_Resolution == 1024);
	CHECK(Near(fit.m_WorldUnitsPerTexel, 8.0f / 1023.0f));
	// Sample points on the sphere: every one is inside x, y in [-1, 1] and depth in [0, 1].
	const core::Vec3 axes[6] =
	{
		{
			.x = 1,
			.y = 0,
			.z = 0,
		},
		{
			.x = -1,
			.y = 0,
			.z = 0,
		},
		{
			.x = 0,
			.y = 1,
			.z = 0,
		},
		{
			.x = 0,
			.y = -1,
			.z = 0,
		},
		{
			.x = 0,
			.y = 0,
			.z = 1,
		},
		{
			.x = 0,
			.y = 0,
			.z = -1,
		},
	};

	for (const core::Vec3& axis : axes)
	{
		const core::Vec3 ndc = core::ProjectPoint
		(
			fit.m_ViewProjection,
			bounds.m_Center + axis * bounds.m_Radius * 0.999f
		);

		CHECK((std::fabs(ndc.x) <= 1.0f && std::fabs(ndc.y) <= 1.0f));
		CHECK((ndc.z >= 0.0f && ndc.z <= 1.0f));
	}

	// Depth increases away from the light.
	const core::Vec3 nearPoint =
		core::ProjectPoint(fit.m_ViewProjection, bounds.m_Center - direction * bounds.m_Radius);

	const core::Vec3 farPoint =
		core::ProjectPoint(fit.m_ViewProjection, bounds.m_Center + direction * bounds.m_Radius);

	CHECK(nearPoint.z < farPoint.z);
	// Casters between the light and the sphere (one radius in front) are still inside the depth range.
	const core::Vec3 caster = core::ProjectPoint
	(
		fit.m_ViewProjection,
		bounds.m_Center - direction * bounds.m_Radius * 1.9f
	);

	CHECK(caster.z >= 0.0f);
	CHECK(Near(fit.m_DepthRange, bounds.m_Radius * (3.0f + SHADOW_DEPTH_MARGIN - 1.0f), 1e-3f));
}

TEST_CASE("ShadowFitKeepsTheSphereInsideWhereverTheCentreFalls")
{
	// A coarse map and centres between texel borders: the snapped box must still hold the whole sphere.
	const core::Vec3 direction =
	{
		.x = 0.0f,
		.y = -1.0f,
		.z = 0.0f,
	};

	const u32 resolution = 8;
	const f32 radius = 2.0f;
	constexpr u32 CENTRE_COUNT = 16;
	constexpr u32 RING_POINT_COUNT = 64;
	constexpr f32 FULL_TURN = 6.28318531f;

	for (u32 step = 0; step < CENTRE_COUNT; ++step)
	{
		const f32 offset = 0.077f * static_cast<f32>(step);
		const core::Sphere bounds =
		{
			.m_Center =
			{
			    .x = offset,
			    .y = 0.0f,
			    .z = -1.3f * offset,
			},
			.m_Radius = radius,
		};

		const ShadowFit fit = FitDirectionalShadow(direction, bounds, resolution);
		REQUIRE(fit.m_Resolution == resolution);

		// The light looks straight down, so the silhouette of the sphere is its circle in the xz plane.
		for (u32 point = 0; point < RING_POINT_COUNT; ++point)
		{
			const f32 angle =
				FULL_TURN * static_cast<f32>(point) / static_cast<f32>(RING_POINT_COUNT);

			const core::Vec3 onRing = bounds.m_Center +
				core::Vec3{ .x = std::cos(angle) * radius,
							.y = 0.0f,
							.z = std::sin(angle) * radius };

			const core::Vec3 ndc = core::ProjectPoint(fit.m_ViewProjection, onRing);
			CHECK(std::fabs(ndc.x) <= 1.0f + TOLERANCE);
			CHECK(std::fabs(ndc.y) <= 1.0f + TOLERANCE);
		}
	}

	const core::Sphere atOrigin =
	{
		.m_Center = {},
		.m_Radius = radius,
	};

	CHECK(FitDirectionalShadow(direction, atOrigin, MIN_SHADOW_RESOLUTION - 1).m_Resolution == 0);
}

TEST_CASE("ShadowFitSnapsToWholeTexels")
{
	const core::Vec3 direction = core::Normalize({
		.x = 0.3f,
		.y = -1.0f,
		.z = 0.2f,
	});

	const u32 resolution = 512;
	const core::Sphere a =
	{
		.m_Center =
		{
		    .x = 0.0f,
		    .y = 0.0f,
		    .z = 0.0f,
		},
		.m_Radius = 2.0f,
	};

	const f32 texel = 2.0f * a.m_Radius / static_cast<f32>(resolution);
	// A point of the scene lands on the same texel grid phase wherever the sphere centre moves by less than a texel.
	const core::Vec3 probe =
	{
		.x = 0.37f,
		.y = 0.11f,
		.z = -0.52f,
	};

	const ShadowFit base = FitDirectionalShadow(direction, a, resolution);
	const core::Vec3 baseNdc = core::ProjectPoint(base.m_ViewProjection, probe);

	for (u32 step = 1; step < 8; ++step)
	{
		const core::Sphere moved =
		{
			.m_Center = { .x = texel * 0.1f * static_cast<f32>(step), .y = 0.0f, .z = 0.0f },
			.m_Radius = 2.0f,
		};

		const ShadowFit fit = FitDirectionalShadow(direction, moved, resolution);
		const core::Vec3 ndc = core::ProjectPoint(fit.m_ViewProjection, probe);
		// Within a texel the box has either not moved at all or moved by exactly whole texels.
		const f32 shiftInTexels = (ndc.x - baseNdc.x) * 0.5f * static_cast<f32>(resolution);
		CHECK(Near(shiftInTexels, std::round(shiftInTexels), 1e-2f));
		const f32 shiftInTexelsY = (ndc.y - baseNdc.y) * 0.5f * static_cast<f32>(resolution);
		CHECK(Near(shiftInTexelsY, std::round(shiftInTexelsY), 1e-2f));
	}

	// Degenerate input gives an empty fit.
	CHECK(FitDirectionalShadow({}, a, resolution).m_Resolution == 0);
	CHECK
	(
		FitDirectionalShadow
		(
			direction,
			{
				{},
				0.0f,
			},
			resolution
		)
			.m_Resolution == 0
	);

	CHECK(FitDirectionalShadow(direction, a, 0).m_Resolution == 0);
}

TEST_CASE("OrthographicMapsTheBoxToTheClipCube")
{
	const core::Mat4 m = core::Orthographic(-2.0f, 6.0f, -1.0f, 3.0f, 1.0f, 11.0f);
	const core::Vec3 nearCorner = core::ProjectPoint
	(
		m,
		{
			.x = -2.0f,
			.y = -1.0f,
			.z = -1.0f,
		}
	);

	const core::Vec3 farCorner = core::ProjectPoint
	(
		m,
		{
			.x = 6.0f,
			.y = 3.0f,
			.z = -11.0f,
		}
	);

	CHECK((Near(nearCorner.x, -1.0f) && Near(nearCorner.y, -1.0f) && Near(nearCorner.z, 0.0f)));
	CHECK((Near(farCorner.x, 1.0f) && Near(farCorner.y, 1.0f) && Near(farCorner.z, 1.0f)));
}

#include "Reflect/Json.h"
#include "Reflect/Registry.h"

REFLECT_DECLARE_MODULE(prismlab_render_core);

// The light and shadow settings are reflected (metagen): the inspector reads their fields and they serialise to JSON.
TEST_CASE("LightAndShadowSettingsAreReflectedAndSerialise")
{
	reflect::Registry registry = reflect::MakeRegistry();
	REFLECT_MODULE_FUNCTION(prismlab_render_core)(registry);
	std::string errors;
	const bool isFinalized = reflect::FinalizeRegistry(registry, &errors);
	CHECK_MESSAGE(isFinalized, errors.c_str());
	REQUIRE(isFinalized);
	const reflect::TypeInfo* shadowType = reflect::TypeOf<ShadowSettings>(registry);
	const reflect::TypeInfo* lightType = reflect::TypeOf<LightRecord>(registry);
	REQUIRE((shadowType != nullptr && lightType != nullptr));
	CHECK(reflect::FindField(*shadowType, "m_NormalBiasTexels") != nullptr);
	CHECK(reflect::FindField(*lightType, "m_Intensity") != nullptr);
	ShadowSettings shadow;
	shadow.m_PcfRadius = 2;
	shadow.m_DepthBiasTexels = 3.5f;
	std::string text;
	reflect::WriteJson(text, &shadow, *shadowType);
	ShadowSettings restored;
	restored.m_PcfRadius = 0;
	REQUIRE(reflect::ReadJson(text, &restored, *shadowType).m_IsOk);
	CHECK((restored.m_PcfRadius == 2 && restored.m_DepthBiasTexels == 3.5f));
	LightRecord spot = MakeSpotLight
	(
		{
			.x = 1.0f,
			.y = 2.0f,
			.z = 3.0f,
		},
		{
			.x = 0.0f,
			.y = -1.0f,
			.z = 0.0f,
		},
		40.0f,
		0.2f,
		0.5f,
		12.0f
	);

	reflect::WriteJson(text, &spot, *lightType);
	LightRecord back;
	REQUIRE(reflect::ReadJson(text, &back, *lightType).m_IsOk);
	CHECK((back.m_Type == LightType::SPOT && back.m_Intensity == 40.0f && back.m_Range == 12.0f));
	CHECK(back.m_OuterConeAngle == 0.5f);
	// Vec3 members are skipped, see Lights.h
	CHECK(reflect::FindField(*lightType, "m_Position") == nullptr);
}

TEST_CASE("GraphAndRenderTablesReportTrackedPoolAllocations")
{
	core::AllocationTracker tracker{ .m_Parent = core::HeapAllocator(),
									 .m_Name = "graph and render tables" };

	const core::Allocator allocator = core::TrackingAllocator(tracker);
	graph::Graph graph = graph::CreateGraph({ .m_Allocator = allocator });
	MeshTable meshes = CreateMeshTable(MAX_MESHES, allocator);
	MaterialTable materials = CreateMaterialTable(MAX_MATERIALS, allocator);
	LightTable lights = CreateLightTable(MAX_LIGHTS, allocator);
	CHECK(core::GetAllocationStats(tracker).m_LiveCount > 0);
	graph::DestroyGraph(graph);
	DestroyMeshTable(meshes);
	DestroyMaterialTable(materials);
	DestroyLightTable(lights);
	CHECK(core::GetAllocationStats(tracker).m_LiveCount == 0);
}
