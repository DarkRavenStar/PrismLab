// Source/Render/StressScene.cpp
// Stress scene generator.
#include "StressScene.h"

#include <algorithm>
#include <cmath>

namespace render
{
	namespace
	{
		constexpr f32 FIELD_OF_VIEW_Y = 30.0f * core::PI / 180.0f;
		constexpr f32 NEAR_PLANE = 0.1f;
		// fraction of the spacing an instance may move off its lattice point
		constexpr f32 JITTER = 0.35f;
		constexpr f32 MIN_SCALE = 0.5f;
		constexpr f32 MAX_SCALE = 1.1f;

		struct RandomGenerator
		{
			u32 m_State = 1;

			u32 Next()
			{
				m_State ^= m_State << 13;
				m_State ^= m_State >> 17;
				m_State ^= m_State << 5;

				return m_State;
			}
			f32 NextUnitFloat()
			{
				return static_cast<f32>(Next() >> 8) * (1.0f / 16777216.0f);
			}
		};
	}  // namespace

	std::vector<StressInstance> GenerateStressInstances(const StressDesc& desc)
	{
		RandomGenerator rng{ desc.m_Seed * 2654435761u + 1u };
		const u32 side =
			static_cast<u32>(std::ceil(std::cbrt(static_cast<f64>(desc.m_InstanceCount))));

		const f32 half = static_cast<f32>(side - 1) * 0.5f * desc.m_Spacing;
		std::vector<StressInstance> out;
		out.reserve(desc.m_InstanceCount);

		for (u32 i = 0; i < desc.m_InstanceCount; ++i)
		{
			const u32 ix = i % side;
			const u32 iy = (i / side) % side;
			const u32 iz = i / (side * side);
			const core::Vec3 position =
			{
				.x = static_cast<f32>(ix) * desc.m_Spacing - half +
					(rng.NextUnitFloat() - 0.5f) * JITTER * desc.m_Spacing,
				.y = static_cast<f32>(iy) * desc.m_Spacing - half +
					(rng.NextUnitFloat() - 0.5f) * JITTER * desc.m_Spacing,
				.z = static_cast<f32>(iz) * desc.m_Spacing - half +
					(rng.NextUnitFloat() - 0.5f) * JITTER * desc.m_Spacing,
			};

			const f32 scale = MIN_SCALE + (MAX_SCALE - MIN_SCALE) * rng.NextUnitFloat();
			const f32 yaw = rng.NextUnitFloat() * 2.0f * core::PI;
			out.push_back({ .m_Shape = rng.Next() % COUNT,
							.m_Material = rng.Next() % std::max(desc.m_MaterialVariantCount, 1u),
							.m_WorldFromLocal = MakeAffine(position, yaw, scale) });
		}

		return out;
	}

	StressCameraState MakeStressCamera(u32 count, f32 spacing, f32 aspect, f32 orbitRadians)
	{
		const f32 side =
			static_cast<f32>(std::ceil(std::cbrt(static_cast<f64>(std::max(count, 1u)))));

		const f32 extent = side * spacing;
		const f32 c = std::cos(orbitRadians);
		const f32 s = std::sin(orbitRadians);
		StressCameraState camera;
		camera.m_Position =
		{
			.x = extent * 0.6f * s,
			.y = 0.0f,
			.z = extent * 0.6f * c,
		};

		camera.m_FarDistance = extent * 1.7f;
		camera.m_ViewProjection = Multiply
		(
			core::Perspective(FIELD_OF_VIEW_Y, aspect, NEAR_PLANE, camera.m_FarDistance),
			LookAt
			(
				camera.m_Position,
				{
					.x = 0.0f,
					.y = 0.0f,
					.z = 0.0f,
				},
				{
					.x = 0.0f,
					.y = 1.0f,
					.z = 0.0f,
				}
			)
		);

		return camera;
	}

