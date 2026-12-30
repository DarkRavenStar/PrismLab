// Source/Render/RenderTables.cpp
// Mesh registry, material table, instance table and dirty-row tracking.

#include "RenderTables.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>

#include "Core/HalfFloat.h"

namespace
{

	// Source of the m_TableId of every table; 0 is never handed out, so a reader that read nothing matches no table.
	std::atomic<u64> g_NextTableId{ 1 };
} // namespace

namespace
{
	// First fit: carves `count` rows out of the first hole that holds them. False when no hole is big enough.
	bool TakeFreeRange(std::vector<render::RowRange>& freeRanges, u32 count, u32& first)
	{
		for (size_t i = 0; i < freeRanges.size(); ++i)
		{
			render::RowRange& hole = freeRanges[i];

			if (hole.m_Count < count)
			{
				continue;
			}

			first = hole.m_First;
			hole.m_First += count;
			hole.m_Count -= count;

			if (hole.m_Count == 0)
			{
				freeRanges.erase(freeRanges.begin() + static_cast<std::ptrdiff_t>(i));
			}

			return true;
		}

		return false;
	}

	// Inserts a hole in first-row order and merges it with touching neighbours, so a freed run next to a freed run becomes one
	// bigger hole that a larger mesh can reuse.
	void ReleaseRange(std::vector<render::RowRange>& freeRanges, render::RowRange range)
	{
		if (range.m_Count == 0)
		{
			return;
		}

		size_t at = 0;

		const size_t rangeCountBefore = freeRanges.size();

		while (at < rangeCountBefore && freeRanges[at].m_First < range.m_First)
		{
			++at;
		}

		freeRanges.insert(freeRanges.begin() + static_cast<std::ptrdiff_t>(at), range);

		const size_t rangeCount = freeRanges.size();

		if (at + 1 < rangeCount && freeRanges[at].m_First + freeRanges[at].m_Count == freeRanges[at + 1].m_First)
		{
			freeRanges[at].m_Count += freeRanges[at + 1].m_Count;
			freeRanges.erase(freeRanges.begin() + static_cast<std::ptrdiff_t>(at) + 1);
		}

		if (at > 0 && freeRanges[at - 1].m_First + freeRanges[at - 1].m_Count == freeRanges[at].m_First)
		{
			freeRanges[at - 1].m_Count += freeRanges[at].m_Count;
			freeRanges.erase(freeRanges.begin() + static_cast<std::ptrdiff_t>(at));
		}
	}

	// Copies `source` into the first hole that fits, else onto the end of `rows`; returns the first row used.
	template <typename T>
	u32 PlaceRows(std::vector<T>& rows, std::vector<render::RowRange>& freeRanges, const std::vector<T>& source)
	{
		const u32 count = static_cast<u32>(source.size());
		u32 first = 0;

		if (TakeFreeRange(freeRanges, count, first))
		{
			std::copy(source.begin(), source.end(), rows.begin() + static_cast<std::ptrdiff_t>(first));

			return first;
		}

		first = static_cast<u32>(rows.size());
		rows.insert(rows.end(), source.begin(), source.end());

		return first;
	}

	// A simplified level is taken only when its indices form whole triangles of existing vertices and its error is finite, not
	// negative and not below the error of the level before (the shader stops at the first level over the limit, so the errors
	// must not decrease).
	bool IsValidLODSource(const render::MeshLODSource& lod, size_t vertexCount, f32 previousError)
	{
		if (lod.m_Indices == nullptr || lod.m_IndexCount < 3 || lod.m_IndexCount % 3 != 0)
		{
			return false;
		}

		const bool isErrorFinite = std::isfinite(lod.m_Error);

		if (!isErrorFinite || lod.m_Error < 0.0f || lod.m_Error < previousError)
		{
			return false;
		}

		for (u32 i = 0; i < lod.m_IndexCount; ++i)
		{
			if (lod.m_Indices[i] >= vertexCount)
			{
				return false;
			}
		}

		return true;
	}
} // namespace

