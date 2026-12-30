// Source/Render/Tests/RenderCoreTests.cpp
// Host-free tests (no GPU, no window): meshes, frustum, culling, sort keys, draw stream, dirty rows, texture format sizes,
// upload bands and buffer growth.

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>
#include <span>
#include <string>
#include <vector>

#include "doctest/doctest.h"

#include "Core/Arena.h"
#include "Core/BufferGrowth.h"
#include "Core/TrackingAllocator.h"
#include "Platform/Thermal.h"
#include "Render/Cull.h"
#include "Render/Device.h"
#include "Render/IndexData.h"
#include "Render/Mesh.h"
#include "Render/MeshOptimize.h"
#include "Render/MipResidency.h"
#include "Render/ModelAsset.h"
#include "Render/RenderTables.h"
#include "Render/StressScene.h"
#include "Render/TextureUpload.h"
#include "Render/TextureUploadRegions.h"
#include "Render/Vulkan/VulkanBindlessLimits.h"
#include "Render/Vulkan/VulkanDriverWorkarounds.h"
#include "Render/Vulkan/VulkanRangeChecks.h"
#include "Render/Vulkan/VulkanSPIRV.h"

namespace rg = render;

TEST_CASE("MaterialTexturePacking")
{
	rg::MaterialTable materials = rg::CreateMaterialTable(2);
	rg::MaterialRecord source;
	const rg::MaterialHandle defaults = rg::AddMaterial(materials, source);
	source.m_BaseColorTexture = 7;
	source.m_MetallicRoughnessTexture = 8;
	source.m_NormalTexture = 9;
	source.m_OcclusionTexture = 10;
	source.m_EmissiveTexture = 11;
	source.m_Emissive[2] = 0.75f;
	source.m_NormalScale = 0.25f;
	source.m_OcclusionStrength = 0.5f;
	const rg::MaterialHandle textured = rg::AddMaterial(materials, source);
	std::vector<rg::MaterialGPU> packed;
	rg::PackMaterialsGPU(materials, packed);
	REQUIRE(packed.size() > textured.m_Index);

	for (u32 index = 0; index < 4; ++index)
	{
		CHECK(packed[defaults.m_Index].m_TextureIndices[index] == rg::NO_MATERIAL_TEXTURE);
		CHECK(packed[textured.m_Index].m_TextureIndices[index] == 7 + index);
	}

	CHECK(packed[defaults.m_Index].m_EmissiveTexturePadding[0] == rg::NO_MATERIAL_TEXTURE);
	CHECK(packed[textured.m_Index].m_EmissiveTexturePadding[0] == 11);
	CHECK(packed[textured.m_Index].m_EmissiveNormalScale[2] == 0.75f);
	CHECK(packed[textured.m_Index].m_EmissiveNormalScale[3] == 0.25f);
	CHECK(packed[textured.m_Index].m_RoughnessOcclusionStrength[1] == 0.5f);
	rg::DestroyMaterialTable(materials);
}

TEST_CASE("OnlyMaterialsInUseDecideWhetherNormalMapsAreDrawn")
{
	rg::MaterialTable materials = rg::CreateMaterialTable(4);
	CHECK(!rg::AnyMaterialHasNormalMap(materials));

	// the free slots of the packed table read as texture 0: they must not count as a normal map
	rg::MaterialRecord plain;
	const rg::MaterialHandle first = rg::AddMaterial(materials, plain);
	rg::MaterialRecord mapped;
	mapped.m_NormalTexture = 0;
	const rg::MaterialHandle second = rg::AddMaterial(materials, mapped);
	CHECK(rg::AnyMaterialHasNormalMap(materials));

	// the same slot without its normal map: nothing else is left
	rg::SetMaterial(materials, second, plain);
	CHECK(!rg::AnyMaterialHasNormalMap(materials));
	CHECK(first.m_Index != second.m_Index);
	rg::DestroyMaterialTable(materials);
}

TEST_CASE("LodValidationAndIntegerPacking")
{
	rg::MeshTable meshes = rg::CreateMeshTable(4);
	const rg::MeshGeometry cube = rg::MakeMesh(rg::MeshShape::CUBE);
	const u32 indices[] = { 0, 1, 2 };
	const std::vector<rg::MeshLODSource> lods =
	{
		{
			.m_Indices = indices,
			.m_IndexCount = 3,
			.m_Error = -1.0f,
		},
		{
			.m_Indices = indices,
			.m_IndexCount = 3,
			.m_Error = std::numeric_limits<f32>::infinity(),
		},
		{
			.m_Indices = indices,
			.m_IndexCount = 3,
			.m_Error = std::numeric_limits<f32>::quiet_NaN(),
		},
		{
			.m_Indices = indices,
			.m_IndexCount = 3,
			.m_Error = 2.0f,
		},
		{
			.m_Indices = indices,
			.m_IndexCount = 3,
			.m_Error = 1.0f,
		},
		{
			.m_Indices = indices,
			.m_IndexCount = 3,
			.m_Error = 3.0f,
		},
	};

	const rg::MeshHandle mesh = rg::AddMesh(meshes, cube, lods);
	rg::MeshRecord* record = core::FindHandlePoolItem(meshes.m_Pool, mesh);
	REQUIRE(record != nullptr);
	REQUIRE(record->m_LodCount == 2);
	record->m_Lods[0].m_FirstIndex = 16777217u;
	record->m_Lods[1].m_FirstIndex = 16777219u;
	std::vector<rg::MeshRecordGPU> packed;
	rg::PackMeshRecordsGPU(meshes, packed);
	REQUIRE(mesh.m_Index < packed.size());
	CHECK(packed[mesh.m_Index].m_Lod1FirstIndex == 16777217u);
	CHECK(packed[mesh.m_Index].m_Lod2FirstIndex == 16777219u);
	rg::DestroyMeshTable(meshes);
}

TEST_CASE("RemovingHighMeshSlotWithHiddenRows")
{
	rg::MeshTable meshes = rg::CreateMeshTable(4);
	const rg::MeshGeometry cube = rg::MakeMesh(rg::MeshShape::CUBE);
	const rg::MeshHandle low = rg::AddMesh(meshes, cube);
	const rg::MeshHandle high = rg::AddMesh(meshes, cube);
	REQUIRE(high.m_Index > low.m_Index);
	rg::MaterialTable materials = rg::CreateMaterialTable(2);
	const rg::MaterialHandle material = rg::AddMaterial(materials, {});
	rg::InstanceTable instances;
	const u32 row = rg::AddInstance
	(
		instances,
		meshes,
		{
			.m_Mesh = high,
			.m_Material = material,
			.m_WorldFromLocal = core::Affine{},
			.m_PassMask = 0,
		}
	);

	REQUIRE(row != rg::INVALID_ROW);
	REQUIRE(rg::RemoveMesh(meshes, high));
	rg::HideInstancesOfRemovedMeshes(instances, meshes);
	std::vector<rg::MeshRecordGPU> packed;
	rg::PackMeshRecordsGPU(meshes, packed);
	CHECK(packed.size() == high.m_Index);
	CHECK(instances.m_PassMask[row] == 0);
	rg::HideInstancesOfRemovedMeshes(instances, meshes);
	rg::RemoveInstance(instances, row);
	rg::DestroyMaterialTable(materials);
	rg::DestroyMeshTable(meshes);
}