	void CreateStressAssets(
		StressScene& scene,
		u32 materialVariants,
		u32 meshCount,
		core::Allocator allocator
	)
	{
		scene.m_Meshes = CreateMeshTable(MAX_MESHES, allocator);
		scene.m_Materials = CreateMaterialTable(MAX_MATERIALS, allocator);
		const u32 slotCount = meshCount > COUNT ? meshCount : COUNT;
		scene.m_MeshSlots.clear();
		scene.m_MeshSlots.reserve(slotCount);

		for (u32 slot = 0; slot < slotCount; ++slot)
		{
			const u32 shape = slot % COUNT;
			const MeshHandle mesh =
				AddMesh(scene.m_Meshes, MakeMesh(static_cast<MeshShape>(shape)));

			scene.m_MeshSlots.push_back(mesh);

			if (slot < COUNT)
			{
				scene.m_Shapes[shape] = mesh;
			}
		}

		RandomGenerator rng{ 12345u };
		scene.m_MaterialHandles.clear();

		for (u32 i = 0; i < std::max(materialVariants, 1u); ++i)
		{
			MaterialRecord record;
			record.m_BaseColor[0] = 0.15f + 0.8f * rng.NextUnitFloat();
			record.m_BaseColor[1] = 0.15f + 0.8f * rng.NextUnitFloat();
			record.m_BaseColor[2] = 0.15f + 0.8f * rng.NextUnitFloat();
			record.m_Metallic = (i % 4 == 0) ? 1.0f : 0.0f;
			record.m_Roughness = 0.2f + 0.7f * rng.NextUnitFloat();
			scene.m_MaterialHandles.push_back(AddMaterial(scene.m_Materials, record));
		}
	}

	void CreateStressScene(
		StressScene& scene,
		const StressDesc& desc,
		f32 aspect,
		core::Allocator allocator
	)
	{
		CreateStressAssets(scene, desc.m_MaterialVariantCount, desc.m_MeshCount, allocator);
		scene.m_SourceInstances = GenerateStressInstances(desc);
		scene.m_Instances = {};
		scene.m_Instances.m_BoundsX.reserve(desc.m_InstanceCount);

		for (u32 i = 0; i < scene.m_SourceInstances.size(); ++i)
		{
			const StressInstance& source = scene.m_SourceInstances[i];
			const u32 slotsOfShape =
				desc.m_MeshCount > COUNT
				? 1 + (desc.m_MeshCount - 1 - source.m_Shape) / COUNT
				: 1;
			const u32 slot = source.m_Shape + COUNT * (i % slotsOfShape);
			AddInstance
			(
				scene.m_Instances,
				scene.m_Meshes,
				{ .m_Mesh = scene.m_MeshSlots[slot],
				  .m_Material = scene.m_MaterialHandles[source.m_Material],
				  .m_WorldFromLocal = source.m_WorldFromLocal }
			);
		}

		const StressCameraState camera =
			MakeStressCamera(desc.m_InstanceCount, desc.m_Spacing, aspect, 0.0f);

		scene.m_ViewProjection = camera.m_ViewProjection;
		scene.m_CameraPosition = camera.m_Position;
		scene.m_FarDistance = camera.m_FarDistance;
	}

	void DestroyStressScene(StressScene& scene)
	{
		DestroyMeshTable(scene.m_Meshes);
		DestroyMaterialTable(scene.m_Materials);
		scene = StressScene{};
	}

	u32 AnimateStressScene(StressScene& scene, u32 frame, f32 percent)
	{
		const u32 count = static_cast<u32>(scene.m_SourceInstances.size());
		const u32 moved =
			std::min(count, static_cast<u32>(static_cast<f32>(count) * percent / 100.0f));

		if (moved == 0)
		{
			return 0;
		}

		// A contiguous run of rows that slides along the table each frame: dirty rows cluster in a few blocks, as they would
		// when a group of objects is edited together.
		const u32 start = (frame * moved) % count;
		constexpr u32 BATCH_ROWS = 256; // rows moved per SetTransforms call
		u32 rows[BATCH_ROWS];
		core::Affine transforms[BATCH_ROWS];

		for (u32 first = 0; first < moved; first += BATCH_ROWS)
		{
			const u32 batch = std::min(BATCH_ROWS, moved - first);

			for (u32 i = 0; i < batch; ++i)
			{
				const u32 row = (start + first + i) % count;
				core::Affine a = scene.m_SourceInstances[row].m_WorldFromLocal;
				a.m_Values[3] +=
					0.05f * std::sin(static_cast<f32>(frame) * 0.1f + static_cast<f32>(row));

				scene.m_SourceInstances[row].m_WorldFromLocal = a;
				rows[i] = row;
				transforms[i] = a;
			}

			SetTransforms(scene.m_Instances, scene.m_Meshes, rows, transforms, batch);
		}

		return moved;
	}
} // namespace render