namespace render
{
	// ------------------------------------------------------------------------------------------------ table identity
	u64 NextTableID()
	{
		return g_NextTableId.fetch_add(1, std::memory_order_relaxed);
	}

	// ------------------------------------------------------------------------------------------------ meshes
	render::MeshTable CreateMeshTable(u32 capacity, core::Allocator allocator)
	{
		render::MeshTable table;
		table.m_Pool = core::CreateHandlePool<render::MeshRecord>(capacity, allocator);

		return table;
	}

	void DestroyMeshTable(render::MeshTable& table)
	{
		core::DestroyHandlePool(table.m_Pool);
		table = render::MeshTable{};
	}

	render::MeshHandle AddMesh
	(
		render::MeshTable& table,
		const MeshGeometry& data,
		const std::vector<render::MeshLODSource>& lods
	)
	{
		render::MeshRecord record;
		record.m_IndexCount = static_cast<u32>(data.m_Indices.size());
		record.m_VertexCount = static_cast<u32>(data.m_Vertices.size());
		record.m_BoundingSphere = data.m_BoundingSphere;
		// The simplified levels go right behind the full mesh's indices, in one range.
		const std::vector<u32>* indices = &data.m_Indices;
		std::vector<u32> withLods;
		const f32 inverseRadius = 1.0f / std::max(data.m_BoundingSphere.m_Radius, 1e-6f);
		f32 previousError = 0.0f;

		for (const render::MeshLODSource& lod : lods)
		{
			if (record.m_LodCount == MAX_GPU_LOD_COUNT - 1)
			{
				break;
			}

			if (!IsValidLODSource(lod, data.m_Vertices.size(), previousError))
			{
				continue;
			}

			previousError = lod.m_Error;

			if (withLods.empty())
			{
				withLods = data.m_Indices;
				indices = &withLods;
			}

			record.m_Lods[record.m_LodCount++] =
			{
				.m_FirstIndex = static_cast<u32>(withLods.size()),
				.m_IndexCount = lod.m_IndexCount,
				.m_RelativeError = lod.m_Error * inverseRadius,
			};

			withLods.insert(withLods.end(), lod.m_Indices, lod.m_Indices + lod.m_IndexCount);
		}

		record.m_TotalIndexCount = static_cast<u32>(indices->size());
		const render::MeshHandle handle = core::AllocateHandle(table.m_Pool, record);

		if (core::IsNullHandle(handle))
		{
			return handle;
		}

		// The geometry is placed after the slot is taken, so a full pool leaves the arrays untouched.
		const u32 firstVertex = PlaceRows(table.m_Vertices, table.m_FreeVertices, data.m_Vertices);
		const u32 firstIndex = PlaceRows(table.m_Indices, table.m_FreeIndices, *indices);
		render::MeshRecord* stored = core::FindHandlePoolItem(table.m_Pool, handle);
		stored->m_BaseVertex = static_cast<i32>(firstVertex);
		stored->m_FirstIndex = firstIndex;

		for (u32 k = 0; k < stored->m_LodCount; ++k)
		{
			// from relative to the full mesh to the shared array
			stored->m_Lods[k].m_FirstIndex += firstIndex;
		}

		++table.m_GeometryVersion;

		if (table.m_GeometryChanges.size() == MAX_GEOMETRY_CHANGES)
		{
			// The oldest change falls off: mirrors at an older version can no longer catch up from the log.
			table.m_ChangeLogBaseVersion = table.m_GeometryChanges.front().m_Version;
			table.m_GeometryChanges.erase(table.m_GeometryChanges.begin());
		}

		table.m_GeometryChanges.push_back
		(
			{
				.m_Version = table.m_GeometryVersion,
				.m_Vertices = { .m_First = firstVertex, .m_Count = record.m_VertexCount },
				.m_Indices = { .m_First = firstIndex, .m_Count = record.m_TotalIndexCount },
			}
		);

		return handle;
	}

