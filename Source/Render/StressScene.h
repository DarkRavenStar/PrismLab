// Source/Render/StressScene.h
// The stress scene: N instances of the five procedural shapes on a jittered lattice, with material variants.

#pragma once

#include <vector>

#include "Cull.h"
#include "RenderTables.h"

#include "Core/BasicTypes.h"
#include "Core/Math.h"
#include "Reflect/MetaTags.h"

namespace render
{
	META_STRUCT(inspect)

	struct StressDesc
	{
		META_PROPERTY(min = 1, max = 1000000, tooltip = "Instances in the stress scene")
		u32 m_InstanceCount = 10000;

		META_PROPERTY(min = 0, max = 4096, tooltip = "0 means one mesh per primitive shape")
		u32 m_MeshCount = 0;

		META_PROPERTY(min = 1, max = 256, tooltip = "Distinct material variants")
		u32 m_MaterialVariantCount = 32;

		META_PROPERTY(tooltip = "Seed of the deterministic placement")
		u32 m_Seed = 1;

		META_PROPERTY(min = 0.5f, max = 100.0f, tooltip = "Lattice spacing in world units")
		f32 m_Spacing = 2.0f;
	};

	struct StressInstance
	{
		u32 m_Shape = 0; // MeshShape
		u32 m_Material = 0; // index into StressScene::m_Materials
		core::Affine m_WorldFromLocal;
	};

	// Deterministic (xorshift on m_Seed): same desc, same instances, on every platform.
	std::vector<StressInstance> GenerateStressInstances(const StressDesc& desc);

	struct StressScene
	{
		MeshTable m_Meshes;
		MaterialTable m_Materials;
		InstanceTable m_Instances;
		MeshHandle m_Shapes[MESH_SHAPE_COUNT];
		std::vector<MeshHandle> m_MeshSlots;
		std::vector<MaterialHandle> m_MaterialHandles;
		std::vector<StressInstance> m_SourceInstances; // what the scene was built from
		// Instance rows of each placement (m_SourceInstances entry) when a placement has several rows (the model showcase: one
		// row per glTF node): placement k owns rows [m_PlacementFirstRow[k], m_PlacementFirstRow[k + 1]), and a row's world
		// transform is Compose(placement, m_RowFromPlacement[row]) (the model's normalizing and node transforms, node scale
		// included). Both empty: row k is placement k itself.
		std::vector<u32> m_PlacementFirstRow;
		std::vector<core::Affine> m_RowFromPlacement;
		core::Mat4 m_ViewProjection;
		core::Vec3 m_CameraPosition;
		f32 m_FarDistance = 400.0f;
	};

	// Meshes + materials only (shared by both fills).
	void CreateStressAssets
	(
		StressScene& scene,
		u32 materialVariants,
		u32 meshCount = 0,
		core::Allocator allocator = core::HeapAllocator()
	);

	// Replaces the scene data; destroy an existing scene before calling to release its tables.
	void CreateStressScene
	(
		StressScene& scene,
		const StressDesc& desc,
		f32 aspect,
		core::Allocator allocator = core::HeapAllocator()
	);

	// Releases the mesh and material tables and resets the scene.
	void DestroyStressScene(StressScene& scene);

	// Moves `percent` of the placements a little (deterministic from `frame`) and rewrites every instance row they own, keeping
	// each row's transform below its placement, marking the rows dirty. Returns instance rows moved.
	u32 AnimateStressScene(StressScene& scene, u32 frame, f32 percent);

	struct StressCameraState
	{
		core::Mat4 m_ViewProjection;
		core::Vec3 m_Position;
		f32 m_FarDistance = 0.0f;
	};

	// Camera for a lattice of `count` instances: just outside the middle of one face of the volume, looking at its centre, orbited around
	// the vertical axis by `orbitRadians`. A narrow field of view keeps the visible share well below the whole scene, so the
	// cull has real work to reject.
	StressCameraState MakeStressCamera(u32 count, f32 spacing, f32 aspect, f32 orbitRadians);
} // namespace render
