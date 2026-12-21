// Source/Render/RenderTables.h
// The renderer's data tables (DOD version): a mesh registry, a material table and the instance table. The instance
// table is a struct of arrays whose row index is a stable id that is also the row in the GPU instance buffer;
// dirty blocks say which rows must be uploaded again.

#pragma once

#include <vector>

#include "Mesh.h"

#include "Core/BasicTypes.h"
#include "Core/HandlePool.h"
#include "Core/Math.h"

namespace render
{
	// ------------------------------------------------------------------------------------------------ named values
	inline constexpr u32 INVALID_ROW = 0xffffffffu;
	// upload granularity: the instance table is mirrored in blocks of this many rows
	inline constexpr u32 DIRTY_BLOCK_ROWS = 256;
	inline constexpr u32 INSTANCE_PAGE_ROWS = 16384; // GPU page size of the later GPU-driven tier
	inline constexpr u32 MAX_MESHES = 4096; // 12 bits of the sort key
	inline constexpr u32 MAX_MATERIALS = 65536; // 16 bits of the sort key
	inline constexpr u32 PIPELINE_OPAQUE = 0;

	// ------------------------------------------------------------------------------------------------ table identity
	// A number no table had before, from one counter shared by all tables. A GPU mirror remembers it beside the version
	// it copied: versions count the changes of one table and say nothing about another.
	u64 NextTableID();

	// Which passes draw an instance: a bit per PassType in InstanceTable::m_PassMask.
	enum class PassType : u8
	{
		FORWARD,
		DEPTH,
		SWATCH_ENTRY_SOURCE,
	};

	constexpr u32 PassBit(PassType pass)
	{
		return 1u << static_cast<u32>(pass);
	}

	// ------------------------------------------------------------------------------------------------ meshes
	// A run of rows of an array (vertices, indices, instances).
	struct RowRange
	{
		u32 m_First = 0;
		u32 m_Count = 0;
	};

	// Levels of detail the GPU culler can pick from, level 0 (the full mesh) included. The cull buckets visible instances per
	// (level, mesh slot), so Shaders/Cull.hlsl holds the same number (LOD_COUNT).
	inline constexpr u32 MAX_GPU_LOD_COUNT = 4;

	// One simplified level of a mesh: indices into the mesh's own vertices, and how far it may stray from the full mesh.
	struct MeshLODSource
	{
		const u32* m_Indices = nullptr;
		u32 m_IndexCount = 0;
		f32 m_Error = 0.0f; // largest deviation from the full mesh, in the mesh's local units
	};

	// Where a simplified level lives in the shared index array (right after the full mesh's indices).
	struct MeshLODRange
	{
		u32 m_FirstIndex = 0;
		u32 m_IndexCount = 0;
		// m_Error divided by the mesh's bounding radius: times an instance's world radius it is the world-space error
		f32 m_RelativeError = 0.0f;
	};

	// A mesh is a slice of the shared vertex and index arrays (a geometry registry): switching mesh is a different slice, not a
	// different vertex buffer binding.
	struct MeshRecord
	{
		u32 m_FirstIndex = 0;
		u32 m_IndexCount = 0;
		i32 m_BaseVertex = 0;
		// rows of MeshTable::m_Vertices the mesh owns from m_BaseVertex: what RemoveMesh frees
		u32 m_VertexCount = 0;
		core::Sphere m_BoundingSphere;
		// Simplified levels, finest first (level k + 1 is m_Lods[k]); the full mesh is level 0. Their indices follow the full
		// mesh's in the index array, so the mesh owns m_TotalIndexCount indices from m_FirstIndex.
		u32 m_LodCount = 0;
		MeshLODRange m_Lods[MAX_GPU_LOD_COUNT - 1];
		u32 m_TotalIndexCount = 0;
	};

	using MeshHandle = core::Handle<MeshRecord>;