	bool RemoveMesh(render::MeshTable& table, render::MeshHandle handle)
	{
		const render::MeshRecord* record = core::FindHandlePoolItem(table.m_Pool, handle);

		if (record == nullptr)
		{
			return false;
		}

		// The GPU copy keeps the stale rows (nothing draws them, a later mesh overwrites them); only the version moves, so the
		// cull records, which are indexed by pool slot, are rebuilt.
		ReleaseRange
		(
			table.m_FreeVertices,
			{ .m_First = static_cast<u32>(record->m_BaseVertex), .m_Count = record->m_VertexCount }
		);

		ReleaseRange(table.m_FreeIndices, { .m_First = record->m_FirstIndex, .m_Count = record->m_TotalIndexCount });

		core::FreeHandle(table.m_Pool, handle);
		++table.m_GeometryVersion;
		++table.m_RemovalCount;

		return true;
	}

	// ------------------------------------------------------------------------------------------------ materials
	MaterialTable CreateMaterialTable(u32 capacity, core::Allocator allocator)
	{
		MaterialTable table;
		table.m_Pool = core::CreateHandlePool<MaterialRecord>(capacity, allocator);

		return table;
	}

	void DestroyMaterialTable(MaterialTable& table)
	{
		core::DestroyHandlePool(table.m_Pool);
		table = MaterialTable{};
	}

	MaterialHandle AddMaterial(MaterialTable& table, const MaterialRecord& record)
	{
		++table.m_Version;

		return core::AllocateHandle(table.m_Pool, record);
	}

	void SetMaterial(MaterialTable& table, MaterialHandle handle, const MaterialRecord& record)
	{
		if (MaterialRecord* slot = core::FindHandlePoolItem(table.m_Pool, handle))
		{
			*slot = record;
			++table.m_Version;
		}
	}

	// ------------------------------------------------------------------------------------------------ dirty rows
	void MarkDirty(DirtyRows& dirty, u32 row)
	{
		const u32 block = row / DIRTY_BLOCK_ROWS;

		if (block >= dirty.m_BlockVersions.size())
		{
			dirty.m_BlockVersions.resize(block + 1, 0);
		}

		dirty.m_BlockVersions[block] = dirty.m_Version;
	}

	bool IsNewDirtyRowsReader(const DirtyRows& dirty, const DirtyRowsReader& reader)
	{
		// The id tells apart a table rebuilt at the same address; the address tells apart a copy, which carries the same id.
		// MarkDirtyRowsSeen leaves a reader's version below the table's. A reader at or above it has read a later state of the
		// table, which an older copy has since replaced.
		return reader.m_Table != &dirty || reader.m_TableId != dirty.m_TableId || reader.m_SeenVersion >= dirty.m_Version;
	}

	void CollectDirtyRanges
	(
		const DirtyRows& dirty,
		const DirtyRowsReader& reader,
		u32 rowCount,
		std::vector<render::RowRange>& ranges
	)
	{
		ranges.clear();

		if (IsNewDirtyRowsReader(dirty, reader))
		{
			if (rowCount > 0)
			{
				ranges.push_back({ .m_First = 0, .m_Count = rowCount });
			}

			return;
		}

		const u32 blockCount = (rowCount + DIRTY_BLOCK_ROWS - 1) / DIRTY_BLOCK_ROWS;
		const u32 storedBlocks = static_cast<u32>(dirty.m_BlockVersions.size());
		u32 runStart = INVALID_ROW;

		for (u32 block = 0; block <= blockCount; ++block)
		{
			const bool isDirty =
				block < blockCount && block < storedBlocks && dirty.m_BlockVersions[block] > reader.m_SeenVersion;

			if (isDirty && runStart == INVALID_ROW)
			{
				runStart = block;
			}
			else if (!isDirty && runStart != INVALID_ROW)
			{
				const u32 first = runStart * DIRTY_BLOCK_ROWS;
				const u32 end = std::min(block * DIRTY_BLOCK_ROWS, rowCount);
				ranges.push_back({ .m_First = first, .m_Count = end - first });
				runStart = INVALID_ROW;
			}
		}
	}