namespace
{
	// A view looking down -Z from z = 10 with a 90 degree vertical field of view, near 0.1, far 100.
	rg::CullView MakeTestView(rg::PassType pass = rg::PassType::FORWARD)
	{
		const core::Vec3 eye =
		{
			.x = 0.0f,
			.y = 0.0f,
			.z = 10.0f,
		};

		const core::Mat4 viewProjection = Multiply
		(
			core::Perspective(core::PI * 0.5f, 1.0f, 0.1f, 100.0f),
			LookAt
			(
				eye,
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

		return rg::MakeCullView(viewProjection, eye, 100.0f, pass);
	}

	// Records the decoded stream as a list of draws with the mesh and pipeline in force.
	struct DrawRecorder
	{
		struct DrawCall
		{
			u32 m_Pipeline = 0;
			u32 m_Mesh = 0;
			u32 m_First = 0;
			u32 m_Count = 0;
		};

		u32 m_Pipeline = rg::INVALID_ROW;
		u32 m_Mesh = rg::INVALID_ROW;
		u32 m_SetPipelineCalls = 0;
		u32 m_SetMeshCalls = 0;
		std::vector<DrawCall> m_Draws;

		void SetPipeline(u32 id)
		{
			m_Pipeline = id;
			++m_SetPipelineCalls;
		}

		void SetMesh(u32 id)
		{
			m_Mesh = id;
			++m_SetMeshCalls;
		}

		void Draw(u32 first, u32 count)
		{
			m_Draws.push_back
			(
				{
					.m_Pipeline = m_Pipeline,
					.m_Mesh = m_Mesh,
					.m_First = first,
					.m_Count = count,
				}
			);
		}
	};

	constexpr u32 TEST_INSTANCE_COUNT = 4000;
} // namespace

TEST_CASE("MeshesAreWellFormed")
{
	for (u32 s = 0; s < rg::MESH_SHAPE_COUNT; ++s)
	{
		const rg::MeshGeometry mesh = rg::MakeMesh(static_cast<rg::MeshShape>(s));
		CHECK(!mesh.m_Vertices.empty());
		CHECK(mesh.m_Indices.size() % 3 == 0);
		CHECK(mesh.m_BoundingSphere.m_Radius > 0.0f);

		for (const u32 index : mesh.m_Indices)
		{
			REQUIRE(index < mesh.m_Vertices.size());
		}

		for (const rg::Vertex& v : mesh.m_Vertices)
		{
			const core::Vec3 n =
			{
				.x = v.m_Normal[0],
				.y = v.m_Normal[1],
				.z = v.m_Normal[2],
			};

			CHECK(std::fabs(Length(n) - 1.0f) < 1e-3f);
			const core::Vec3 p =
			{
				.x = v.m_Position[0],
				.y = v.m_Position[1],
				.z = v.m_Position[2],
			};

			CHECK(Length(p - mesh.m_BoundingSphere.m_Center) <= mesh.m_BoundingSphere.m_Radius + 1e-4f);
		}
	}
}

TEST_CASE("MeshWindingFacesOutwards")
{
	// For the convex shapes, every triangle's geometric normal agrees with the vertex normals (counter-clockwise front face).
	for (const rg::MeshShape shape : { rg::MeshShape::CUBE, rg::MeshShape::SPHERE, rg::MeshShape::CYLINDER })
	{
		const rg::MeshGeometry mesh = rg::MakeMesh(shape);

		for (size_t i = 0; i < mesh.m_Indices.size(); i += 3)
		{
			const rg::Vertex& a = mesh.m_Vertices[mesh.m_Indices[i]];
			const rg::Vertex& b = mesh.m_Vertices[mesh.m_Indices[i + 1]];
			const rg::Vertex& c = mesh.m_Vertices[mesh.m_Indices[i + 2]];
			const core::Vec3 pa =
			{
				.x = a.m_Position[0],
				.y = a.m_Position[1],
				.z = a.m_Position[2],
			};

			const core::Vec3 pb =
			{
				.x = b.m_Position[0],
				.y = b.m_Position[1],
				.z = b.m_Position[2],
			};

			const core::Vec3 pc =
			{
				.x = c.m_Position[0],
				.y = c.m_Position[1],
				.z = c.m_Position[2],
			};

			const core::Vec3 geometric = Cross(pb - pa, pc - pa);

			if (Length(geometric) < 1e-8f)
			{
				continue; // degenerate triangle at a pole
			}

			CHECK(Dot(geometric, core::Vec3{ a.m_Normal[0], a.m_Normal[1], a.m_Normal[2] }) > 0.0f);
		}
	}
}

TEST_CASE("FrustumAcceptsAndRejectsSpheres")
{
	const rg::CullView view = MakeTestView();
	CHECK(IsSphereInFrustum
	(
		view.m_Frustum,
		{
			{ 0, 0, 0 },
			1.0f,
		}
	));

	CHECK(IsSphereInFrustum
	(
		view.m_Frustum,
		{
			{ 0, 0, -90 },
			1.0f,
		}
	));

	CHECK(!IsSphereInFrustum
	(
		view.m_Frustum,
		{
			{ 0, 0, -120 },
			1.0f,
		}
	)); // beyond far

	CHECK(!IsSphereInFrustum
	(
		view.m_Frustum,
		{
			{ 0, 0, 20 },
			1.0f,
		}
	)); // behind the camera

	CHECK(!IsSphereInFrustum
	(
		view.m_Frustum,
		{
			{ 100, 0, 0 },
			1.0f,
		}
	)); // far to the right

	CHECK(IsSphereInFrustum
	(
		view.m_Frustum,
		{
			{ 10.5f, 0, 0 },
			1.0f,
		}
	)); // straddles the right plane (edge at x = 10)

	CHECK(!IsSphereInFrustum
	(
		view.m_Frustum,
		{
			{ 0, -100, 0 },
			1.0f,
		}
	));
}

TEST_CASE("DirtyRangesMergeAndClip")
{
	rg::DirtyRows dirty;
	rg::DirtyRowsReader reader;
	std::vector<rg::RowRange> ranges;
	rg::CollectDirtyRanges(dirty, reader, 1000, ranges); // a new reader gets every row
	REQUIRE(ranges.size() == 1);
	CHECK((ranges[0].m_First == 0 && ranges[0].m_Count == 1000));
	rg::MarkDirtyRowsSeen(dirty, reader);
	rg::CollectDirtyRanges(dirty, reader, 1000, ranges);
	CHECK(ranges.empty());
	rg::MarkDirty(dirty, 0);
	rg::MarkDirty(dirty, rg::DIRTY_BLOCK_ROWS + 3); // the next block: merges with block 0
	rg::MarkDirty(dirty, rg::DIRTY_BLOCK_ROWS * 3); // block 3: a separate run
	rg::CollectDirtyRanges(dirty, reader, 3 * rg::DIRTY_BLOCK_ROWS + 10, ranges);
	REQUIRE(ranges.size() == 2);
	CHECK((ranges[0].m_First == 0 && ranges[0].m_Count == 2 * rg::DIRTY_BLOCK_ROWS));
	// clipped to the row count
	CHECK((ranges[1].m_First == 3 * rg::DIRTY_BLOCK_ROWS && ranges[1].m_Count == 10));

	rg::MarkDirtyRowsSeen(dirty, reader);
	rg::CollectDirtyRanges(dirty, reader, 3 * rg::DIRTY_BLOCK_ROWS + 10, ranges);
	CHECK(ranges.empty());
}

// Two GPU mirrors of one instance table: each must get every change, whatever order they read in.
TEST_CASE("TwoReadersOfOneTableEachSeeEveryChange")
{
	constexpr u32 ROW_COUNT = 4 * rg::DIRTY_BLOCK_ROWS;
	rg::DirtyRows dirty;
	rg::DirtyRowsReader first;
	rg::DirtyRowsReader second;
	std::vector<rg::RowRange> ranges;
	rg::MarkDirtyRowsSeen(dirty, first);
	rg::MarkDirtyRowsSeen(dirty, second);

	// A change both have not seen; the first reader copies it, the second must still get it.
	rg::MarkDirty(dirty, rg::DIRTY_BLOCK_ROWS + 1);
	rg::CollectDirtyRanges(dirty, first, ROW_COUNT, ranges);
	REQUIRE(ranges.size() == 1);
	CHECK((ranges[0].m_First == rg::DIRTY_BLOCK_ROWS && ranges[0].m_Count == rg::DIRTY_BLOCK_ROWS));
	rg::MarkDirtyRowsSeen(dirty, first);
	rg::CollectDirtyRanges(dirty, first, ROW_COUNT, ranges);
	CHECK(ranges.empty());

	// A change after the first reader's read: the second reader gets both blocks, the first only the new one.
	rg::MarkDirty(dirty, 3 * rg::DIRTY_BLOCK_ROWS);
	rg::CollectDirtyRanges(dirty, second, ROW_COUNT, ranges);
	REQUIRE(ranges.size() == 2);
	CHECK(ranges[0].m_First == rg::DIRTY_BLOCK_ROWS);
	CHECK(ranges[1].m_First == 3 * rg::DIRTY_BLOCK_ROWS);
	rg::MarkDirtyRowsSeen(dirty, second);
	rg::CollectDirtyRanges(dirty, first, ROW_COUNT, ranges);
	REQUIRE(ranges.size() == 1);
	CHECK(ranges[0].m_First == 3 * rg::DIRTY_BLOCK_ROWS);

	// A reader that did not mark its read (a failed upload) gets the same rows again.
	rg::CollectDirtyRanges(dirty, first, ROW_COUNT, ranges);
	CHECK(ranges.size() == 1);
	rg::MarkDirtyRowsSeen(dirty, first);
	rg::CollectDirtyRanges(dirty, first, ROW_COUNT, ranges);
	CHECK(ranges.empty());
	rg::CollectDirtyRanges(dirty, second, ROW_COUNT, ranges);
	CHECK(ranges.empty());

	// A table rebuilt in place (same address, versions start over): the reader is new to it and gets every row.
	dirty = rg::DirtyRows{};
	rg::MarkDirty(dirty, 0);
	CHECK(rg::IsNewDirtyRowsReader(dirty, first));
	rg::CollectDirtyRanges(dirty, first, ROW_COUNT, ranges);
	REQUIRE(ranges.size() == 1);
	CHECK((ranges[0].m_First == 0 && ranges[0].m_Count == ROW_COUNT));

	// Rebuilt again, and the other reader reads it first, which moves the new table's version past what the first reader
	// saw of the old one: the first reader still gets every row.
	rg::MarkDirtyRowsSeen(dirty, first);
	dirty = rg::DirtyRows{};
	rg::MarkDirty(dirty, 0);
	rg::MarkDirtyRowsSeen(dirty, second);
	CHECK(rg::IsNewDirtyRowsReader(dirty, first));
	rg::CollectDirtyRanges(dirty, first, ROW_COUNT, ranges);
	REQUIRE(ranges.size() == 1);
	CHECK((ranges[0].m_First == 0 && ranges[0].m_Count == ROW_COUNT));
}

TEST_CASE("StaleMeshHandleIsRejected")
{
	rg::MeshTable meshes = rg::CreateMeshTable(4);
	const rg::MeshHandle mesh = rg::AddMesh(meshes, rg::MakeMesh(rg::MeshShape::CUBE));
	rg::MaterialTable materials = rg::CreateMaterialTable(4);
	const rg::MaterialHandle material = rg::AddMaterial(materials, {});
	rg::InstanceTable instances;
	CHECK
	(
		rg::AddInstance
		(
			instances,
			meshes,
			{
				.m_Mesh = mesh,
				.m_Material = material,
				.m_WorldFromLocal = core::Affine{},
			}
		) == 0
	);

	core::FreeHandle(meshes.m_Pool, mesh);
	CHECK
	(
		rg::AddInstance
		(
			instances,
			meshes,
			{
				.m_Mesh = mesh,
				.m_Material = material,
				.m_WorldFromLocal = core::Affine{},
			}
		) == rg::INVALID_ROW
	);

	rg::DestroyMaterialTable(materials);
	rg::DestroyMeshTable(meshes);
}

TEST_CASE("TransformsOfARemovedMeshAreSkipped")
{
	constexpr f32 MOVED_X = 5.0f;
	rg::MeshTable meshes = rg::CreateMeshTable(4);
	const rg::MeshHandle removed = rg::AddMesh(meshes, rg::MakeMesh(rg::MeshShape::CUBE));
	const rg::MeshHandle kept = rg::AddMesh(meshes, rg::MakeMesh(rg::MeshShape::CUBE));
	rg::MaterialTable materials = rg::CreateMaterialTable(4);
	const rg::MaterialHandle material = rg::AddMaterial(materials, {});
	rg::InstanceTable instances;
	const u32 stale = rg::AddInstance
	(
		instances,
		meshes,
		{
			.m_Mesh = removed,
			.m_Material = material,
			.m_WorldFromLocal = core::Affine{},
		}
	);

	const u32 live = rg::AddInstance
	(
		instances,
		meshes,
		{
			.m_Mesh = kept,
			.m_Material = material,
			.m_WorldFromLocal = core::Affine{},
		}
	);

	const f32 staleBoundsX = instances.m_BoundsX[stale];
	const f32 staleBoundsRadius = instances.m_BoundsRadius[stale];
	const f32 liveBoundsX = instances.m_BoundsX[live];

	// The next mesh takes the freed slot, so only the generation tells the two apart.
	CHECK(rg::RemoveMesh(meshes, removed));
	const rg::MeshHandle replacement = rg::AddMesh(meshes, rg::MakeMesh(rg::MeshShape::SPHERE));
	REQUIRE(replacement.m_Index == removed.m_Index);

	const core::Affine moved = core::MakeAffine
	(
		{
			.x = MOVED_X,
			.y = 0.0f,
			.z = 0.0f,
		},
		0.0f,
		1.0f
	);

	rg::DirtyRowsReader reader;
	rg::MarkDirtyRowsSeen(instances.m_DirtyRows, reader);
	rg::SetTransform(instances, meshes, stale, moved);
	std::vector<rg::RowRange> dirtyRanges;
	rg::CollectDirtyRanges(instances.m_DirtyRows, reader, rg::InstanceRowCount(instances), dirtyRanges);
	CHECK(dirtyRanges.empty());
	CHECK(instances.m_BoundsX[stale] == staleBoundsX);
	CHECK(instances.m_BoundsRadius[stale] == staleBoundsRadius);
	CHECK(instances.m_WorldFromLocal[stale].m_Values[3] == 0.0f);

	// A batch skips the stale row and still moves the live one that shares it.
	const u32 rows[2] = { stale, live };
	const core::Affine transforms[2] = { moved, moved };
	rg::SetTransforms(instances, meshes, rows, transforms, 2);
	CHECK(instances.m_BoundsX[stale] == staleBoundsX);
	CHECK(instances.m_BoundsRadius[stale] == staleBoundsRadius);
	CHECK(instances.m_WorldFromLocal[stale].m_Values[3] == 0.0f);
	CHECK(instances.m_WorldFromLocal[live].m_Values[3] == MOVED_X);
	CHECK(std::fabs(instances.m_BoundsX[live] - (liveBoundsX + MOVED_X)) < 1e-4f);
	rg::DestroyMaterialTable(materials);
	rg::DestroyMeshTable(meshes);
}

TEST_CASE("AHiddenRowTakesNewTransforms")
{
	constexpr f32 MOVED_X = 5.0f;
	rg::MeshTable meshes = rg::CreateMeshTable(2);
	const rg::MeshHandle mesh = rg::AddMesh(meshes, rg::MakeMesh(rg::MeshShape::CUBE));
	rg::MaterialTable materials = rg::CreateMaterialTable(2);
	const rg::MaterialHandle material = rg::AddMaterial(materials, {});
	rg::InstanceTable instances;
	const rg::InstanceDesc hiddenDesc =
	{
		.m_Mesh = mesh,
		.m_Material = material,
		.m_WorldFromLocal = core::Affine{},
		.m_PassMask = 0,
	};

	const u32 rows[2] =
	{
		rg::AddInstance(instances, meshes, hiddenDesc),
		rg::AddInstance(instances, meshes, hiddenDesc),
	};

	const f32 boundsX = instances.m_BoundsX[rows[0]];

	// One row through each of the two writers.
	const core::Affine moved = core::MakeAffine
	(
		{
			.x = MOVED_X,
			.y = 0.0f,
			.z = 0.0f,
		},
		0.0f,
		1.0f
	);

	rg::SetTransform(instances, meshes, rows[0], moved);
	rg::SetTransforms(instances, meshes, &rows[1], &moved, 1);

	for (const u32 row : rows)
	{
		CHECK(instances.m_WorldFromLocal[row].m_Values[3] == MOVED_X);
		CHECK(std::fabs(instances.m_BoundsX[row] - (boundsX + MOVED_X)) < 1e-4f);
		CHECK(instances.m_PassMask[row] == 0);
	}

	// A freed row is still left alone.
	rg::RemoveInstance(instances, rows[0]);
	rg::SetTransform(instances, meshes, rows[0], core::Affine{});
	CHECK(instances.m_WorldFromLocal[rows[0]].m_Values[3] == MOVED_X);
	rg::DestroyMaterialTable(materials);
	rg::DestroyMeshTable(meshes);
}

TEST_CASE("RowsOfARemovedMeshAreNotDrawn")
{
	rg::MeshTable meshes = rg::CreateMeshTable(4);
	const rg::MeshHandle removed = rg::AddMesh(meshes, rg::MakeMesh(rg::MeshShape::CUBE));
	rg::MaterialTable materials = rg::CreateMaterialTable(4);
	const rg::MaterialHandle material = rg::AddMaterial(materials, {});
	rg::InstanceTable instances;
	const u32 stale = rg::AddInstance
	(
		instances,
		meshes,
		{
			.m_Mesh = removed,
			.m_Material = material,
			.m_WorldFromLocal = core::Affine{},
		}
	);

	// The next mesh takes the freed slot, so only the generation tells the two apart.
	CHECK(rg::RemoveMesh(meshes, removed));
	const rg::MeshHandle replacement = rg::AddMesh(meshes, rg::MakeMesh(rg::MeshShape::SPHERE));
	REQUIRE(replacement.m_Index == removed.m_Index);
	const u32 live = rg::AddInstance
	(
		instances,
		meshes,
		{
			.m_Mesh = replacement,
			.m_Material = material,
			.m_WorldFromLocal = core::Affine{},
		}
	);

	rg::DirtyRowsReader reader;
	rg::MarkDirtyRowsSeen(instances.m_DirtyRows, reader);
	rg::HideInstancesOfRemovedMeshes(instances, meshes);

	rg::FrameScratch scratch;
	rg::DrawList stream;
	rg::FrameStats stats;
	rg::PrepareDrawStream(instances, materials, MakeTestView(), scratch, stream, stats);
	REQUIRE(stream.m_InstanceRows.size() == 1);
	CHECK(stream.m_InstanceRows[0] == live);

	// The GPU kernels read the cull records, which are uploaded for dirty rows only.
	std::vector<rg::RowRange> dirtyRanges;
	rg::CollectDirtyRanges(instances.m_DirtyRows, reader, rg::InstanceRowCount(instances), dirtyRanges);
	CHECK_FALSE(dirtyRanges.empty());
	rg::CullRecordGPU records[2] = {};
	rg::PackCullRecords(instances, { .m_First = 0, .m_Count = 2 }, records);
	CHECK(records[stale].m_PassMask == 0);
	CHECK(records[live].m_PassMask == rg::PassBit(rg::PassType::FORWARD));

	// The hidden row still belongs to its owner, who frees it once.
	CHECK(rg::LiveInstanceCount(instances) == 2);
	rg::RemoveInstance(instances, stale);
	rg::RemoveInstance(instances, stale);
	CHECK(rg::LiveInstanceCount(instances) == 1);
	CHECK(instances.m_FreeRows.size() == 1);
	rg::DestroyMaterialTable(materials);
	rg::DestroyMeshTable(meshes);
}

TEST_CASE("RemovedRowsAreReused")
{
	rg::MeshTable meshes = rg::CreateMeshTable(4);
	const rg::MeshHandle mesh = rg::AddMesh(meshes, rg::MakeMesh(rg::MeshShape::CUBE));
	rg::MaterialTable materials = rg::CreateMaterialTable(4);
	const rg::MaterialHandle material = rg::AddMaterial(materials, {});
	rg::InstanceTable instances;
	const u32 a = rg::AddInstance
	(
		instances,
		meshes,
		{
			.m_Mesh = mesh,
			.m_Material = material,
			.m_WorldFromLocal = core::Affine{},
		}
	);

	const u32 b = rg::AddInstance
	(
		instances,
		meshes,
		{
			.m_Mesh = mesh,
			.m_Material = material,
			.m_WorldFromLocal = core::Affine{},
		}
	);

	CHECK((a == 0 && b == 1 && rg::LiveInstanceCount(instances) == 2));
	rg::RemoveInstance(instances, a);
	CHECK(rg::LiveInstanceCount(instances) == 1);
	std::vector<u32> visible;
	rg::CullInstances(instances, MakeTestView(), visible);
	REQUIRE(visible.size() == 1);
	CHECK(visible[0] == b); // the removed row has pass mask 0
	CHECK
	(
		rg::AddInstance
		(
			instances,
			meshes,
			{
				.m_Mesh = mesh,
				.m_Material = material,
				.m_WorldFromLocal = core::Affine{},
			}
		) == a
	); // reused, row ids stay put

	rg::DestroyMaterialTable(materials);
	rg::DestroyMeshTable(meshes);
}

TEST_CASE("RemovedMeshGeometryIsReused")
{
	rg::MeshTable meshes = rg::CreateMeshTable(4);
	const rg::MeshGeometry cube = rg::MakeMesh(rg::MeshShape::CUBE);
	const rg::MeshHandle first = rg::AddMesh(meshes, cube);
	const rg::MeshHandle second = rg::AddMesh(meshes, cube);
	const size_t vertexRows = meshes.m_Vertices.size();
	const size_t indexRows = meshes.m_Indices.size();
	const i32 firstBase = core::FindHandlePoolItem(meshes.m_Pool, first)->m_BaseVertex;
	CHECK(vertexRows == 2 * cube.m_Vertices.size());

	const u32 versionBeforeRemove = meshes.m_GeometryVersion;
	CHECK(rg::RemoveMesh(meshes, first));
	// the cull records are indexed by slot and must follow
	CHECK(meshes.m_GeometryVersion != versionBeforeRemove);

	CHECK_FALSE(rg::RemoveMesh(meshes, first)); // stale handle
	CHECK(meshes.m_FreeVertices.size() == 1);

	// Same size: the hole is filled, the arrays do not grow, and the change log names exactly that hole.
	const rg::MeshHandle third = rg::AddMesh(meshes, cube);
	CHECK(meshes.m_Vertices.size() == vertexRows);
	CHECK(meshes.m_Indices.size() == indexRows);
	CHECK(meshes.m_FreeVertices.empty());
	CHECK(meshes.m_FreeIndices.empty());
	const rg::MeshRecord* record = core::FindHandlePoolItem(meshes.m_Pool, third);
	REQUIRE(record != nullptr);
	CHECK(record->m_BaseVertex == firstBase);
	REQUIRE_FALSE(meshes.m_GeometryChanges.empty());
	CHECK(meshes.m_GeometryChanges.back().m_Vertices.m_First == static_cast<u32>(firstBase));
	CHECK(meshes.m_GeometryChanges.back().m_Vertices.m_Count == cube.m_Vertices.size());

	// Bigger than any hole: appended.
	CHECK(rg::RemoveMesh(meshes, second));
	const rg::MeshGeometry sphere = rg::MakeMesh(rg::MeshShape::SPHERE);
	REQUIRE(sphere.m_Vertices.size() > cube.m_Vertices.size());
	const rg::MeshHandle large = rg::AddMesh(meshes, sphere);
	CHECK(core::FindHandlePoolItem(meshes.m_Pool, large)->m_BaseVertex == static_cast<i32>(vertexRows));

	rg::DestroyMeshTable(meshes);
}

TEST_CASE("NeighbouringFreedMeshRangesMerge")
{
	rg::MeshTable meshes = rg::CreateMeshTable(8);
	const rg::MeshGeometry cube = rg::MakeMesh(rg::MeshShape::CUBE);
	const rg::MeshHandle a = rg::AddMesh(meshes, cube);
	const rg::MeshHandle b = rg::AddMesh(meshes, cube);
	const rg::MeshHandle c = rg::AddMesh(meshes, cube);
	CHECK(rg::RemoveMesh(meshes, c));
	CHECK(rg::RemoveMesh(meshes, a));
	CHECK(meshes.m_FreeVertices.size() == 2);
	CHECK(rg::RemoveMesh(meshes, b)); // joins both neighbours into one hole
	REQUIRE(meshes.m_FreeVertices.size() == 1);
	CHECK((meshes.m_FreeVertices[0].m_First == 0 &&
		meshes.m_FreeVertices[0].m_Count == 3 * cube.m_Vertices.size()));

	REQUIRE(meshes.m_FreeIndices.size() == 1);
	CHECK(meshes.m_FreeIndices[0].m_Count == 3 * cube.m_Indices.size());
	rg::DestroyMeshTable(meshes);
}

TEST_CASE("GeometryChangeLogIsBounded")
{
	rg::MeshTable meshes = rg::CreateMeshTable(4);
	const rg::MeshGeometry cube = rg::MakeMesh(rg::MeshShape::CUBE);

	for (u32 i = 0; i < rg::MAX_GEOMETRY_CHANGES + 5; ++i)
	{
		const rg::MeshHandle mesh = rg::AddMesh(meshes, cube);
		CHECK(rg::RemoveMesh(meshes, mesh));
	}

	CHECK(meshes.m_GeometryChanges.size() == rg::MAX_GEOMETRY_CHANGES);
	CHECK(meshes.m_ChangeLogBaseVersion > 0); // a mirror at version 0 must upload everything
	rg::DestroyMeshTable(meshes);
}

TEST_CASE("CullMatchesTheBruteForceTest")
{
	rg::StressScene scene;
	rg::CreateStressScene(scene, { .m_InstanceCount = TEST_INSTANCE_COUNT }, 1.0f);
	const rg::CullView view =
		rg::MakeCullView(scene.m_ViewProjection, scene.m_CameraPosition, scene.m_FarDistance, rg::PassType::FORWARD);

	std::vector<u32> visible;
	rg::CullInstances(scene.m_Instances, view, visible);
	std::vector<u32> expected;

	for (u32 row = 0; row < rg::InstanceRowCount(scene.m_Instances); ++row)
	{
		const core::Sphere sphere =
		{
			.m_Center =
			{
				.x = scene.m_Instances.m_BoundsX[row],
				.y = scene.m_Instances.m_BoundsY[row],
				.z = scene.m_Instances.m_BoundsZ[row],
			},
			.m_Radius = scene.m_Instances.m_BoundsRadius[row],
		};

		if (IsSphereInFrustum(view.m_Frustum, sphere))
		{
			expected.push_back(row);
		}
	}

	CHECK(visible == expected);
	// the camera sees part of the scene
	CHECK((!visible.empty() && visible.size() < TEST_INSTANCE_COUNT));

	rg::DestroyStressScene(scene);
}

TEST_CASE("PassMaskFiltersInstances")
{
	rg::StressScene scene;
	rg::CreateStressScene(scene, { .m_InstanceCount = 500 }, 1.0f);
	const rg::CullView depth =
		rg::MakeCullView(scene.m_ViewProjection, scene.m_CameraPosition, scene.m_FarDistance, rg::PassType::DEPTH);

	std::vector<u32> visible;
	rg::CullInstances(scene.m_Instances, depth, visible);
	CHECK(visible.empty()); // the stress scene draws in the forward pass only
	rg::DestroyStressScene(scene);
}

TEST_CASE("SortKeyFieldsRoundTrip")
{
	const u64 key = rg::MakeSortKey
	(
		{
			.m_Pass = 2,
			.m_Pipeline = 7,
			.m_Mesh = 1234,
			.m_Material = 4321,
			.m_NormalizedDepth = 0.5f,
		}
	);

	CHECK(rg::SortKeyPipeline(key) == 7);
	CHECK(rg::SortKeyMesh(key) == 1234);
	CHECK
	(
		rg::MakeSortKey({ .m_Mesh = 1 }) > rg::MakeSortKey
		(
			{
				.m_Mesh = 0,
				.m_Material = 65535,
				.m_NormalizedDepth = 1.0f,
			}
		)
	); // mesh outranks material and depth

	CHECK
	(
		rg::MakeSortKey({ .m_NormalizedDepth = 0.2f }) < rg::MakeSortKey({ .m_NormalizedDepth = 0.3f })
	); // nearer sorts first
}

TEST_CASE("SPIRVBlobsAreCheckedBeforeTheDriverSeesThem")
{
	constexpr u32 MAGIC = render::vulkan::SPIRV_MAGIC_NUMBER;
	const u32 valid[] = { MAGIC, 0x00010500u, 0u, 8u, 0u, 0x00020011u };
	const u32 wrongMagic[] = { 0u, 0u, 0u, 0u, 0u, 0u };
	CHECK(render::vulkan::IsPlausibleSPIRVModule(valid, sizeof valid));
	CHECK_FALSE(render::vulkan::IsPlausibleSPIRVModule(nullptr, sizeof valid));
	CHECK_FALSE(render::vulkan::IsPlausibleSPIRVModule(valid, 0));
	CHECK_FALSE(render::vulkan::IsPlausibleSPIRVModule(valid, sizeof valid - 1)); // a truncated file
	CHECK_FALSE(render::vulkan::IsPlausibleSPIRVModule(valid, render::vulkan::SPIRV_HEADER_BYTES)); // header only
	CHECK_FALSE(render::vulkan::IsPlausibleSPIRVModule(wrongMagic, sizeof wrongMagic));

	const u8* misaligned = reinterpret_cast<const u8*>(valid) + 1;
	CHECK_FALSE(render::vulkan::IsPlausibleSPIRVModule(misaligned, sizeof valid - 4));

	CHECK(render::vulkan::IsValidEntryPointName("main"));
	CHECK_FALSE(render::vulkan::IsValidEntryPointName(nullptr));
	CHECK_FALSE(render::vulkan::IsValidEntryPointName(""));
	const std::string longest(render::vulkan::MAX_ENTRY_POINT_LENGTH, 'a');
	CHECK(render::vulkan::IsValidEntryPointName(longest.c_str()));
	const std::string tooLong(render::vulkan::MAX_ENTRY_POINT_LENGTH + 1, 'a');
	CHECK_FALSE(render::vulkan::IsValidEntryPointName(tooLong.c_str()));
}

TEST_CASE("InverseFarDistanceIsZeroForAFarDistanceThatCannotNormalize")
{
	CHECK(rg::InverseFarDistance(4.0f) == 0.25f);
	CHECK(rg::InverseFarDistance(0.0f) == 0.0f);
	CHECK(rg::InverseFarDistance(-5.0f) == 0.0f);
	CHECK(rg::InverseFarDistance(std::numeric_limits<f32>::infinity()) == 0.0f);
	CHECK(rg::InverseFarDistance(std::numeric_limits<f32>::quiet_NaN()) == 0.0f);
}

TEST_CASE("SortKeyMasksFieldsToTheirWidths")
{
	// an oversized mesh index must not leak into the pipeline field (or any other neighbour)
	const u32 oversizedMesh = (1u << rg::KEY_BITS_MESH) + 5u;
	const u64 key = rg::MakeSortKey({ .m_Pipeline = 3, .m_Mesh = oversizedMesh });
	CHECK(rg::SortKeyPipeline(key) == 3u);
	CHECK(rg::SortKeyMesh(key) == 5u);
	CHECK(rg::SortKeyLOD(key) == 0u);
}

TEST_CASE("SortKeyHandlesNonFiniteDepth")
{
	const f32 nan = std::numeric_limits<f32>::quiet_NaN();
	CHECK(rg::MakeSortKey({ .m_NormalizedDepth = nan }) == rg::MakeSortKey({ .m_NormalizedDepth = 0.0f }));
	CHECK
	(
		rg::MakeSortKey({ .m_NormalizedDepth = std::numeric_limits<f32>::infinity() }) ==
		rg::MakeSortKey({ .m_NormalizedDepth = 1.0f })
	);
}

TEST_CASE("ThermalPressureCoarsensTheCpuLevelOfDetail")
{
	// One cube with three simplified levels (6, 3 and 3 indices) at the origin, seen from z = 10.
	// MakeTestView has a 90 degree field of view on a 1000 pixel high target: a local error e shows about 60 e pixels,
	// so the levels show about 0.6, 1.5 and 3 pixels.
	constexpr f32 TARGET_HEIGHT_PIXELS = 1000.0f;
	rg::MeshTable meshes = rg::CreateMeshTable(4);
	const u32 indices[] = { 0, 1, 2, 0, 2, 3 };
	const std::vector<rg::MeshLODSource> lods =
	{
		{
			.m_Indices = indices,
			.m_IndexCount = 6,
			.m_Error = 0.01f,
		},
		{
			.m_Indices = indices,
			.m_IndexCount = 3,
			.m_Error = 0.025f,
		},
		{
			.m_Indices = indices,
			.m_IndexCount = 3,
			.m_Error = 0.05f,
		},
	};

	const rg::MeshHandle mesh = rg::AddMesh(meshes, rg::MakeMesh(rg::MeshShape::CUBE), lods);
	rg::MaterialTable materials = rg::CreateMaterialTable(4);
	const rg::MaterialHandle material = rg::AddMaterial(materials, {});
	rg::InstanceTable instances;
	const u32 row = rg::AddInstance
	(
		instances,
		meshes,
		{
			.m_Mesh = mesh,
			.m_Material = material,
			.m_WorldFromLocal = core::Affine{},
		}
	);

	REQUIRE(row != rg::INVALID_ROW);
	const auto drawnLevel = [&](const platform::ThermalState& thermal, u64& triangles)
	{
		rg::CullView view = MakeTestView();
		view.m_Meshes = &meshes;
		view.m_PixelsPerWorldUnit = TARGET_HEIGHT_PIXELS * 0.5f; // projection scale 1 at 90 degrees
		// What the editor does every frame (EditorHostFrameLoop.cpp): the renderer's tolerance times the thermal factor.
		view.m_LodMaxErrorPixels = rg::LOD_MAX_ERROR_PIXELS * platform::GetLODErrorScale(thermal, platform::ThermalPolicy{});

		rg::FrameScratch scratch;
		rg::DrawList stream;
		rg::FrameStats stats;
		rg::PrepareDrawStream(instances, materials, view, scratch, stream, stats);
		triangles = rg::CountStreamTriangles(stream, meshes);
		REQUIRE(scratch.m_Items.size() == 1);

		return rg::SortKeyLOD(scratch.m_Items[0].m_Key);
	};

	platform::ThermalState cool;
	cool.m_Level = platform::ThermalLevel::NONE;
	platform::ThermalState severe;
	severe.m_Level = platform::ThermalLevel::SEVERE; // factor 2
	platform::ThermalState emergency;
	emergency.m_Level = platform::ThermalLevel::EMERGENCY; // factor 4
	u64 coolTriangles = 0;
	u64 severeTriangles = 0;
	u64 emergencyTriangles = 0;
	CHECK(drawnLevel(cool, coolTriangles) == 1);
	CHECK(drawnLevel(severe, severeTriangles) == 2);
	CHECK(drawnLevel(emergency, emergencyTriangles) == 3);
	CHECK(coolTriangles == 2);
	CHECK(severeTriangles == 1);
	CHECK(emergencyTriangles == 1);
	// The model viewer's choice (SelectLODByErrors) follows the same factor: relative errors of a unit-radius mesh at
	// distance 10.
	const f32 relativeErrors[] = { 0.012f, 0.03f, 0.06f };
	const auto viewerLevel = [&](const platform::ThermalState& thermal)
	{
		return rg::SelectLODByErrors
		(
			relativeErrors,
			3,
			1.0f,
			10.0f,
			TARGET_HEIGHT_PIXELS * 0.5f,
			rg::LOD_MAX_ERROR_PIXELS * platform::GetLODErrorScale(thermal, platform::ThermalPolicy{})
		);
	};

	CHECK(viewerLevel(cool) == 1);
	CHECK(viewerLevel(severe) == 2);
	CHECK(viewerLevel(emergency) == 3);
	// Without the mesh table or with a zero tolerance the CPU path keeps the full mesh.
	rg::CullView fullView = MakeTestView();
	CHECK(rg::SelectInstanceLOD(instances, fullView, row) == 0);
	fullView.m_Meshes = &meshes;
	CHECK(rg::SelectInstanceLOD(instances, fullView, row) == 0);
	rg::DestroyMaterialTable(materials);
	rg::DestroyMeshTable(meshes);
}

TEST_CASE("RadixSortIsStableAndMatchesStdSort")
{
	std::vector<rg::DrawItem> items;
	u32 state = 7;

	for (u32 i = 0; i < 20000; ++i)
	{
		state = state * 1664525u + 1013904223u;
		// Few distinct keys, so ties are common and stability matters; high bits set to exercise every digit.
		items.push_back({ .m_Key = (static_cast<u64>(state >> 20) << 40) | (state & 0xff), .m_InstanceRow = i });
	}

	std::vector<rg::DrawItem> expected = items;
	std::stable_sort
	(
		expected.begin(),
		expected.end(),
		[](const rg::DrawItem& a, const rg::DrawItem& b)
		{
			return a.m_Key < b.m_Key;
		}
	);

	std::vector<rg::DrawItem> scratch;
	std::vector<u32> histogram;
	rg::SortDrawItems(items, scratch, histogram);
	REQUIRE(items.size() == expected.size());
	bool same = true;

	for (size_t i = 0; i < items.size(); ++i)
	{
		same = same && items[i].m_Key == expected[i].m_Key && items[i].m_InstanceRow == expected[i].m_InstanceRow;
	}

	CHECK(same);
}

TEST_CASE("DrawStreamGroupsByMeshAndIsDeltaEncoded")
{
	rg::StressScene scene;
	rg::CreateStressScene(scene, { .m_InstanceCount = TEST_INSTANCE_COUNT }, 1.0f);
	const rg::CullView view =
		rg::MakeCullView(scene.m_ViewProjection, scene.m_CameraPosition, scene.m_FarDistance, rg::PassType::FORWARD);

	rg::FrameScratch scratch;
	rg::DrawList stream;
	rg::FrameStats stats;
	rg::PrepareDrawStream(scene.m_Instances, scene.m_Materials, view, scratch, stream, stats);
	CHECK(stats.m_InstancesVisible == stream.m_InstanceRows.size());

	DrawRecorder recorder;
	rg::RunDrawList(stream, recorder);
	CHECK(recorder.m_Draws.size() == stream.m_DrawCount);
	CHECK(stream.m_DrawCount <= rg::MESH_SHAPE_COUNT); // one draw per mesh: material does not split draws
	CHECK(recorder.m_SetPipelineCalls == 1); // one pipeline, set once
	CHECK(recorder.m_SetMeshCalls == stream.m_DrawCount);
	u32 expectedFirst = 0;

	for (const DrawRecorder::DrawCall& draw : recorder.m_Draws)
	{
		CHECK(draw.m_First == expectedFirst); // delta encoding: first instance = running total
		expectedFirst += draw.m_Count;

		for (u32 i = 0; i < draw.m_Count; ++i)
		{
			const u32 row = stream.m_InstanceRows[draw.m_First + i];
			REQUIRE(scene.m_Instances.m_Mesh[row] == draw.m_Mesh);
		}
	}

	CHECK(expectedFirst == stats.m_InstancesVisible);
	CHECK(rg::CountStreamTriangles(stream, scene.m_Meshes) > 0);
	rg::DestroyStressScene(scene);
}

TEST_CASE("StressSceneCanSplitShapesAcrossMeshSlots")
{
	constexpr u32 INSTANCE_COUNT = 2000;
	constexpr u32 MESH_COUNT = 64;
	rg::StressScene scene;
	rg::CreateStressScene(scene, { .m_InstanceCount = INSTANCE_COUNT, .m_MeshCount = MESH_COUNT }, 1.0f);

	std::vector<rg::MeshRecordGPU> packedMeshes;
	rg::PackMeshRecordsGPU(scene.m_Meshes, packedMeshes);
	REQUIRE(packedMeshes.size() == MESH_COUNT);

	for (u32 row = 0; row < INSTANCE_COUNT; ++row)
	{
		const u32 mesh = scene.m_Instances.m_Mesh[row];
		const u32 shape = scene.m_SourceInstances[row].m_Shape;
		const rg::MeshGeometry shapeGeometry = rg::MakeMesh(static_cast<rg::MeshShape>(shape));
		CHECK(scene.m_Meshes.m_Pool.m_Items[mesh].m_IndexCount == shapeGeometry.m_Indices.size());
	}

	rg::CullView view =
		rg::MakeCullView(scene.m_ViewProjection, scene.m_CameraPosition, scene.m_FarDistance, rg::PassType::FORWARD);

	for (u32 plane = 0; plane < 6; ++plane)
	{
		view.m_Frustum.m_Planes[plane][3] = 1e9f;
	}

	rg::FrameScratch scratch;
	rg::DrawList stream;
	rg::FrameStats stats;
	rg::PrepareDrawStream(scene.m_Instances, scene.m_Materials, view, scratch, stream, stats);
	CHECK(stats.m_InstancesVisible == INSTANCE_COUNT);
	CHECK(stream.m_DrawCount == MESH_COUNT);
	rg::DestroyStressScene(scene);

	rg::CreateStressScene(scene, { .m_InstanceCount = INSTANCE_COUNT, .m_MeshCount = 0 }, 1.0f);
	view = rg::MakeCullView(scene.m_ViewProjection, scene.m_CameraPosition, scene.m_FarDistance, rg::PassType::FORWARD);

	for (u32 plane = 0; plane < 6; ++plane)
	{
		view.m_Frustum.m_Planes[plane][3] = 1e9f;
	}

	rg::PrepareDrawStream(scene.m_Instances, scene.m_Materials, view, scratch, stream, stats);
	CHECK(stats.m_InstancesVisible == INSTANCE_COUNT);
	CHECK(stream.m_DrawCount == rg::MESH_SHAPE_COUNT);
	rg::DestroyStressScene(scene);
}

TEST_CASE("EmptyViewMakesAnEmptyStream")
{
	rg::StressScene scene;
	rg::CreateStressScene(scene, { .m_InstanceCount = 100 }, 1.0f);
	rg::CullView view =
		rg::MakeCullView(scene.m_ViewProjection, scene.m_CameraPosition, scene.m_FarDistance, rg::PassType::FORWARD);

	for (u32 p = 0; p < 6; ++p)
	{
		view.m_Frustum.m_Planes[p][3] = -1e9f; // nothing is inside
	}

	rg::FrameScratch scratch;
	rg::DrawList stream;
	rg::FrameStats stats;
	rg::PrepareDrawStream(scene.m_Instances, scene.m_Materials, view, scratch, stream, stats);
	CHECK(stream.m_Words.empty());
	CHECK(stats.m_InstancesVisible == 0);
	CHECK(stats.m_DrawCalls == 0);
	rg::DestroyStressScene(scene);
}

// Reusing the histogram preserves stable ordering and its storage.
TEST_CASE("SortDrawItemsReusesTheCallersHistogramAndKeepsStableOrder")
{
	std::vector<rg::DrawItem> first;

	for (u32 i = 0; i < 300; ++i)
	{
		rg::DrawItem item{};
		item.m_Key = (static_cast<u64>(i) * 2654435761ull) ^ (static_cast<u64>(i) << 40);
		item.m_InstanceRow = i;
		first.push_back(item);
	}

	std::vector<rg::DrawItem> second = first;
	std::vector<rg::DrawItem> scratch;
	std::vector<u32> histogram;
	rg::SortDrawItems(first, scratch, histogram);
	// the counting scratch lives in the caller's vector, not in a thread_local
	CHECK(!histogram.empty());

	// Verify the order independently of the second sort.
	const auto isKeyOrdered = [](const rg::DrawItem& a, const rg::DrawItem& b)
	{
		return a.m_Key < b.m_Key;
	};

	CHECK(std::is_sorted(first.begin(), first.end(), isKeyOrdered));

	std::vector<rg::DrawItem> scratchTwo;
	const u32* storage = histogram.data();
	rg::SortDrawItems(second, scratchTwo, histogram);
	CHECK(storage == histogram.data());
	bool same = first.size() == second.size();

	for (size_t i = 0; same && i < first.size(); ++i)
	{
		same = first[i].m_Key == second[i].m_Key && first[i].m_InstanceRow == second[i].m_InstanceRow;
	}

	CHECK(same);
}

// ------------------------------------------------------------------------------------------------ texture sizes and uploads
namespace
{
	constexpr u32 TEST_RING_BYTES = 32u * 1024u * 1024u; // the device's UPLOAD_RING_BYTES

	// The bands must cover rows [0, height) in order, once each, start on block rows, and fit the ring.
	bool BandsCoverTheLevel
	(
		const std::vector<rg::TextureUploadRegion>& regions,
		u32 width,
		u32 height,
		rg::TextureFormat format,
		u32 ringBytes
	)
	{
		const rg::TextureFormatInfo info = rg::GetTextureFormatInfo(format);
		u32 nextRow = 0;
		u64 nextOffset = 0;

		for (const rg::TextureUploadRegion& region : regions)
		{
			const u32 blockRows = (region.m_RowCount + info.m_BlockHeight - 1) / info.m_BlockHeight;
			const bool isOk = region.m_FirstRow == nextRow &&
				region.m_FirstRow % info.m_BlockHeight == 0 &&
				region.m_RowCount > 0 &&
				region.m_Bytes <= ringBytes &&
				region.m_SourceOffset == nextOffset &&
				region.m_Bytes == blockRows * rg::BlockRowBytes(format, width);

			if (!isOk)
			{
				return false;
			}

			nextRow += region.m_RowCount;
			nextOffset += region.m_Bytes;
		}

		return nextRow == height && nextOffset == rg::TextureLevelBytes(format, width, height);
	}
} // namespace

TEST_CASE("SceneDepthFormatFallsBackToD16WithoutD32FSupport")
{
	rg::Capabilities capabilities;
	CHECK(rg::ChooseSceneDepthFormat(capabilities) == rg::TextureFormat::D16);
	capabilities.m_SupportsD32FDepth = true;
	CHECK(rg::ChooseSceneDepthFormat(capabilities) == rg::TextureFormat::D32F);
	capabilities.m_SupportsD32FDepth = false;
	CHECK(rg::ChooseSceneDepthFormat(capabilities) == rg::TextureFormat::D16);
}

TEST_CASE("BytesPerPixelMatchesTheFormats")
{
	CHECK(rg::BytesPerPixel(rg::TextureFormat::RGBA8) == 4);
	CHECK(rg::BytesPerPixel(rg::TextureFormat::RGBA8_SRGB) == 4);
	// RGBA16F is 8 bytes per pixel
	CHECK(rg::BytesPerPixel(rg::TextureFormat::RGBA16F) == 8);

	CHECK(rg::BytesPerPixel(rg::TextureFormat::RGBA32F) == 16);
	CHECK(rg::BytesPerPixel(rg::TextureFormat::R32F) == 4);
	CHECK(rg::BytesPerPixel(rg::TextureFormat::RG16F) == 4);
	CHECK(rg::BytesPerPixel(rg::TextureFormat::RG11B10F) == 4);
	CHECK(rg::BytesPerPixel(rg::TextureFormat::D32F) == 4);
	CHECK(rg::BytesPerPixel(rg::TextureFormat::D16) == 2);
	CHECK(rg::IsDepthFormat(rg::TextureFormat::D16));
	CHECK(rg::TextureLevelBytes(rg::TextureFormat::D16, 2048, 2048) == 8ull * 1024 * 1024);
	CHECK(rg::BytesPerPixel(rg::TextureFormat::BC7) == 0); // block-compressed: no whole bytes per pixel
	CHECK(rg::BytesPerPixel(rg::TextureFormat::NONE) == 0);
}

TEST_CASE("TextureLevelBytesRoundUpToBlocksAndDoNotWrap")
{
	CHECK(rg::TextureLevelBytes(rg::TextureFormat::RGBA8, 4096, 4096) == 64ull * 1024 * 1024);
	// wrapped to 0 in u32
	CHECK(rg::TextureLevelBytes(rg::TextureFormat::RGBA32F, 16384, 16384) == 4ull * 1024 * 1024 * 1024);

	CHECK(rg::TextureLevelBytes(rg::TextureFormat::BC7, 125, 3) == 32ull * 1 * 16); // 32 x 1 blocks
	CHECK(rg::TextureLevelBytes(rg::TextureFormat::BC4, 1, 1) == 8); // a 1x1 mip is still one whole block
	CHECK(rg::TextureLevelBytes(rg::TextureFormat::ASTC_4X4, 8, 8) == 4 * 16);
	CHECK(rg::BlockRowBytes(rg::TextureFormat::BC5, 10) == 3 * 16);
	CHECK((rg::IsBlockCompressed(rg::TextureFormat::ASTC_4X4_SRGB) &&
		!rg::IsBlockCompressed(rg::TextureFormat::RGBA16F)));
}

TEST_CASE("UploadBandsCoverA4kLevelInPiecesThatFitTheRing")
{
	std::vector<rg::TextureUploadRegion> regions;
	rg::PlanTextureUploadRegions(4096, 4096, rg::TextureFormat::RGBA8, TEST_RING_BYTES, regions);
	CHECK(regions.size() == 2); // 64 MiB through a 32 MiB ring
	CHECK(BandsCoverTheLevel(regions, 4096, 4096, rg::TextureFormat::RGBA8, TEST_RING_BYTES));
	rg::PlanTextureUploadRegions(4096, 4096, rg::TextureFormat::RGBA16F, TEST_RING_BYTES, regions);
	CHECK(regions.size() == 4);
	CHECK(BandsCoverTheLevel(regions, 4096, 4096, rg::TextureFormat::RGBA16F, TEST_RING_BYTES));
	rg::PlanTextureUploadRegions(16, 16, rg::TextureFormat::RGBA8, TEST_RING_BYTES, regions);
	CHECK((regions.size() == 1 && regions[0].m_RowCount == 16 && regions[0].m_Bytes == 16 * 16 * 4));
}

TEST_CASE("UploadBandsKeepWholeBlockRowsAndEndAtTheEdge")
{
	// A small ring: 3 block rows of a 125-wide BC7 level (32 blocks x 16 bytes = 512 bytes per block row) fit 1600 bytes.
	constexpr u32 SMALL_RING_BYTES = 1600;
	std::vector<rg::TextureUploadRegion> regions;
	rg::PlanTextureUploadRegions(125, 30, rg::TextureFormat::BC7, SMALL_RING_BYTES, regions);
	CHECK(BandsCoverTheLevel(regions, 125, 30, rg::TextureFormat::BC7, SMALL_RING_BYTES));
	REQUIRE(regions.size() == 3); // 8 block rows in bands of 3, 3, 2
	CHECK((regions[0].m_RowCount == 12 && regions[1].m_FirstRow == 12 && regions[2].m_RowCount == 6)); // 30 - 24

	// One block row larger than the ring: nothing can be planned.
	rg::PlanTextureUploadRegions(125, 30, rg::TextureFormat::BC7, 256, regions);
	CHECK(regions.empty());
	rg::PlanTextureUploadRegions(0, 30, rg::TextureFormat::RGBA8, SMALL_RING_BYTES, regions);
	CHECK(regions.empty());
}

TEST_CASE("BufferGrowthIsIntegerAndDoesNotWrap")
{
	constexpr u64 GIB = 1024ull * 1024 * 1024;
	CHECK(core::ComputeGrownCapacity(0) == core::MIN_GROWN_BUFFER_BYTES);
	CHECK(core::ComputeGrownCapacity(1000) == 1500);
	// 16 MiB + 1: exact in integers (a float multiply rounds above 16 Mi).
	CHECK(core::ComputeGrownCapacity(16ull * 1024 * 1024 + 1) == 16ull * 1024 * 1024 + 1 + (16ull * 1024 * 1024 + 1) / 2);

	// 3 GiB: half again is 4.5 GiB, above a u32 buffer size: capped, but never below the request (a u32 sum would wrap).
	const u64 grown = core::ComputeGrownCapacity(3 * GIB);
	CHECK((grown >= 3 * GIB && grown <= core::MAX_GROWN_BUFFER_BYTES));
	// Above the maximum the request comes back as is, so GrowBuffer sees it and refuses it.
	CHECK(core::ComputeGrownCapacity(5 * GIB) == 5 * GIB);
}

TEST_CASE("SixteenBitIndicesStopBeforeThePrimitiveRestartValue")
{
	CHECK(rg::ChooseIndexType(0) == rg::IndexType::UINT16);
	CHECK(rg::ChooseIndexType(65535) == rg::IndexType::UINT16); // last index 65534
	// last index 65535 would be the restart value
	CHECK(rg::ChooseIndexType(65536) == rg::IndexType::UINT32);

	CHECK(rg::ChooseIndexType(65537) == rg::IndexType::UINT32);
	CHECK(rg::RESTART_INDEX_16_BIT == 65535u);
	CHECK(rg::IndexBytes(rg::IndexType::UINT16) == 2);
	CHECK(rg::IndexBytes(rg::IndexType::UINT32) == 4);
}

TEST_CASE("PackedIndicesKeepTheirValues")
{
	const std::vector<u32> shortValues = { 0, 1, 255, 256, 65534 };
	const std::vector<u8> shortBytes = rg::PackIndices(shortValues, rg::IndexType::UINT16);
	REQUIRE(shortBytes.size() == shortValues.size() * sizeof(u16));

	for (size_t i = 0; i < shortValues.size(); ++i)
	{
		u16 value = 0;
		std::memcpy(&value, shortBytes.data() + i * sizeof(u16), sizeof(u16));
		CHECK(value == shortValues[i]);
	}

	const std::vector<u32> longValues = { 0, 65534, 65535, 65536, 0x12345678u };
	const std::vector<u8> longBytes = rg::PackIndices(longValues, rg::IndexType::UINT32);
	REQUIRE(longBytes.size() == longValues.size() * sizeof(u32));
	CHECK(std::memcmp(longBytes.data(), longValues.data(), longBytes.size()) == 0);

	CHECK(rg::PackIndices({}, rg::IndexType::UINT16).empty());
	CHECK(rg::PackIndices({}, rg::IndexType::UINT32).empty());
}

// The decode accepts 16384 pixels; the guaranteed minimum of maxImageDimension2D is 4096.
// A model image loads smaller instead.
TEST_CASE("ATextureLargerThanTheDeviceLimitDropsItsTopMipLevels")
{
	CHECK(rg::TopLevelsToDrop(4096, 4096, 13, 4096) == 0);
	CHECK(rg::TopLevelsToDrop(16384, 16384, 15, 4096) == 2);
	CHECK(rg::TopLevelsToDrop(16384, 1024, 15, 4096) == 2); // the longer side decides
	CHECK(rg::TopLevelsToDrop(5000, 100, 13, 4096) == 1); // a non-power-of-two side halves down
	CHECK(rg::TopLevelsToDrop(16384, 16384, 1, 4096) == 0); // a single level is always kept
	CHECK(rg::TopLevelsToDrop(16384, 16384, 3, 4096) == 2); // never more than all but the last level
	CHECK(rg::TopLevelsToDrop(16384, 16384, 15, 0xffffffffu) == 0);
}

// A device can offer big per-set limits and a small per-stage budget; the layout is visible to every stage,
// so both count.
TEST_CASE("BindlessNeedsTheDescriptorLimitsOfTheStageAsWellAsTheSet")
{
	namespace vk = render::vulkan;
	const u32 textures = rg::BINDLESS_TEXTURE_CAPACITY;
	const u32 buffers = rg::BINDLESS_BUFFER_CAPACITY;
	const vk::BindlessDescriptorLimits enough =
	{
		.m_SetSampledImages = textures,
		.m_SetSamplers = textures,
		.m_SetStorageBuffers = buffers,
		.m_StageSampledImages = textures,
		.m_StageSamplers = textures,
		.m_StageStorageBuffers = buffers,
		.m_StageResources = textures + buffers, // the separate samplers do not count
	};

	CHECK(vk::AreBindlessLimitsSufficient(enough));
	CHECK(!vk::AreBindlessLimitsSufficient({}));

	vk::BindlessDescriptorLimits limits = enough;
	limits.m_SetSamplers = textures - 1;
	CHECK(!vk::AreBindlessLimitsSufficient(limits));
	limits = enough;
	limits.m_StageSampledImages = textures - 1;
	CHECK(!vk::AreBindlessLimitsSufficient(limits));
	limits = enough;
	limits.m_StageSamplers = textures - 1;
	CHECK(!vk::AreBindlessLimitsSufficient(limits));
	limits = enough;
	limits.m_StageStorageBuffers = buffers - 1;
	CHECK(!vk::AreBindlessLimitsSufficient(limits));
	limits = enough;
	limits.m_StageResources = textures + buffers - 1; // each type fits alone, the stage's total does not
	CHECK(!vk::AreBindlessLimitsSufficient(limits));
}

// The bind calls copy this many entries into arrays of the MAX_BOUND_* size: a larger count would overrun them.
TEST_CASE("ResourceCountsPastTheBindingArraysAreRefused")
{
	rg::ShaderDesc shader;
	CHECK(rg::AreResourceCountsValid(shader));
	shader.m_SamplerCount = rg::MAX_BOUND_TEXTURES;
	shader.m_StorageBufferCount = rg::MAX_BOUND_STORAGE_BUFFERS;
	shader.m_UniformBufferCount = rg::MAX_UNIFORM_SLOTS;
	CHECK(rg::AreResourceCountsValid(shader));
	shader.m_SamplerCount = rg::MAX_BOUND_TEXTURES + 1;
	CHECK(!rg::AreResourceCountsValid(shader));
	shader.m_SamplerCount = 0;
	shader.m_StorageBufferCount = rg::MAX_BOUND_STORAGE_BUFFERS + 1;
	CHECK(!rg::AreResourceCountsValid(shader));
	shader.m_StorageBufferCount = 0;
	shader.m_UniformBufferCount = rg::MAX_UNIFORM_SLOTS + 1;
	CHECK(!rg::AreResourceCountsValid(shader));

	rg::ComputePipelineDesc compute;
	CHECK(rg::AreResourceCountsValid(compute));
	compute.m_ReadWriteStorageTextureCount = rg::MAX_BOUND_STORAGE_TEXTURES;
	CHECK(rg::AreResourceCountsValid(compute));
	compute.m_ReadWriteStorageTextureCount = rg::MAX_BOUND_STORAGE_TEXTURES + 1;
	CHECK(!rg::AreResourceCountsValid(compute));
	compute.m_ReadWriteStorageTextureCount = 0;
	compute.m_ReadOnlyStorageBufferCount = rg::MAX_BOUND_STORAGE_BUFFERS + 1;
	CHECK(!rg::AreResourceCountsValid(compute));
	compute.m_ReadOnlyStorageBufferCount = 0;
	compute.m_ReadWriteStorageBufferCount = rg::MAX_BOUND_STORAGE_BUFFERS + 1;
	CHECK(!rg::AreResourceCountsValid(compute));
	compute.m_ReadWriteStorageBufferCount = 0;
	compute.m_SamplerCount = rg::MAX_BOUND_TEXTURES + 1;
	CHECK(!rg::AreResourceCountsValid(compute));
	compute.m_SamplerCount = 0;
	compute.m_UniformBufferCount = rg::MAX_UNIFORM_SLOTS + 1;
	CHECK(!rg::AreResourceCountsValid(compute));
}

// Release builds refuse such an index too (not only a debug assert).
TEST_CASE("PackingAnIndexThatDoesNotFitSixteenBitsIsRefused")
{
	std::vector<u8> bytes = { 1, 2, 3 };
	CHECK(!rg::TryPackIndices({ 0, 1, rg::RESTART_INDEX_16_BIT }, rg::IndexType::UINT16, bytes));
	CHECK(bytes.empty());
	CHECK(!rg::TryPackIndices({ 70000 }, rg::IndexType::UINT16, bytes));
	CHECK(rg::PackIndices({ 0, 70000 }, rg::IndexType::UINT16).empty());
	CHECK(rg::TryPackIndices({ 0, 65534 }, rg::IndexType::UINT16, bytes));
	CHECK(bytes.size() == 2 * sizeof(u16));
	CHECK(rg::TryPackIndices({ 70000, 0xFFFFFFFFu }, rg::IndexType::UINT32, bytes));
	CHECK(bytes.size() == 2 * sizeof(u32));
}

TEST_CASE("PackedIndicesIntoAnArrayMatchTheVectorVersion")
{
	core::AllocationTracker tracker{ .m_Parent = core::HeapAllocator(), .m_Name = "indices" };
	const std::vector<u32> values = { 0, 1, 255, 256, 65534 };

	for (const rg::IndexType type : { rg::IndexType::UINT16, rg::IndexType::UINT32 })
	{
		core::Array<u8> bytes(core::TrackingAllocator(tracker));
		REQUIRE(rg::TryPackIndices(values, type, bytes));
		const std::vector<u8> expected = rg::PackIndices(values, type);
		REQUIRE(bytes.m_Count == expected.size());
		CHECK(std::memcmp(bytes.m_Items, expected.data(), expected.size()) == 0);
	}

	// an empty list packs to nothing and allocates nothing
	core::Array<u8> empty(core::TrackingAllocator(tracker));
	CHECK(rg::TryPackIndices(std::span<const u32>(), rg::IndexType::UINT16, empty));
	CHECK(empty.m_Count == 0);
	CHECK(core::ReportLeaks(tracker, false) == 0); // the arrays of the loop went back

	// the allocator's refusal is reported, and the array stays as it was
	alignas(16) u8 memory[4] = {};
	core::Arena arena = core::CreateArenaFromBuffer(memory, sizeof memory);
	core::Array<u8> refused(core::ArenaAllocator(arena));
	CHECK(!rg::TryPackIndices(values, rg::IndexType::UINT32, refused));
	CHECK(refused.m_Count == 0);

	// an index that does not fit 16 bits is refused and leaves the array as it was
	core::Array<u8> kept(core::TrackingAllocator(tracker));
	REQUIRE(rg::TryPackIndices(values, rg::IndexType::UINT32, kept));
	const u64 keptCount = kept.m_Count;
	const std::vector<u32> tooBig = { 0, 70000 };
	CHECK(!rg::TryPackIndices(tooBig, rg::IndexType::UINT16, kept));
	CHECK(kept.m_Count == keptCount);
}

TEST_CASE("ProceduralMeshesFitSixteenBitIndices")
{
	for (u32 s = 0; s < rg::MESH_SHAPE_COUNT; ++s)
	{
		const rg::MeshGeometry mesh = rg::MakeMesh(static_cast<rg::MeshShape>(s));
		CHECK(rg::ChooseIndexType(mesh.m_Vertices.size()) == rg::IndexType::UINT16);
	}
}

TEST_CASE("RepeatedModelInstancesStandApart")
{
	rg::ModelAsset model = rg::MakeMaterialGridModel(2, 2);
	const std::vector<rg::ModelInstance> original = model.m_Instances;
	const f32 originalRadius = model.m_BoundingSphere.m_Radius;
	// two whole copies of the four spheres and three of a third
	constexpr u32 COUNT_WITH_A_PARTIAL_COPY = 11;
	rg::RepeatModelInstances(model, COUNT_WITH_A_PARTIAL_COPY);
	REQUIRE(model.m_Instances.size() == COUNT_WITH_A_PARTIAL_COPY);

	for (size_t i = 0; i < model.m_Instances.size(); ++i)
	{
		const rg::ModelInstance& instance = model.m_Instances[i];
		CHECK(instance.m_Primitive == original[i % original.size()].m_Primitive);

		// The same instance of two copies is at least the model's diameter apart.
		for (size_t other = i % original.size(); other < i; other += original.size())
		{
			f32 squaredDistance = 0.0f;

			for (const u32 element : { 3u, 7u, 11u }) // the translation of the 3x4 matrix
			{
				const f32 offset =
					instance.m_WorldFromLocal.m_Values[element] - model.m_Instances[other].m_WorldFromLocal.m_Values[element];
				squaredDistance += offset * offset;
			}
			CHECK(std::sqrt(squaredDistance) >= originalRadius * 2.0f);
		}
	}

	CHECK(model.m_BoundingSphere.m_Radius > originalRadius);

	rg::RepeatModelInstances(model, 3);
	CHECK(model.m_Instances.size() == 3);
}

TEST_CASE("PackedInstanceRecordKeepsTranslationMaterialAndLinearPart")
{
	// IEEE half to float, the reverse of FloatToHalf (normal and subnormal values; the stress scene has no infinities).
	const auto halfToFloat = [](u32 half)
	{
		const f32 sign = (half & 0x8000u) != 0 ? -1.0f : 1.0f;
		const int exponent = static_cast<int>((half >> 10) & 0x1fu);
		const f32 mantissa = static_cast<f32>(half & 0x3ffu);

		return exponent == 0
			? sign * std::ldexp(mantissa, -24)
			: sign * std::ldexp(1024.0f + mantissa, exponent - 25);
	};

	constexpr f32 HALF_RELATIVE_ERROR = 1.0f / 2048.0f; // half of the 10-bit mantissa step
	// 2^-14: FloatToHalf may flush smaller values to zero
	constexpr f32 HALF_SMALLEST_NORMAL = 6.103515625e-5f;
	rg::StressScene scene;
	rg::CreateStressScene(scene, { .m_InstanceCount = TEST_INSTANCE_COUNT, .m_MaterialVariantCount = 32 }, 1.0f);

	const u32 rowCount = rg::InstanceRowCount(scene.m_Instances);
	std::vector<rg::InstancePackedGPU> packed(rowCount);
	rg::PackInstancesPackedGPU(scene.m_Instances, { .m_First = 0, .m_Count = rowCount }, packed.data());
	// Where each linear element sits: word, and 0 for the low half or 16 for the high half (RenderTables.h InstancePackedGPU).
	constexpr u32 LINEAR_INDEX[9] = { 0, 1, 2, 4, 5, 6, 8, 9, 10 };
	bool isTranslationExact = true;
	bool isMaterialKept = true;
	bool isLinearClose = true;

	for (u32 row = 0; row < rowCount; ++row)
	{
		const f32* m = scene.m_Instances.m_WorldFromLocal[row].m_Values;
		const rg::InstancePackedGPU& record = packed[row];
		isTranslationExact = isTranslationExact &&
			record.m_Translation[0] == m[3] &&
			record.m_Translation[1] == m[7] &&
			record.m_Translation[2] == m[11];
		isMaterialKept = isMaterialKept &&
			(record.m_LastLinearAndMaterial >> 16) == scene.m_Instances.m_Material[row];

		for (u32 e = 0; e < 9; ++e)
		{
			const u32 word = e < 8 ? record.m_LinearHalves[e / 2] : record.m_LastLinearAndMaterial;
			const u32 half = e < 8 && (e % 2) == 1 ? word >> 16 : word & 0xffffu;
			const f32 expected = m[LINEAR_INDEX[e]];
			isLinearClose = isLinearClose &&
				std::fabs(halfToFloat(half) - expected) <= std::fabs(expected) * HALF_RELATIVE_ERROR + HALF_SMALLEST_NORMAL;
		}
	}

	CHECK(isTranslationExact);
	CHECK(isMaterialKept);
	CHECK(isLinearClose);
	rg::DestroyStressScene(scene);
}

// A timestamp has only timestampValidBits defined low bits: the elapsed ticks are the difference modulo 2^bits.
TEST_CASE("TimestampTicksWrapAtTheValidBits")
{
	namespace vk = render::vulkan;
	constexpr u32 VALID_BITS = 36;
	constexpr u64 WRAP = u64{ 1 } << VALID_BITS;

	CHECK(vk::ElapsedTimestampTicks(100, 350, VALID_BITS) == 250);
	CHECK(vk::ElapsedTimestampTicks(WRAP - 10, 5, VALID_BITS) == 15); // the counter wrapped between the two
	CHECK
	(
		vk::ElapsedTimestampTicks(7 | (u64{ 3 } << VALID_BITS), 9 | (u64{ 1 } << VALID_BITS), VALID_BITS) == 2
	); // upper bits ignored

	CHECK(vk::ElapsedTimestampTicks(5, 3, vk::TIMESTAMP_FULL_BITS) == ~u64{ 0 } - 1); // 64 bits: plain wrapping subtraction
	CHECK(vk::ElapsedTimestampTicks(0, 123, vk::TIMESTAMP_FULL_BITS) == 123);
}

// A recorded layout change is put back only on the texture it was recorded for, even when a reused slot gets an image
// with the same handle value.
TEST_CASE("RecordedLayoutBelongsToOneLifeOfATexture")
{
	namespace vk = render::vulkan;

	constexpr u64 IMAGE = 0x1234;
	constexpr u64 OTHER_IMAGE = 0x5678;
	constexpr u32 GENERATION = 3;

	CHECK(vk::IsRecordedLayoutOfTexture(IMAGE, GENERATION, IMAGE, GENERATION));
	CHECK_FALSE(vk::IsRecordedLayoutOfTexture(IMAGE, GENERATION, IMAGE, GENERATION + 1)); // same handle value, new texture
	CHECK_FALSE(vk::IsRecordedLayoutOfTexture(IMAGE, GENERATION, OTHER_IMAGE, GENERATION));
	CHECK_FALSE(vk::IsRecordedLayoutOfTexture(IMAGE, GENERATION, u64{ 0 }, 0)); // the texture was destroyed
}

// A vertex bind call writes slots firstSlot to firstSlot + count, which must all exist.
TEST_CASE("VertexBindCallStaysInsideTheSlots")
{
	namespace vk = render::vulkan;

	CHECK(vk::BoundVertexSlotCount(0, 2, rg::MAX_VERTEX_SLOTS) == 2);
	CHECK(vk::BoundVertexSlotCount(0, rg::MAX_VERTEX_SLOTS + 3, rg::MAX_VERTEX_SLOTS) == rg::MAX_VERTEX_SLOTS);
	CHECK(vk::BoundVertexSlotCount(rg::MAX_VERTEX_SLOTS - 1, 3, rg::MAX_VERTEX_SLOTS) == 1); // cut at the last slot
	CHECK(vk::BoundVertexSlotCount(rg::MAX_VERTEX_SLOTS, 1, rg::MAX_VERTEX_SLOTS) == 0);
	CHECK(vk::BoundVertexSlotCount(0xffffffffu, 1, rg::MAX_VERTEX_SLOTS) == 0);
	CHECK(vk::BoundVertexSlotCount(1, 0, rg::MAX_VERTEX_SLOTS) == 0);
}

// vkResetDescriptorPool leaks on Qualcomm drivers 512.597.0 up to 512.671.0 only.
TEST_CASE("FramePoolsAreReplacedOnlyOnTheLeakingQualcommDrivers")
{
	namespace vk = render::vulkan;
	const u32 first = vk::MakeDriverVersion(512, 597, 0);

	CHECK(vk::MakeDriverVersion(1, 2, 3) == ((1u << 22) | (2u << 12) | 3u));
	CHECK(vk::DetectDriverWorkarounds(vk::VENDOR_ID_QUALCOMM, first).m_ShouldReplaceFramePools);
	CHECK(vk::DetectDriverWorkarounds(vk::VENDOR_ID_QUALCOMM, vk::MakeDriverVersion(512, 650, 12)).m_ShouldReplaceFramePools);
	CHECK(!vk::DetectDriverWorkarounds(vk::VENDOR_ID_QUALCOMM, first - 1).m_ShouldReplaceFramePools);
	CHECK(!vk::DetectDriverWorkarounds(vk::VENDOR_ID_QUALCOMM, vk::MakeDriverVersion(512, 671, 0)).m_ShouldReplaceFramePools);
	CHECK(!vk::DetectDriverWorkarounds(0x10DE, first).m_ShouldReplaceFramePools); // another vendor with the same version
}

// What a screen needs of a mip chain: the finest level whose longer side is still at least the screen side, and the bytes
// from there down.
TEST_CASE("MipResidencyCutsTheFinestLevelsAScreenNeverShowsSharper")
{
	constexpr u32 SCREEN_SIDE = 1920;
	// BC7 is one byte per texel from 4 x 4 up; the 2 x 2 and 1 x 1 levels are one 16 byte block each.
	constexpr u64 BC7_4096_LEVEL_ZERO = 4096ull * 4096ull;
	constexpr u64 BC7_4096_FULL_CHAIN = 22369648; // 4^2 + ... + 4^12 texels, plus the two one-block levels
	constexpr u64 BC7_4096_FROM_LEVEL_ONE = BC7_4096_FULL_CHAIN - BC7_4096_LEVEL_ZERO;
	// RGBA8 from 64 x 64 down: 64 * 64 * 4 + 32 * 32 * 4 + 16 * 16 * 4 + 8 * 8 * 4 + 4 * 4 * 4 + 2 * 2 * 4 + 4
	constexpr u64 RGBA8_64_CHAIN = 21844;

	CHECK(rg::GetFirstResidentMipLevel(4096, 4096, SCREEN_SIDE) == 1); // 2048 is still above 1920, 1024 is not
	CHECK(rg::GetMipChainBytes(4096, 4096, rg::TextureFormat::BC7, 0) == BC7_4096_FULL_CHAIN);
	CHECK(rg::GetResidentMipBytes(4096, 4096, rg::TextureFormat::BC7, SCREEN_SIDE) == BC7_4096_FROM_LEVEL_ONE);

	CHECK(rg::GetFirstResidentMipLevel(8192, 8192, SCREEN_SIDE) == 2); // 4096, then 2048 stay above 1920
	CHECK(rg::GetFirstResidentMipLevel(1920, 1080, SCREEN_SIDE) == 0);
	CHECK(rg::GetFirstResidentMipLevel(1024, 4096, SCREEN_SIDE) == 1); // the longer side decides
	// a texture that is not larger than the screen keeps its whole chain
	const u64 smallChainBytes = rg::GetMipChainBytes(512, 512, rg::TextureFormat::BC7, 0);

	CHECK(rg::GetResidentMipBytes(512, 512, rg::TextureFormat::BC7, SCREEN_SIDE) == smallChainBytes);

	CHECK(rg::GetFirstResidentMipLevel(256, 256, 64) == 2);
	CHECK(rg::GetResidentMipBytes(256, 256, rg::TextureFormat::RGBA8, 64) == RGBA8_64_CHAIN);

	// A chain of 1 x 4 has three levels (4, 2, 1 along the long side), each one block of BC7.
	CHECK(rg::GetMipChainBytes(1, 4, rg::TextureFormat::BC7, 0) == 48);
	CHECK(rg::GetMipChainBytes(1, 4, rg::TextureFormat::BC7, 2) == 16);
	CHECK(rg::GetMipChainBytes(1, 4, rg::TextureFormat::BC7, 3) == 0); // past the end of the chain

	// A screen side of 0 counts as 1: the chain is cut at its last level, not past it.
	CHECK(rg::GetFirstResidentMipLevel(8, 8, 0) == 3);
	CHECK(rg::GetResidentMipBytes(8, 8, rg::TextureFormat::RGBA8, 0) == 4);
	CHECK(rg::GetMipChainBytes(0, 8, rg::TextureFormat::RGBA8, 0) == 0);
}