	// One geometry change for the renderer: the rows written by AddMesh, tagged with the version that change produced.
	struct GeometryChange
	{
		u32 m_Version = 0;
		RowRange m_Vertices;
		RowRange m_Indices;
	};

	// How many changes the table remembers; a renderer further behind than this uploads the whole arrays.
	inline constexpr u32 MAX_GEOMETRY_CHANGES = 64;

	struct MeshTable
	{
		u64 m_TableId = NextTableID(); // a table rebuilt or swapped in takes another one
		core::HandlePool<MeshRecord> m_Pool;
		// all meshes, back to back; ranges of removed meshes are holes listed in m_FreeVertices
		std::vector<Vertex> m_Vertices;
		std::vector<u32> m_Indices;
		// holes in m_Vertices, sorted by first row, neighbours merged
		std::vector<RowRange> m_FreeVertices;
		std::vector<RowRange> m_FreeIndices; // holes in m_Indices, same rules
		// bumped when geometry was added or removed: the GPU copy (and the cull records) must follow
		u32 m_GeometryVersion = 0;
		// Why a log and not a "dirty" flag: the renderer reads the table as const and several renderers may mirror one table, so
		// each remembers the version it holds and uploads the changes after it.
		std::vector<GeometryChange> m_GeometryChanges; // oldest first, at most MAX_GEOMETRY_CHANGES
		// a mirror at this version or later can catch up from the log; an older one uploads everything
		u32 m_ChangeLogBaseVersion = 0;
		// meshes removed so far: an instance table that saw fewer may still draw rows of a removed mesh
		u64 m_RemovalCount = 0;
	};

	MeshTable CreateMeshTable(u32 capacity = MAX_MESHES, core::Allocator allocator = core::HeapAllocator());

	void DestroyMeshTable(MeshTable& table);

	// Level k of a mesh: 0 is the full mesh, k > 0 is m_Lods[k - 1].
	inline u32 MeshLODIndexCount(const MeshRecord& mesh, u32 lod)
	{
		return lod == 0 ? mesh.m_IndexCount : mesh.m_Lods[lod - 1].m_IndexCount;
	}

	inline u32 MeshLODFirstIndex(const MeshRecord& mesh, u32 lod)
	{
		return lod == 0 ? mesh.m_FirstIndex : mesh.m_Lods[lod - 1].m_FirstIndex;
	}

	// Reuses a hole left by RemoveMesh when one is big enough (first fit), else appends. `lods` (finest first, at most
	// MAX_GPU_LOD_COUNT - 1 used, empty ones skipped) are stored behind the full mesh for the GPU culler's level choice.
	[[nodiscard]] MeshHandle AddMesh(MeshTable& table, const MeshGeometry& data, const std::vector<MeshLODSource>& lods = {});

	// Frees the slot and returns the vertex and index ranges to the free lists. Instances still using the handle are
	// rejected by AddInstance/SetTransform from then on (stale handle) and hidden by HideInstancesOfRemovedMeshes;
	// removing them is the caller's job. False for a stale handle.
	bool RemoveMesh(MeshTable& table, MeshHandle handle);

	// ------------------------------------------------------------------------------------------------ materials
	inline constexpr u32 NO_MATERIAL_TEXTURE = 0xffffffffu;

	// The shader reads this record from a storage buffer by material id.
	struct MaterialRecord
	{
		f32 m_BaseColor[3] = { 0.8f, 0.8f, 0.8f };
		f32 m_Metallic = 0.0f;
		f32 m_Roughness = 0.5f;
		u32 m_Pipeline = PIPELINE_OPAQUE;
		f32 m_Emissive[3] = {};
		f32 m_NormalScale = 1.0f;
		f32 m_OcclusionStrength = 1.0f;
		u32 m_BaseColorTexture = NO_MATERIAL_TEXTURE;
		u32 m_MetallicRoughnessTexture = NO_MATERIAL_TEXTURE;
		u32 m_NormalTexture = NO_MATERIAL_TEXTURE;
		u32 m_OcclusionTexture = NO_MATERIAL_TEXTURE;
		u32 m_EmissiveTexture = NO_MATERIAL_TEXTURE;
	};

