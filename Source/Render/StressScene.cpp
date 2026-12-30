// Source/Render/StressScene.cpp
// Stress scene generator.

#include "StressScene.h"

#include <algorithm>
#include <cmath>

namespace
{
	constexpr f32 FIELD_OF_VIEW_Y = 30.0f * core::PI / 180.0f;
	constexpr f32 NEAR_PLANE = 0.1f;
	// width of the random offset on each axis, as a fraction of the spacing (half of it to either side of the lattice point)
	constexpr f32 JITTER = 0.35f;
	constexpr f32 MIN_SCALE = 0.5f;
	constexpr f32 MAX_SCALE = 1.1f;
	// AnimateStressScene: rows written per SetTransforms call, and the x offset of a moved placement
	// (amplitude * sin(frame * phase + placement), world units)
	constexpr u32 ANIMATE_BATCH_ROWS = 256;
	constexpr f32 ANIMATE_AMPLITUDE = 0.05f;
	constexpr f32 ANIMATE_PHASE_PER_FRAME = 0.1f;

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

	// Queues the rows [firstRow, endRow) of one moved placement, each below its new transform when the scene has rows below,
	// and writes the batch to the instance table whenever it is full.
	void QueuePlacementRows
	(
		render::StressScene& scene,
		const core::Affine& placementTransform,
		u32 firstRow,
		u32 endRow,
		bool hasRowsBelow,
		u32* rows,
		core::Affine* transforms,
		u32& batch,
		u32& movedRows
	)
	{
		for (u32 row = firstRow; row < endRow; ++row)
		{
			rows[batch] = row;
			const core::Affine rowTransform =
				hasRowsBelow
					? core::Compose(placementTransform, scene.m_RowFromPlacement[row])
					: placementTransform;
			transforms[batch] = rowTransform;
			++batch;
			++movedRows;

			if (batch == ANIMATE_BATCH_ROWS)
			{
				render::SetTransforms(scene.m_Instances, scene.m_Meshes, rows, transforms, batch);
				batch = 0;
			}
		}
	}
} // namespace

namespace render
{
	std::vector<StressInstance> GenerateStressInstances(const StressDesc& desc)
	{
		RandomGenerator rng{ desc.m_Seed * 2654435761u + 1u };
		const u32 side = static_cast<u32>(std::ceil(std::cbrt(static_cast<f64>(desc.m_InstanceCount))));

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
			out.push_back
			(
				{
					.m_Shape = rng.Next() % MESH_SHAPE_COUNT,
					.m_Material = rng.Next() % std::max(desc.m_MaterialVariantCount, 1u),
					.m_WorldFromLocal = MakeAffine(position, yaw, scale),
				}
			);
		}

		return out;
	}

	StressCameraState MakeStressCamera(u32 count, f32 spacing, f32 aspect, f32 orbitRadians)
	{
		const f32 side = static_cast<f32>(std::ceil(std::cbrt(static_cast<f64>(std::max(count, 1u)))));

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

	void CreateStressAssets(StressScene& scene, u32 materialVariants, u32 meshCount, core::Allocator allocator)
	{
		scene.m_Meshes = CreateMeshTable(MAX_MESHES, allocator);
		scene.m_Materials = CreateMaterialTable(MAX_MATERIALS, allocator);
		const u32 slotCount = meshCount > MESH_SHAPE_COUNT ? meshCount : MESH_SHAPE_COUNT;
		scene.m_MeshSlots.clear();
		scene.m_MeshSlots.reserve(slotCount);

		for (u32 slot = 0; slot < slotCount; ++slot)
		{
			const u32 shape = slot % MESH_SHAPE_COUNT;
			const MeshHandle mesh = AddMesh(scene.m_Meshes, MakeMesh(static_cast<MeshShape>(shape)));

			scene.m_MeshSlots.push_back(mesh);

			if (slot < MESH_SHAPE_COUNT)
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

	void CreateStressScene(StressScene& scene, const StressDesc& desc, f32 aspect, core::Allocator allocator)
	{
		CreateStressAssets(scene, desc.m_MaterialVariantCount, desc.m_MeshCount, allocator);
		scene.m_SourceInstances = GenerateStressInstances(desc);
		scene.m_Instances = {};
		scene.m_Instances.m_BoundsX.reserve(desc.m_InstanceCount);

		for (u32 i = 0; i < scene.m_SourceInstances.size(); ++i)
		{
			const StressInstance& source = scene.m_SourceInstances[i];
			const u32 slotsOfShape =
				desc.m_MeshCount > MESH_SHAPE_COUNT
					? 1 + (desc.m_MeshCount - 1 - source.m_Shape) / MESH_SHAPE_COUNT
					: 1;
			const u32 slot = source.m_Shape + MESH_SHAPE_COUNT * (i % slotsOfShape);
			AddInstance
			(
				scene.m_Instances,
				scene.m_Meshes,
				{
					.m_Mesh = scene.m_MeshSlots[slot],
					.m_Material = scene.m_MaterialHandles[source.m_Material],
					.m_WorldFromLocal = source.m_WorldFromLocal,
				}
			);
		}

		const StressCameraState camera = MakeStressCamera(desc.m_InstanceCount, desc.m_Spacing, aspect, 0.0f);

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
		const u32 moved = std::min(count, static_cast<u32>(static_cast<f32>(count) * percent / 100.0f));

		if (moved == 0)
		{
			return 0;
		}

		// A contiguous run of rows that slides along the table each frame: dirty rows cluster in a few blocks, as they would
		// when a group of objects is edited together.
		const u32 start = (frame * moved) % count;
		// a placement that owns several rows (model showcase) writes each of them below its new transform
		const bool hasRowsBelow = scene.m_PlacementFirstRow.size() == count + 1;
		u32 rows[ANIMATE_BATCH_ROWS];
		core::Affine transforms[ANIMATE_BATCH_ROWS];
		u32 batch = 0;
		u32 movedRows = 0;

		for (u32 i = 0; i < moved; ++i)
		{
			const u32 placement = (start + i) % count;
			core::Affine a = scene.m_SourceInstances[placement].m_WorldFromLocal;
			a.m_Values[3] +=
				ANIMATE_AMPLITUDE * std::sin(static_cast<f32>(frame) * ANIMATE_PHASE_PER_FRAME +
					static_cast<f32>(placement));

			scene.m_SourceInstances[placement].m_WorldFromLocal = a;
			const u32 firstRow = hasRowsBelow ? scene.m_PlacementFirstRow[placement] : placement;
			const u32 endRow = hasRowsBelow ? scene.m_PlacementFirstRow[placement + 1] : placement + 1;

			QueuePlacementRows(scene, a, firstRow, endRow, hasRowsBelow, rows, transforms, batch, movedRows);
		}

		if (batch > 0)
		{
			SetTransforms(scene.m_Instances, scene.m_Meshes, rows, transforms, batch);
		}

		return movedRows;
	}
} // namespace render