	void MarkDirtyRowsSeen(DirtyRows& dirty, DirtyRowsReader& reader)
	{
		// Changes up to now carry versions <= m_Version; from here on they carry m_Version + 1 and up, which this reader has
		// not seen. A 64-bit version does not wrap in practice (one step per read).
		reader.m_SeenVersion = dirty.m_Version;
		reader.m_Table = &dirty;
		reader.m_TableId = dirty.m_TableId;
		++dirty.m_Version;
	}

	void ClearDirty(DirtyRows& dirty)
	{
		std::fill(dirty.m_BlockVersions.begin(), dirty.m_BlockVersions.end(), u64{ 0 });
	}

	// ------------------------------------------------------------------------------------------------ instances
} // namespace render

namespace
{
	void WriteRow(render::InstanceTable& table, const render::MeshRecord& mesh, u32 row, const core::Affine& transform)
	{
		const core::Sphere bounds = TransformSphere(mesh.m_BoundingSphere, transform);
		table.m_BoundsX[row] = bounds.m_Center.x;
		table.m_BoundsY[row] = bounds.m_Center.y;
		table.m_BoundsZ[row] = bounds.m_Center.z;
		table.m_BoundsRadius[row] = bounds.m_Radius;
		table.m_WorldFromLocal[row] = transform;
		MarkDirty(table.m_DirtyRows, row);
	}

	// The mesh a live row draws, or nullptr when that mesh was removed (its slot may hold another mesh by now).
	const render::MeshRecord* FindInstanceMesh(const render::InstanceTable& table, const render::MeshTable& meshes, u32 row)
	{
		const render::MeshHandle handle
		{
			.m_Index = table.m_Mesh[row],
			.m_Generation = table.m_MeshGeneration[row],
		};

		return core::FindHandlePoolItem(meshes.m_Pool, handle);
	}

	// Rows SetTransforms handles per batch (its scratch arrays live on the stack: 64 * (12 + 48 + 16 + 4) bytes).
	constexpr u32 TRANSFORM_CHUNK_ROWS = 64;

	// Collects the live rows of `rows` from `index` on, until the chunk is full or the list ends: their row numbers, the
	// local bounds of their meshes and their new transforms. `index` ends after the last entry looked at; returns the count.
	u32 GatherTransformChunk
	(
		const render::InstanceTable& table,
		const render::MeshTable& meshes,
		const u32* rows,
		const core::Affine* worldFromLocal,
		u32 count,
		u32& index,
		u32* chunkRows,
		core::Sphere* localSpheres,
		core::Affine* transforms
	)
	{
		u32 inChunk = 0;

		for (; index < count && inChunk < TRANSFORM_CHUNK_ROWS; ++index)
		{
			const u32 row = rows[index];
			const u32 rowCount = InstanceRowCount(table);

			if (row >= rowCount || table.m_MeshGeneration[row] == 0)
			{
				continue;
			}

			const render::MeshRecord* mesh = FindInstanceMesh(table, meshes, row);

			if (mesh == nullptr)
			{
				continue;
			}

			chunkRows[inChunk] = row;
			localSpheres[inChunk] = mesh->m_BoundingSphere;
			transforms[inChunk] = worldFromLocal[index];
			++inChunk;
		}

		return inChunk;
	}
} // namespace

namespace render
{