	using MaterialHandle = core::Handle<MaterialRecord>;

	struct MaterialTable
	{
		u64 m_TableId = NextTableID();
		core::HandlePool<MaterialRecord> m_Pool;
		// bumped on every add / change: the GPU copy is re-uploaded whole (materials are few)
		u32 m_Version = 0;
	};

	MaterialTable CreateMaterialTable(u32 capacity = MAX_MATERIALS, core::Allocator allocator = core::HeapAllocator());

	void DestroyMaterialTable(MaterialTable& table);

	[[nodiscard]] MaterialHandle AddMaterial(MaterialTable& table, const MaterialRecord& rec);

	// A stale handle leaves the table unchanged.
	void SetMaterial(MaterialTable& table, MaterialHandle handle, const MaterialRecord& record);

	// ------------------------------------------------------------------------------------------------ dirty rows
	// Why versions and not dirty bits: several readers (GPU mirrors of one table, each in its own renderer) must each see every
	// change. A reader that cleared shared bits would hide the changes from the others, so each reader keeps the version it has
	// seen and the table is never cleared by a reader. One reader costs one counter step per read.
	struct DirtyRows
	{
		// Names this table's lifetime: a table rebuilt at the same address (`rows = DirtyRows{}`) takes a new one, so no
		// reader of the earlier table counts as a reader of this one, even after another reader moved the version on.
		u64 m_TableId = NextTableID();
		// Per block of DIRTY_BLOCK_ROWS rows: the m_Version at which a row of the block last changed (0 = no change pending).
		std::vector<u64> m_BlockVersions;
		// stamped by MarkDirty; MarkDirtyRowsSeen moves it on, so later changes carry a higher version
		u64 m_Version = 1;
	};

	// What one reader of a table has seen: blocks stamped after m_SeenVersion changed since its last read. A new reader sees
	// every block that ever changed.
	struct DirtyRowsReader
	{
		u64 m_SeenVersion = 0;
		// The table read last. A reader handed another table (a rebuilt scene, a moved table) gets every row once: its version
		// says nothing about that table. Only compared, never dereferenced.
		const DirtyRows* m_Table = nullptr;
		u64 m_TableId = 0; // that table's m_TableId at the last read
	};

	// Marks the entire block containing row for readers that have not seen the current version.
	void MarkDirty(DirtyRows& dirty, u32 row);

	// True when `reader` has not read this table yet, or read another one: it needs every row, not only the changed ones.
	bool IsNewDirtyRowsReader(const DirtyRows& dirty, const DirtyRowsReader& reader);

	// The blocks `reader` has not seen yet, neighbours merged into runs of rows, clipped to `rowCount` (every row for a new
	// reader, see IsNewDirtyRowsReader). Reads only.
	void CollectDirtyRanges(const DirtyRows& dirty, const DirtyRowsReader& reader, u32 rowCount, std::vector<RowRange>& ranges);

	// `reader` has copied every change so far: its next CollectDirtyRanges returns only what changes after this call. Other
	// readers are not affected. Skip it when the copy failed, so the next read returns the same rows again.
	void MarkDirtyRowsSeen(DirtyRows& dirty, DirtyRowsReader& reader);

	// Drops every pending change for every reader (a table built in one go, tests, CPU-only benchmarks).
	void ClearDirty(DirtyRows& dirty);