	u32 AddInstance(render::InstanceTable& table, const render::MeshTable& meshes, const InstanceDesc& desc)
	{
		const render::MeshRecord* mesh = core::FindHandlePoolItem(meshes.m_Pool, desc.m_Mesh);

		if (mesh == nullptr)
		{
			return INVALID_ROW;
		}

		u32 row;

		if (!table.m_FreeRows.empty())
		{
			row = table.m_FreeRows.back();
			table.m_FreeRows.pop_back();
		}
		else
		{
			row = InstanceRowCount(table);
			table.m_BoundsX.push_back(0.0f);
			table.m_BoundsY.push_back(0.0f);
			table.m_BoundsZ.push_back(0.0f);
			table.m_BoundsRadius.push_back(0.0f);
			table.m_PassMask.push_back(0);
			table.m_WorldFromLocal.emplace_back();
			table.m_Mesh.push_back(0);
			table.m_MeshGeneration.push_back(0);
			table.m_Material.push_back(0);
		}

		table.m_PassMask[row] = desc.m_PassMask;
		table.m_Mesh[row] = desc.m_Mesh.m_Index;
		table.m_MeshGeneration[row] = desc.m_Mesh.m_Generation;
		table.m_Material[row] = desc.m_Material.m_Index;
		WriteRow(table, *mesh, row, desc.m_WorldFromLocal);

		return row;
	}

	void RemoveInstance(render::InstanceTable& table, u32 row)
	{
		// The generation says whether the row is free; the pass mask cannot, a hidden row has mask 0 as well.
		const u32 rowCount = InstanceRowCount(table);

		if (row >= rowCount || table.m_MeshGeneration[row] == 0)
		{
			return;
		}

		table.m_PassMask[row] = 0;
		table.m_MeshGeneration[row] = 0;
		table.m_BoundsRadius[row] = 0.0f;
		table.m_FreeRows.push_back(row);
		MarkDirty(table.m_DirtyRows, row);
	}

	void SetTransform
	(
		render::InstanceTable& table,
		const render::MeshTable& meshes,
		u32 row,
		const core::Affine& worldFromLocal
	)
	{
		// As in RemoveInstance: the generation says whether the row is free, a hidden row (mask 0) takes transforms.
		const u32 rowCount = InstanceRowCount(table);

		if (row >= rowCount || table.m_MeshGeneration[row] == 0)
		{
			return;
		}

		const render::MeshRecord* mesh = FindInstanceMesh(table, meshes, row);

		if (mesh == nullptr)
		{
			return;
		}

		WriteRow(table, *mesh, row, worldFromLocal);
	}

	void SetTransforms
	(
		render::InstanceTable& table,
		const render::MeshTable& meshes,
		const u32* rows,
		const core::Affine* worldFromLocal,
		u32 count
	)
	{
		// the scratch arrays below live on the stack: 64 * (12 + 48 + 16 + 4) bytes
		core::Sphere localSpheres[TRANSFORM_CHUNK_ROWS];
		core::Affine transforms[TRANSFORM_CHUNK_ROWS];
		core::Sphere bounds[TRANSFORM_CHUNK_ROWS];
		u32 chunkRows[TRANSFORM_CHUNK_ROWS];
		u32 index = 0;

		while (index < count)
		{
			const u32 inChunk =
				GatherTransformChunk(table, meshes, rows, worldFromLocal, count, index, chunkRows, localSpheres, transforms);

			core::TransformSpheres(localSpheres, transforms, inChunk, bounds);

			for (u32 i = 0; i < inChunk; ++i)
			{
				const u32 row = chunkRows[i];
				table.m_BoundsX[row] = bounds[i].m_Center.x;
				table.m_BoundsY[row] = bounds[i].m_Center.y;
				table.m_BoundsZ[row] = bounds[i].m_Center.z;
				table.m_BoundsRadius[row] = bounds[i].m_Radius;
				table.m_WorldFromLocal[row] = transforms[i];
				MarkDirty(table.m_DirtyRows, row);
			}
		}
	}