	// ------------------------------------------------------------------------------------------------ instances
	struct InstanceTable
	{
		// Bounds first and apart from the rest: the cull loop reads only these four arrays and the pass mask.
		std::vector<f32> m_BoundsX;
		std::vector<f32> m_BoundsY;
		std::vector<f32> m_BoundsZ;
		std::vector<f32> m_BoundsRadius;
		std::vector<u32> m_PassMask; // 0 = row is free (or hidden)
		std::vector<core::Affine> m_WorldFromLocal;
		std::vector<u32> m_Mesh; // index into MeshTable::m_Pool
		// Generation of that mesh handle: tells a removed mesh from its slot's next one. 0 (never issued): the row is free.
		// (A mask of 0 cannot say that: a hidden row has it too.)
		std::vector<u32> m_MeshGeneration;
		std::vector<u32> m_Material; // index into MaterialTable::m_Pool
		std::vector<u32> m_FreeRows;
		DirtyRows m_DirtyRows;
		// MeshTable::m_RemovalCount at the last HideInstancesOfRemovedMeshes
		u64 m_SeenMeshRemovalCount = 0;
	};

	struct InstanceDesc
	{
		MeshHandle m_Mesh;
		MaterialHandle m_Material;
		core::Affine m_WorldFromLocal;
		u32 m_PassMask = PassBit(PassType::FORWARD);
	};

	inline u32 InstanceRowCount(const InstanceTable& table)
	{
		return static_cast<u32>(table.m_PassMask.size());
	}

	// Returns the row, or INVALID_ROW when the mesh handle is stale. Rows stay put until RemoveInstance frees them.
	u32 AddInstance(InstanceTable& table, const MeshTable& meshes, const InstanceDesc& desc);

	// Free and out-of-range rows are ignored; a freed row can be reused by a later add.
	void RemoveInstance(InstanceTable& table, u32 row);

	// Skips a row that is out of range or free, and a row whose mesh was removed (stale handle): the row keeps its old
	// transform and bounds. A hidden row (pass mask 0) is written, so it is in place when it is shown again. A row index
	// carries no generation, so a row that was freed and handed out again is written.
	void SetTransform(InstanceTable& table, const MeshTable& meshes, u32 row, const core::Affine& worldFromLocal);

	// The same for `count` rows at once: rows[i] gets worldFromLocal[i]. Same result as `count` SetTransform calls (the same
	// rows are skipped); the bounds of up to 64 rows are computed together with core::TransformSpheres.
	void SetTransforms
	(
		InstanceTable& table,
		const MeshTable& meshes,
		const u32* rows,
		const core::Affine* worldFromLocal,
		u32 count
	);

	// Clears the pass mask of every row whose mesh was removed and marks those rows dirty, so that no cull (CPU or GPU)
	// draws them with the mesh that takes the slot next. The rows stay the caller's until RemoveInstance. Call it after
	// RemoveMesh and before culling or uploading the table (RenderScene does); it returns at once when no mesh was
	// removed since the last call. A table follows one MeshTable.
	void HideInstancesOfRemovedMeshes(InstanceTable& table, const MeshTable& meshes);

	// Includes hidden rows that have not been removed.
	u32 LiveInstanceCount(const InstanceTable& table);

	// ------------------------------------------------------------------------------------------------ GPU records
	// 64 bytes per instance: the 3x4 transform as three float4 rows, then the material id (the rest is padding).
	//[[meta::struct[.Hlsl = true]]]
	struct InstanceGPU
	{
		f32 m_Row0[4];
		f32 m_Row1[4];
		f32 m_Row2[4];
		u32 m_Material;
		u32 m_Padding[3];
	};

	static_assert(sizeof(InstanceGPU) == 64);

	// 32 bytes per instance, the packed alternative to InstanceGPU (Renderer::m_UsesPackedInstances, off by default): the 3x3
	// linear part as nine halves, two per word in row order (m00 m01 | m02 m10 | m11 m12 | m20 m21), the translation as three
	// floats, then m22 in the low half of the last word and the material id in its high half (16 bits: MAX_MATERIALS).
	// The linear part keeps a half's 11-bit mantissa (about 3 decimal digits), the translation full float precision.
	// Member order follows the HLSL packing rules: the uint4 fills one 16-byte register, the float3 and the last uint the next.
	//[[meta::struct[.Hlsl = true]]]
	struct InstancePackedGPU
	{
		u32 m_LinearHalves[4];
		f32 m_Translation[3];
		u32 m_LastLinearAndMaterial;
	};