	void HideInstancesOfRemovedMeshes(render::InstanceTable& table, const render::MeshTable& meshes)
	{
		if (table.m_SeenMeshRemovalCount == meshes.m_RemovalCount)
		{
			return;
		}

		for (u32 row = 0; row < InstanceRowCount(table); ++row)
		{
			if (table.m_PassMask[row] == 0)
			{
				continue;
			}

			const render::MeshRecord* mesh = FindInstanceMesh(table, meshes, row);

			if (mesh == nullptr)
			{
				table.m_PassMask[row] = 0;
				MarkDirty(table.m_DirtyRows, row);
			}
		}

		table.m_SeenMeshRemovalCount = meshes.m_RemovalCount;
	}

	u32 LiveInstanceCount(const render::InstanceTable& table)
	{
		return InstanceRowCount(table) - static_cast<u32>(table.m_FreeRows.size());
	}

	// ------------------------------------------------------------------------------------------------ GPU records
	void PackInstancesGPU(const render::InstanceTable& table, render::RowRange range, InstanceGPU* out)
	{
		for (u32 i = 0; i < range.m_Count; ++i)
		{
			const u32 row = range.m_First + i;
			const f32* m = table.m_WorldFromLocal[row].m_Values;
			InstanceGPU& gpu = out[i];
			std::memcpy(gpu.m_Row0, m, sizeof(gpu.m_Row0));
			std::memcpy(gpu.m_Row1, m + 4, sizeof(gpu.m_Row1));
			std::memcpy(gpu.m_Row2, m + 8, sizeof(gpu.m_Row2));
			gpu.m_Material = table.m_Material[row];
			gpu.m_Padding[0] = gpu.m_Padding[1] = gpu.m_Padding[2] = 0;
		}
	}

	void PackInstancesPackedGPU(const render::InstanceTable& table, render::RowRange range, InstancePackedGPU* out)
	{
		const auto pair = [](f32 low, f32 high)
		{
			const u32 lowHalf = static_cast<u32>(core::FloatToHalf(low));
			const u32 highHalf = static_cast<u32>(core::FloatToHalf(high));

			return lowHalf | (highHalf << 16);
		};

		for (u32 i = 0; i < range.m_Count; ++i)
		{
			const u32 row = range.m_First + i;
			// three rows of four: linear part, then translation in .w
			const f32* m = table.m_WorldFromLocal[row].m_Values;
			InstancePackedGPU& gpu = out[i];
			gpu.m_Translation[0] = m[3];
			gpu.m_Translation[1] = m[7];
			gpu.m_Translation[2] = m[11];
			gpu.m_LinearHalves[0] = pair(m[0], m[1]);
			gpu.m_LinearHalves[1] = pair(m[2], m[4]);
			gpu.m_LinearHalves[2] = pair(m[5], m[6]);
			gpu.m_LinearHalves[3] = pair(m[8], m[9]);
			gpu.m_LastLinearAndMaterial = static_cast<u32>(core::FloatToHalf(m[10])) | (table.m_Material[row] << 16);
		}
	}

	void PackCullRecords(const render::InstanceTable& table, render::RowRange range, CullRecordGPU* out)
	{
		for (u32 i = 0; i < range.m_Count; ++i)
		{
			const u32 row = range.m_First + i;
			CullRecordGPU& record = out[i];
			record.m_Sphere[0] = table.m_BoundsX[row];
			record.m_Sphere[1] = table.m_BoundsY[row];
			record.m_Sphere[2] = table.m_BoundsZ[row];
			record.m_Sphere[3] = table.m_BoundsRadius[row];
			record.m_Mesh = table.m_Mesh[row];
			record.m_PassMask = table.m_PassMask[row];
			record.m_Padding[0] = record.m_Padding[1] = 0;
		}
	}

	void PackMeshRecordsGPU(const render::MeshTable& meshes, std::vector<MeshRecordGPU>& out)
	{
		u32 slots = 0;

		for (u32 i = 0; i < meshes.m_Pool.m_Slots.m_Capacity; ++i)
		{
			slots = core::IsSlotInUse(meshes.m_Pool.m_Slots, i) ? i + 1 : slots;
		}

		out.assign(slots, MeshRecordGPU{});

		for (u32 i = 0; i < slots; ++i)
		{
			if (!core::IsSlotInUse(meshes.m_Pool.m_Slots, i))
			{
				continue;
			}

			const render::MeshRecord& record = meshes.m_Pool.m_Items[i];
			out[i].m_IndexCount = record.m_IndexCount;
			out[i].m_FirstIndex = record.m_FirstIndex;
			out[i].m_BaseVertex = record.m_BaseVertex;
			out[i].m_IsValid = 1;
			out[i].m_LodCount = record.m_LodCount;

			// the levels not in use stay zero
			u32* lodFirst[MAX_GPU_LOD_COUNT - 1] =
			{
				&out[i].m_Lod1FirstIndex,
				&out[i].m_Lod2FirstIndex,
				&out[i].m_Lod3FirstIndex,
			};

			u32* lodCount[MAX_GPU_LOD_COUNT - 1] =
			{
				&out[i].m_Lod1IndexCount,
				&out[i].m_Lod2IndexCount,
				&out[i].m_Lod3IndexCount,
			};

			f32* lodError[MAX_GPU_LOD_COUNT - 1] = { &out[i].m_Lod1Error, &out[i].m_Lod2Error, &out[i].m_Lod3Error };

			for (u32 k = 0; k < record.m_LodCount; ++k)
			{
				*lodFirst[k] = record.m_Lods[k].m_FirstIndex;
				*lodCount[k] = record.m_Lods[k].m_IndexCount;
				*lodError[k] = record.m_Lods[k].m_RelativeError;
			}
		}
	}

	void PackMaterialsGPU(const MaterialTable& table, std::vector<MaterialGPU>& out)
	{
		// one past the highest slot in use: the GPU array need not cover the whole pool capacity
		u32 used = 0;

		for (u32 i = 0; i < table.m_Pool.m_Slots.m_Capacity; ++i)
		{
			used = core::IsSlotInUse(table.m_Pool.m_Slots, i) ? i + 1 : used;
		}

		out.assign(used, MaterialGPU{});

		for (u32 i = 0; i < used; ++i)
		{
			if (!core::IsSlotInUse(table.m_Pool.m_Slots, i))
			{
				continue;
			}

			const MaterialRecord& record = table.m_Pool.m_Items[i];
			out[i].m_BaseColorMetallic[0] = record.m_BaseColor[0];
			out[i].m_BaseColorMetallic[1] = record.m_BaseColor[1];
			out[i].m_BaseColorMetallic[2] = record.m_BaseColor[2];
			out[i].m_BaseColorMetallic[3] = record.m_Metallic;
			out[i].m_RoughnessOcclusionStrength[0] = record.m_Roughness;
			out[i].m_RoughnessOcclusionStrength[1] = record.m_OcclusionStrength;

			for (u32 channel = 0; channel < 3; ++channel)
			{
				out[i].m_EmissiveNormalScale[channel] = record.m_Emissive[channel];
			}

			out[i].m_EmissiveNormalScale[3] = record.m_NormalScale;
			out[i].m_TextureIndices[0] = record.m_BaseColorTexture;
			out[i].m_TextureIndices[1] = record.m_MetallicRoughnessTexture;
			out[i].m_TextureIndices[2] = record.m_NormalTexture;
			out[i].m_TextureIndices[3] = record.m_OcclusionTexture;
			out[i].m_EmissiveTexturePadding[0] = record.m_EmissiveTexture;
		}
	}

	bool AnyMaterialHasNormalMap(const MaterialTable& table)
	{
		const core::HandlePool<MaterialRecord>& pool = table.m_Pool;

		for (u32 i = 0; i < pool.m_Slots.m_Capacity; ++i)
		{
			const bool isInUse = core::IsSlotInUse(pool.m_Slots, i);

			if (isInUse && pool.m_Items[i].m_NormalTexture != NO_MATERIAL_TEXTURE)
			{
				return true;
			}
		}

		return false;
	}
} // namespace render