	static_assert(sizeof(InstancePackedGPU) == 32);
	static_assert(MAX_MATERIALS <= 65536, "the packed record keeps the material id in 16 bits");

	// Five float4/uint4 registers, shared by fixed and bindless forward shaders: base colour and metallic; roughness (x) and
	// occlusion strength (y); emissive factor and normal scale (w); the texture numbers (base colour, metallic-roughness,
	// normal, occlusion); the emissive texture number.
	//[[meta::struct[.Hlsl = true]]]
	struct MaterialGPU
	{
		f32 m_BaseColorMetallic[4];
		f32 m_RoughnessOcclusionStrength[4];
		f32 m_EmissiveNormalScale[4];
		u32 m_TextureIndices[4];
		u32 m_EmissiveTexturePadding[4];
	};

	static_assert(sizeof(MaterialGPU) == 80);

	// 32 bytes per instance for the GPU culling kernels (Shaders/Cull.hlsl): world-space bounding sphere, mesh pool slot, pass mask.
	//[[meta::struct[.Hlsl = true, .HlslName = "CullRecord"]]]
	struct CullRecordGPU
	{
		f32 m_Sphere[4];
		u32 m_Mesh;
		u32 m_PassMask;
		u32 m_Padding[2];
	};

	static_assert(sizeof(CullRecordGPU) == 32);

	// 64 bytes per mesh pool slot: what the indirect draws of that mesh need (m_IsValid 0 = free slot, drawn with 0 indices), then
	// the simplified levels (index range and error relative to the bounding radius; m_LodCount of them are in use).
	//[[meta::struct[.Hlsl = true, .HlslName = "MeshRecord"]]]
	struct MeshRecordGPU
	{
		u32 m_IndexCount;
		u32 m_FirstIndex;
		i32 m_BaseVertex;
		u32 m_IsValid;
		u32 m_Lod1FirstIndex;
		u32 m_Lod1IndexCount;
		u32 m_Lod2FirstIndex;
		u32 m_Lod2IndexCount;
		u32 m_Lod3FirstIndex;
		u32 m_Lod3IndexCount;
		u32 m_LodCount;
		u32 m_Padding;
		f32 m_Lod1Error;
		f32 m_Lod2Error;
		f32 m_Lod3Error;
		f32 m_PaddingError;
	};

	static_assert(sizeof(MeshRecordGPU) == 64);
	static_assert(MAX_GPU_LOD_COUNT == 4, "MeshRecordGPU holds three simplified levels");

	// The range must be within the table; out must hold range.m_Count records, starting at index 0.
	void PackInstancesGPU(const InstanceTable& table, RowRange range, InstanceGPU* out);

	// The range must be within the table; out must hold range.m_Count records, starting at index 0.
	void PackInstancesPackedGPU(const InstanceTable& table, RowRange range, InstancePackedGPU* out);

	// The range must be within the table; out must hold range.m_Count records, starting at index 0.
	void PackCullRecords(const InstanceTable& table, RowRange range, CullRecordGPU* out);

	// One MeshRecordGPU per pool slot up to the highest slot in use.
	void PackMeshRecordsGPU(const MeshTable& meshes, std::vector<MeshRecordGPU>& out);

	// Packs the material slots in pool order up to the highest one in use (free slots stay zero), so that a material id is its
	// pool index.
	void PackMaterialsGPU(const MaterialTable& table, std::vector<MaterialGPU>& out);

	// True when a material in use has a normal map. The free slots of the packed table read as texture 0, so only the pool
	// says.
	[[nodiscard]] bool AnyMaterialHasNormalMap(const MaterialTable& table);
} // namespace render
