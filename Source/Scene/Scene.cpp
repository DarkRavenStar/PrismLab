// Source/Scene/Scene.cpp
// Scene tables: handles, structure flush (counting sort by depth), edits, selection, transform propagation job, checks.
// Free functions over the public SceneTables; the only class used is jobs::JobSystem.

#include "Scene.h"

#include <algorithm>
#include <cstring>
#include <numeric>
#include <utility>

#include "Core/Assert.h"
#include "Core/Hash.h"
#include "Jobs/JobSystem.h"

namespace
{

	constexpr u32 UNRESOLVED_DEPTH = 0xffffffffu;

	const core::Affine IDENTITY_AFFINE = {};

	// ------------------------------------------------------------------------------------------------ handles
	bool IsSlotAlive(const scene::SceneRuntime& runtime, scene::NodeHandle node)
	{
		const size_t slotCount = runtime.m_SlotRows.size();

		if (node.m_Generation == 0 || node.m_Index >= slotCount)
		{
			return false;
		}

		const bool isGenerationCurrent = runtime.m_SlotGenerations[node.m_Index] == node.m_Generation;
		const bool isRowAssigned = runtime.m_SlotRows[node.m_Index] != scene::NO_ROW;

		return isGenerationCurrent && isRowAssigned;
	}

	u32 RowOfNoFlush(const scene::SceneRuntime& runtime, scene::NodeHandle node)
	{
		return IsSlotAlive(runtime, node) ? runtime.m_SlotRows[node.m_Index] : scene::NO_ROW;
	}

	scene::NodeHandle AllocateSlot(scene::SceneRuntime& runtime, u32 row)
	{
		u32 slot = 0;

		if (!runtime.m_FreeSlots.empty())
		{
			slot = runtime.m_FreeSlots.back();
			runtime.m_FreeSlots.pop_back();
		}
		else
		{
			slot = static_cast<u32>(runtime.m_SlotRows.size());
			runtime.m_SlotRows.push_back(scene::NO_ROW);
			runtime.m_SlotGenerations.push_back(1);
		}

		runtime.m_SlotRows[slot] = row;

		return { .m_Index = slot, .m_Generation = runtime.m_SlotGenerations[slot] };
	}

	void FreeSlot(scene::SceneRuntime& runtime, u32 slot)
	{
		runtime.m_SlotRows[slot] = scene::NO_ROW;
		const u32 next = runtime.m_SlotGenerations[slot] + 1;
		// generation 0 is the null handle
		runtime.m_SlotGenerations[slot] = next == 0 ? 1 : next;
		runtime.m_FreeSlots.push_back(slot);
	}

	// Destroys one row: its handle goes stale at once; the row goes at the next flush.
	void MarkRowDead(scene::SceneRuntime& runtime, u32 row)
	{
		runtime.m_IsDead[row] = 1;
		runtime.m_IsSelected[row] = 0; // SelectionCount must not count a destroyed node before the next flush
		FreeSlot(runtime, runtime.m_Slots[row]);
	}

	// An edit that can change what is drawn: both counters move.
	void CountTransformEdit(scene::SceneRuntime& runtime)
	{
		++runtime.m_Version;
		++runtime.m_TransformVersion;
	}

	void Touch(scene::SceneTables& scene, u32 row)
	{
		scene.m_Runtime.m_LocalDirty[row] = 1;
		scene.m_Runtime.m_HasDirtyRows = true;
		CountTransformEdit(scene.m_Runtime);
	}

	// out[newRow[r]] = in[r] for the rows that survive. `out` is caller-owned scratch: resize keeps its capacity, and the
	// swap hands the old column buffer to the scratch, so the next flush reuses both buffers instead of allocating.
	template <typename T>
	void PermuteColumn(std::vector<T>& column, std::vector<T>& out, const std::vector<u32>& newRow, u32 newCount)
	{
		// resize keeps the elements the scratch holds: newRow maps the survivors onto exactly 0 .. newCount - 1, so every one
		// of them is overwritten below (MoveColumnsToNewRows asserts it), and the zero fill would write each row twice.
		out.resize(newCount);

		for (u32 row = 0; row < newRow.size(); ++row)
		{
			if (newRow[row] != scene::NO_ROW)
			{
				out[newRow[row]] = std::move(column[row]);
			}
		}

		column.swap(out);
	}

	// Appends one row to every column; the caller sets m_SlotRows and the dirty flags.
	void AppendRow(scene::SceneTables& scene, u32 parentRow, u32 slot, const scene::NodeDesc& desc)
	{
		scene::SceneRuntime& runtime = scene.m_Runtime;
		scene.m_Names.push_back(desc.m_Name);
		scene.m_Parents.push_back(parentRow);
		scene.m_Locals.push_back(desc.m_Local);
		scene.m_IsVisible.push_back(desc.m_IsVisible ? 1 : 0);
		scene.m_ModelInstances.push_back(desc.m_ModelInstance);
		scene.m_SourceNodes.push_back(desc.m_SourceNode);
		runtime.m_Worlds.emplace_back();
		runtime.m_Slots.push_back(slot);
		runtime.m_Depths.push_back(0);
		runtime.m_LocalDirty.push_back(1);
		runtime.m_WorldChanged.push_back(0);
		runtime.m_IsShown.push_back(1);
		runtime.m_IsSelected.push_back(0);
		runtime.m_IsDead.push_back(0);
	}

	// True when every node's slot is free and its parent is null, alive, or earlier in the list.
	bool CanRevive(const scene::SceneRuntime& runtime, std::span<const scene::NodeSnapshot> nodes)
	{
		const size_t slotCount = runtime.m_SlotRows.size();
		// per slot: the generation this list brings back, 0 for none
		std::vector<u32> revived(slotCount, 0);

		for (const scene::NodeSnapshot& node : nodes)
		{
			const scene::NodeHandle handle = node.m_Handle;

			if (handle.m_Generation == 0 || handle.m_Index >= slotCount)
			{
				return false;
			}

			if (runtime.m_SlotRows[handle.m_Index] != scene::NO_ROW || revived[handle.m_Index] != 0)
			{
				return false;
			}

			const scene::NodeHandle parent = node.m_Parent;
			const bool isRoot = parent.m_Generation == 0;
			const bool isEarlier = parent.m_Index < slotCount && revived[parent.m_Index] == parent.m_Generation;

			const bool isAlive = IsSlotAlive(runtime, parent);

			if (!isRoot && !isEarlier && !isAlive)
			{
				return false;
			}

			revived[handle.m_Index] = handle.m_Generation;
		}

		return true;
	}

	// ------------------------------------------------------------------------------------------------ propagation kernel
	// Raw column pointers of one propagation pass (a job captures the address of this struct).
	struct PropagateColumns
	{
		const u32* m_Parents = nullptr;
		const scene::LocalTransformComponent* m_Locals = nullptr;
		const u8* m_IsVisible = nullptr;
		core::Affine* m_Worlds = nullptr;
		u8* m_LocalDirty = nullptr;
		u8* m_WorldChanged = nullptr;
		u8* m_IsShown = nullptr;
	};

	// One root row: its world is its local transform.
	void PropagateRootRow(const PropagateColumns& columns, u32 row)
	{
		const u8 changed = columns.m_LocalDirty[row];

		if (changed)
		{
			columns.m_Worlds[row] = scene::LocalMatrix(columns.m_Locals[row]);
			columns.m_IsShown[row] = columns.m_IsVisible[row];
		}

		columns.m_WorldChanged[row] = changed;
	}

	// One child row: its world is the parent's world times its local transform.
	void PropagateChildRow(const PropagateColumns& columns, u32 row, u32 parent)
	{
		const u8 changed = columns.m_LocalDirty[row] | columns.m_WorldChanged[parent];

		if (changed)
		{
			columns.m_Worlds[row] = scene::MultiplyAffine(columns.m_Worlds[parent], scene::LocalMatrix(columns.m_Locals[row]));

			columns.m_IsShown[row] = columns.m_IsVisible[row] & columns.m_IsShown[parent];
		}

		columns.m_WorldChanged[row] = changed;
	}

	// Rows [begin, end) of one level: the parents are in earlier levels and already final.
	void PropagateRows(const PropagateColumns& columns, u32 begin, u32 end)
	{
		for (u32 row = begin; row < end; ++row)
		{
			const u32 parent = columns.m_Parents[row];

			if (parent == scene::NO_ROW)
			{
				PropagateRootRow(columns, row);
			}
			else
			{
				PropagateChildRow(columns, row, parent);
			}

			columns.m_LocalDirty[row] = 0;
		}
	}

	PropagateColumns MakePropagateColumns(scene::SceneTables& scene)
	{
		scene::SceneRuntime& runtime = scene.m_Runtime;

		return
		{
			.m_Parents = scene.m_Parents.data(),
			.m_Locals = scene.m_Locals.data(),
			.m_IsVisible = scene.m_IsVisible.data(),
			.m_Worlds = runtime.m_Worlds.data(),
			.m_LocalDirty = runtime.m_LocalDirty.data(),
			.m_WorldChanged = runtime.m_WorldChanged.data(),
			.m_IsShown = runtime.m_IsShown.data(),
		};
	}

	// Returns false when there is nothing to propagate (after clearing last frame's changed flags).
	bool BeginPropagation(scene::SceneTables& scene)
	{
		FlushStructure(scene);
		scene::SceneRuntime& runtime = scene.m_Runtime;

		if (!runtime.m_HasDirtyRows)
		{
			if (runtime.m_HasChangedRows)
			{
				std::memset(runtime.m_WorldChanged.data(), 0, runtime.m_WorldChanged.size());
				runtime.m_HasChangedRows = false;
			}

			return false;
		}

		return true;
	}

	void EndPropagation(scene::SceneTables& scene)
	{
		scene.m_Runtime.m_HasDirtyRows = false;
		scene.m_Runtime.m_HasChangedRows = true;
		CountTransformEdit(scene.m_Runtime);
	}

	void ResetRuntimeColumns(scene::SceneRuntime& runtime, u32 rowCount)
	{
		runtime.m_Worlds.assign(rowCount, core::Affine{});
		runtime.m_Depths.assign(rowCount, 0);
		runtime.m_LocalDirty.assign(rowCount, 1);
		runtime.m_WorldChanged.assign(rowCount, 0);
		runtime.m_IsShown.assign(rowCount, 1);
		runtime.m_IsSelected.assign(rowCount, 0);
		runtime.m_IsDead.assign(rowCount, 0);
	}

	// ------------------------------------------------------------------------------------------------ structure flush
	// Resolves the depth and "dead because an ancestor is dead" of the unresolved row `start` and of the unresolved
	// ancestors above it (one walk up). `chain` is scratch space.
	void ResolveDepthsFrom(scene::SceneTables& scene, u32 start, u32 rowCount, std::vector<u32>& chain)
	{
		scene::SceneRuntime& runtime = scene.m_Runtime;
		chain.clear();
		bool hasBase = false;
		u32 baseDepth = 0;
		u8 baseDead = 0;

		for (u32 row = start; chain.size() <= rowCount;)
		{
			if (runtime.m_Depths[row] != UNRESOLVED_DEPTH)
			{
				hasBase = true;
				baseDepth = runtime.m_Depths[row];
				baseDead = runtime.m_IsDead[row];
				break;
			}

			chain.push_back(row);
			row = scene.m_Parents[row];

			if (row == scene::NO_ROW)
			{
				break;
			}
		}

		for (u32 i = static_cast<u32>(chain.size()); i-- > 0;)
		{
			const u32 row = chain[i];
			runtime.m_Depths[row] = hasBase ? baseDepth + 1 : 0;
			runtime.m_IsDead[row] = static_cast<u8>(runtime.m_IsDead[row] | (hasBase ? baseDead : 0));

			hasBase = true;
			baseDepth = runtime.m_Depths[row];
			baseDead = runtime.m_IsDead[row];
		}
	}

	// Depth of every row and "dead because an ancestor is dead", one walk up per unresolved row (each row resolves once).
	void ResolveDepths(scene::SceneTables& scene, u32 rowCount)
	{
		scene::SceneRuntime& runtime = scene.m_Runtime;
		runtime.m_Depths.assign(rowCount, UNRESOLVED_DEPTH);
		// Free until the column moves, which assign it before use.
		std::vector<u32>& chain = runtime.m_ScratchRows;

		for (u32 start = 0; start < rowCount; ++start)
		{
			if (runtime.m_Depths[start] == UNRESOLVED_DEPTH)
			{
				ResolveDepthsFrom(scene, start, rowCount, chain);
			}
		}
	}

	// Writes the start of every depth level among the surviving rows into `runtime.m_LevelStarts` (one more entry than
	// levels, capacity kept); `aliveCount` receives the number of surviving rows.
	void BuildLevelStarts(scene::SceneRuntime& runtime, u32 rowCount, u32& aliveCount)
	{
		u32 maxDepth = 0;
		aliveCount = 0;

		for (u32 row = 0; row < rowCount; ++row)
		{
			if (!runtime.m_IsDead[row])
			{
				maxDepth = std::max(maxDepth, runtime.m_Depths[row]);
				++aliveCount;
			}
		}

		std::vector<u32>& levelStarts = runtime.m_LevelStarts;
		levelStarts.assign(static_cast<size_t>(maxDepth) + 2, 0);

		for (u32 row = 0; row < rowCount; ++row)
		{
			if (!runtime.m_IsDead[row])
			{
				++levelStarts[runtime.m_Depths[row] + 1];
			}
		}

		for (size_t level = 1; level < levelStarts.size(); ++level)
		{
			levelStarts[level] += levelStarts[level - 1];
		}
	}

	// The new row of every surviving row (NO_ROW for a dead one), written to `runtime.m_ScratchNewRows`; false when
	// some row moves. Reads `runtime.m_LevelStarts`.
	bool AssignNewRows(scene::SceneRuntime& runtime, u32 rowCount, u32 aliveCount)
	{
		const std::vector<u32>& levelStarts = runtime.m_LevelStarts;
		// The next free entry of every level; m_ScratchRows is free until the column moves.
		std::vector<u32>& cursor = runtime.m_ScratchRows;
		cursor.assign(levelStarts.begin(), levelStarts.end() - 1);
		std::vector<u32>& newRow = runtime.m_ScratchNewRows;
		newRow.assign(rowCount, scene::NO_ROW);
		bool isIdentity = aliveCount == rowCount;

		for (u32 row = 0; row < rowCount; ++row)
		{
			if (!runtime.m_IsDead[row])
			{
				newRow[row] = cursor[runtime.m_Depths[row]]++;
				isIdentity = isIdentity && newRow[row] == row;
			}
		}

		return isIdentity;
	}

	// True when the surviving rows move to exactly the rows 0 .. newCount - 1, each once, so a permutation by `newRow` writes
	// every row of its output column. Only the debug-build assert below calls it.
	[[maybe_unused]] bool IsEveryNewRowWrittenOnce(const std::vector<u32>& newRow, u32 newCount)
	{
		std::vector<u8> isWritten(newCount, 0);
		u32 writtenCount = 0;

		for (u32 destination : newRow)
		{
			if (destination == scene::NO_ROW)
			{
				continue;
			}

			if (destination >= newCount || isWritten[destination] != 0)
			{
				return false;
			}

			isWritten[destination] = 1;
			++writtenCount;
		}

		return writtenCount == newCount;
	}

	// Moves every column to its new row.
	void MoveColumnsToNewRows(scene::SceneTables& scene, const std::vector<u32>& newRow, u32 rowCount, u32 aliveCount)
	{
		scene::SceneRuntime& runtime = scene.m_Runtime;
		CORE_ASSERT(IsEveryNewRowWrittenOnce(newRow, aliveCount));
		std::vector<u32>& parents = runtime.m_ScratchRows;
		parents.assign(aliveCount, 0);

		for (u32 row = 0; row < rowCount; ++row)
		{
			if (newRow[row] != scene::NO_ROW)
			{
				parents[newRow[row]] = scene.m_Parents[row] == scene::NO_ROW ? scene::NO_ROW : newRow[scene.m_Parents[row]];
			}
		}

		// The old parent column becomes the u32 scratch, which the next PermuteColumn calls reassign before use.
		scene.m_Parents.swap(parents);
		PermuteColumn(scene.m_Names, runtime.m_ScratchNames, newRow, aliveCount);
		PermuteColumn(scene.m_Locals, runtime.m_ScratchLocals, newRow, aliveCount);
		PermuteColumn(scene.m_IsVisible, runtime.m_ScratchBytes, newRow, aliveCount);
		PermuteColumn(scene.m_ModelInstances, runtime.m_ScratchRows, newRow, aliveCount);
		PermuteColumn(scene.m_SourceNodes, runtime.m_ScratchRows, newRow, aliveCount);
		PermuteColumn(runtime.m_Worlds, runtime.m_ScratchWorlds, newRow, aliveCount);
		PermuteColumn(runtime.m_Slots, runtime.m_ScratchRows, newRow, aliveCount);
		PermuteColumn(runtime.m_Depths, runtime.m_ScratchRows, newRow, aliveCount);
		PermuteColumn(runtime.m_LocalDirty, runtime.m_ScratchBytes, newRow, aliveCount);
		PermuteColumn(runtime.m_WorldChanged, runtime.m_ScratchBytes, newRow, aliveCount);
		PermuteColumn(runtime.m_IsShown, runtime.m_ScratchBytes, newRow, aliveCount);
		PermuteColumn(runtime.m_IsSelected, runtime.m_ScratchBytes, newRow, aliveCount);
		runtime.m_IsDead.assign(aliveCount, 0);

		for (u32 row = 0; row < aliveCount; ++row)
		{
			runtime.m_SlotRows[runtime.m_Slots[row]] = row;
		}
	}
} // namespace

namespace scene
{
	// ------------------------------------------------------------------------------------------------ structure
	scene::NodeHandle CreateNode(scene::SceneTables& scene, const NodeDesc& desc)
	{
		scene::SceneRuntime& runtime = scene.m_Runtime;
		u32 parentRow = scene::NO_ROW;

		if (desc.m_Parent.m_Generation != 0)
		{
			parentRow = RowOfNoFlush(runtime, desc.m_Parent);

			if (parentRow == scene::NO_ROW)
			{
				return {};
			}

			// Depth of the new node = steps up to a root + 1 (the depth column may be stale until the next flush).
			u32 steps = 1;

			for (u32 row = parentRow; scene.m_Parents[row] != scene::NO_ROW; row = scene.m_Parents[row])
			{
				++steps;
			}

			if (steps >= MAX_HIERARCHY_DEPTH)
			{
				return {};
			}
		}

		const u32 row = static_cast<u32>(scene.m_Parents.size());
		const scene::NodeHandle handle = AllocateSlot(runtime, row);
		AppendRow(scene, parentRow, handle.m_Index, desc);
		runtime.m_IsStructureDirty = true;
		runtime.m_HasDirtyRows = true;
		CountTransformEdit(runtime);

		return handle;
	}

	SceneResult SetParent(scene::SceneTables& scene, scene::NodeHandle child, scene::NodeHandle parent)
	{
		FlushStructure(scene);
		scene::SceneRuntime& runtime = scene.m_Runtime;
		const u32 childRow = RowOfNoFlush(runtime, child);
		const bool hasParent = parent.m_Generation != 0;
		const u32 parentRow = hasParent ? RowOfNoFlush(runtime, parent) : scene::NO_ROW;

		if (childRow == scene::NO_ROW || (hasParent && parentRow == scene::NO_ROW))
		{
			return SceneResult::STALE_HANDLE;
		}

		if (childRow == parentRow)
		{
			return SceneResult::SELF_PARENT;
		}

		for (u32 row = parentRow; row != scene::NO_ROW; row = scene.m_Parents[row])
		{
			if (row == childRow)
			{
				return SceneResult::CYCLE;
			}
		}

		// Height of the child's subtree: rows after childRow whose parent is inside the subtree (rows are in level order).
		const u32 rowCount = static_cast<u32>(scene.m_Parents.size());
		// Scene scratch, not a per-call allocation: a drag in the outliner calls SetParent once per node.
		std::vector<u8>& isInSubtree = runtime.m_ScratchBytes;
		isInSubtree.assign(rowCount, 0);
		isInSubtree[childRow] = 1;
		u32 height = 0;

		for (u32 row = childRow + 1; row < rowCount; ++row)
		{
			const u32 rowParent = scene.m_Parents[row];

			if (rowParent != scene::NO_ROW && isInSubtree[rowParent])
			{
				isInSubtree[row] = 1;
				height = std::max(height, runtime.m_Depths[row] - runtime.m_Depths[childRow]);
			}
		}

		const u32 newDepth = parentRow == scene::NO_ROW ? 0 : runtime.m_Depths[parentRow] + 1;

		if (newDepth + height >= MAX_HIERARCHY_DEPTH)
		{
			return SceneResult::TOO_DEEP;
		}

		if (scene.m_Parents[childRow] != parentRow)
		{
			scene.m_Parents[childRow] = parentRow;
			runtime.m_IsStructureDirty = true;
			Touch(scene, childRow);
		}

		return SceneResult::OK;
	}

	void DestroyNode(scene::SceneTables& scene, scene::NodeHandle node)
	{
		FlushStructure(scene);
		scene::SceneRuntime& runtime = scene.m_Runtime;
		const u32 firstRow = RowOfNoFlush(runtime, node);

		if (firstRow == scene::NO_ROW)
		{
			return;
		}

		const u32 rowCount = static_cast<u32>(scene.m_Parents.size());
		MarkRowDead(runtime, firstRow);
		u32 deadCount = 1;

		for (u32 row = firstRow + 1; row < rowCount; ++row)
		{
			const u32 parent = scene.m_Parents[row];

			if (parent != scene::NO_ROW && runtime.m_IsDead[parent])
			{
				MarkRowDead(runtime, row);
				++deadCount;
			}
		}

		runtime.m_DeadCount += deadCount;
		runtime.m_IsStructureDirty = true;
		CountTransformEdit(runtime);
	}

	void DestroyNodes(scene::SceneTables& scene, std::span<const scene::NodeHandle> nodes)
	{
		FlushStructure(scene);
		scene::SceneRuntime& runtime = scene.m_Runtime;
		const u32 rowCount = static_cast<u32>(scene.m_Parents.size());
		const u32 nodeCount = static_cast<u32>(nodes.size());
		// Per row: the first entry of `nodes` that is the row or one of its ancestors (the call of DestroyNode that
		// would take it), nodeCount for a row that stays.
		std::vector<u32> owners(rowCount, nodeCount);

		for (u32 index = 0; index < nodeCount; ++index)
		{
			const u32 row = RowOfNoFlush(runtime, nodes[index]);

			if (row != scene::NO_ROW)
			{
				owners[row] = std::min(owners[row], index);
			}
		}

		// Parents are in earlier rows, so one forward pass hands every owner down its subtree.
		std::vector<u32> ownerStarts(static_cast<size_t>(nodeCount) + 1, 0);
		u32 deadCount = 0;

		for (u32 row = 0; row < rowCount; ++row)
		{
			const u32 parent = scene.m_Parents[row];

			if (parent != scene::NO_ROW)
			{
				owners[row] = std::min(owners[row], owners[parent]);
			}

			if (owners[row] != nodeCount)
			{
				++ownerStarts[owners[row] + 1];
				++deadCount;
			}
		}

		if (deadCount == 0)
		{
			return;
		}

		// Counting sort by owner, rows ascending inside one: the order one DestroyNode after the other frees them in.
		for (u32 index = 1; index <= nodeCount; ++index)
		{
			ownerStarts[index] += ownerStarts[index - 1];
		}

		std::vector<u32> deadRows(deadCount);

		for (u32 row = 0; row < rowCount; ++row)
		{
			if (owners[row] != nodeCount)
			{
				deadRows[ownerStarts[owners[row]]++] = row;
			}
		}

		for (u32 row : deadRows)
		{
			MarkRowDead(runtime, row);
		}

		runtime.m_DeadCount += deadCount;
		runtime.m_IsStructureDirty = true;
		CountTransformEdit(runtime);
	}

	void SnapshotSubtrees(
		scene::SceneTables& scene,
		std::span<const scene::NodeHandle> roots,
		std::vector<scene::NodeSnapshot>& out
	)
	{
		FlushStructure(scene);
		const scene::SceneRuntime& runtime = scene.m_Runtime;
		const u32 rowCount = static_cast<u32>(scene.m_Parents.size());
		std::vector<u8> isTaken(rowCount, 0);
		std::vector<u32> siblingCounts(rowCount + 1, 0);

		for (const scene::NodeHandle root : roots)
		{
			const u32 row = RowOfNoFlush(runtime, root);

			if (row != scene::NO_ROW)
			{
				isTaken[row] = 1;
			}
		}

		out.clear();

		// Parents are in earlier rows, so one forward pass takes every subtree.
		for (u32 row = 0; row < rowCount; ++row)
		{
			const u32 parent = scene.m_Parents[row];
			const bool isUnderTaken = parent != scene::NO_ROW && isTaken[parent] != 0;
			const u32 siblingIndex = siblingCounts[parent == scene::NO_ROW ? rowCount : parent]++;

			if (isTaken[row] == 0 && !isUnderTaken)
			{
				continue;
			}

			isTaken[row] = 1;
			scene::NodeSnapshot& node = out.emplace_back();
			node.m_Handle = HandleAt(scene, row);
			node.m_Parent = parent == scene::NO_ROW ? scene::NodeHandle{} : HandleAt(scene, parent);
			node.m_Row = row;
			node.m_SiblingIndex = siblingIndex;
			FindNodeRecord(scene, node.m_Handle, node.m_Record);
		}
	}

	// Reorder only the rows occupied by each sibling group, preserving their interleaving with other parents.
	void RestoreSiblingOrder(scene::SceneTables& scene, std::span<const scene::NodeSnapshot> nodes)
	{
		scene::SceneRuntime& runtime = scene.m_Runtime;
		const u32 rowCount = static_cast<u32>(scene.m_Parents.size());
		std::vector<u32> siblingIndex(runtime.m_SlotRows.size(), scene::NO_ROW);
		std::vector<u32> existingHead(rowCount + 1, scene::NO_ROW);
		std::vector<u32> revivedHead(rowCount + 1, scene::NO_ROW);
		std::vector<u32> existingTail(rowCount + 1, scene::NO_ROW);
		std::vector<u32> revivedTail(rowCount + 1, scene::NO_ROW);
		std::vector<u32> next(rowCount, scene::NO_ROW);
		std::vector<u32> position(rowCount + 1, 0);

		for (const scene::NodeSnapshot& node : nodes)
		{
			siblingIndex[node.m_Handle.m_Index] = node.m_SiblingIndex;
		}

		for (u32 row = 0; row < rowCount; ++row)
		{
			const u32 parent = scene.m_Parents[row] == scene::NO_ROW ? rowCount : scene.m_Parents[row];
			const bool isRevived = siblingIndex[runtime.m_Slots[row]] != scene::NO_ROW;
			u32& head = isRevived ? revivedHead[parent] : existingHead[parent];
			u32& tail = isRevived ? revivedTail[parent] : existingTail[parent];

			if (tail == scene::NO_ROW)
			{
				head = row;
			}
			else
			{
				next[tail] = row;
			}

			tail = row;
		}

		std::vector<u32>& newRow = runtime.m_ScratchNewRows;
		newRow.resize(rowCount);

		for (u32 target = 0; target < rowCount; ++target)
		{
			const u32 parent = scene.m_Parents[target] == scene::NO_ROW ? rowCount : scene.m_Parents[target];
			const u32 revived = revivedHead[parent];
			const bool takeRevived = revived != scene::NO_ROW &&
				(existingHead[parent] == scene::NO_ROW || siblingIndex[runtime.m_Slots[revived]] <= position[parent]);

			u32& head = takeRevived ? revivedHead[parent] : existingHead[parent];
			newRow[head] = target;
			head = next[head];
			++position[parent];
		}

		MoveColumnsToNewRows(scene, newRow, rowCount, rowCount);
	}

	bool ReviveNodes(scene::SceneTables& scene, std::span<const scene::NodeSnapshot> nodes)
	{
		FlushStructure(scene);
		scene::SceneRuntime& runtime = scene.m_Runtime;

		if (!CanRevive(runtime, nodes))
		{
			return false;
		}

		const u32 oldCount = static_cast<u32>(scene.m_Parents.size());
		const u32 reviveCount = static_cast<u32>(nodes.size());

		std::vector<u8> isRevivedSlot(runtime.m_SlotRows.size(), 0);

		for (const scene::NodeSnapshot& node : nodes)
		{
			isRevivedSlot[node.m_Handle.m_Index] = 1;
		}

		std::erase_if
		(
			runtime.m_FreeSlots,
			[&](u32 slot) { return isRevivedSlot[slot] != 0; }
		);

		for (const scene::NodeSnapshot& node : nodes)
		{
			const bool isRoot = node.m_Parent.m_Generation == 0;
			const u32 parentRow = isRoot ? scene::NO_ROW : RowOfNoFlush(runtime, node.m_Parent);
			const u32 slot = node.m_Handle.m_Index;
			runtime.m_SlotGenerations[slot] = node.m_Handle.m_Generation;
			runtime.m_SlotRows[slot] = static_cast<u32>(scene.m_Parents.size());
			AppendRow
			(
				scene,
				parentRow,
				slot,
				{
					.m_Name = node.m_Record.m_Name,
					.m_Local = node.m_Record.m_Local,
					.m_IsVisible = node.m_Record.m_IsVisible,
					.m_ModelInstance = node.m_Record.m_ModelInstance,
					.m_SourceNode = node.m_Record.m_SourceNode,
				}
			);
		}

		// Start at the old absolute rows, then correct any sibling order changed by intervening edits.
		const u32 rowCount = oldCount + reviveCount;
		std::vector<u32>& newRow = runtime.m_ScratchNewRows;
		newRow.assign(rowCount, scene::NO_ROW);
		u32 existing = 0;
		u32 revived = 0;

		for (u32 target = 0; target < rowCount; ++target)
		{
			const bool isRevivedNext = revived < reviveCount && (nodes[revived].m_Row <= target || existing == oldCount);
			const u32 source = isRevivedNext ? oldCount + revived++ : existing++;
			newRow[source] = target;
		}

		MoveColumnsToNewRows(scene, newRow, rowCount, rowCount);
		RestoreSiblingOrder(scene, nodes);
		runtime.m_IsStructureDirty = true;
		runtime.m_HasDirtyRows = true;
		CountTransformEdit(runtime);

		return true;
	}

	u32 SiblingIndexOf(scene::SceneTables& scene, scene::NodeHandle node)
	{
		FlushStructure(scene);
		const u32 nodeRow = RowOfNoFlush(scene.m_Runtime, node);

		if (nodeRow == scene::NO_ROW)
		{
			return scene::NO_ROW;
		}

		const auto first = scene.m_Parents.begin();

		return static_cast<u32>(std::count(first, first + nodeRow, scene.m_Parents[nodeRow]));
	}

	void SetSiblingIndex(scene::SceneTables& scene, scene::NodeHandle node, u32 siblingIndex)
	{
		FlushStructure(scene);
		scene::SceneRuntime& runtime = scene.m_Runtime;
		const u32 nodeRow = RowOfNoFlush(runtime, node);

		if (nodeRow == scene::NO_ROW)
		{
			return;
		}

		const u32 rowCount = static_cast<u32>(scene.m_Parents.size());
		std::vector<u32> siblingRows;

		for (u32 row = 0; row < rowCount; ++row)
		{
			if (scene.m_Parents[row] == scene.m_Parents[nodeRow])
			{
				siblingRows.push_back(row);
			}
		}

		std::vector<u32> order = siblingRows;
		std::erase(order, nodeRow);
		order.insert(order.begin() + std::min<size_t>(siblingIndex, order.size()), nodeRow);

		if (order == siblingRows)
		{
			return;
		}

		// Siblings share a depth, so exchanging their rows keeps the level order.
		std::vector<u32>& newRow = runtime.m_ScratchNewRows;
		newRow.resize(rowCount);
		std::iota(newRow.begin(), newRow.end(), 0u);

		for (size_t index = 0; index < order.size(); ++index)
		{
			newRow[order[index]] = siblingRows[index];
		}

		MoveColumnsToNewRows(scene, newRow, rowCount, rowCount);
		CountTransformEdit(runtime);
		++runtime.m_StructureVersion;
	}

	void FlushStructure(scene::SceneTables& scene)
	{
		scene::SceneRuntime& runtime = scene.m_Runtime;

		if (!runtime.m_IsStructureDirty)
		{
			return;
		}

		const u32 rowCount = static_cast<u32>(scene.m_Parents.size());

		// 1. Depth of every row and "dead because an ancestor is dead".
		ResolveDepths(scene, rowCount);

		// 2. Stable counting sort by depth over the surviving rows.
		u32 aliveCount = 0;
		BuildLevelStarts(runtime, rowCount, aliveCount);
		const bool isIdentity = AssignNewRows(runtime, rowCount, aliveCount);

		// 3. Move every column to its new row (skipped when nothing moved).
		if (!isIdentity)
		{
			MoveColumnsToNewRows(scene, runtime.m_ScratchNewRows, rowCount, aliveCount);
		}

		// 4. Level table: already built above; an empty scene keeps one entry.
		runtime.m_LevelStarts.resize(aliveCount == 0 ? 1 : runtime.m_LevelStarts.size());
		runtime.m_DeadCount = 0;
		runtime.m_IsStructureDirty = false;
		CountTransformEdit(runtime);
		++runtime.m_StructureVersion;
	}

	void ClearScene(scene::SceneTables& scene)
	{
		scene.m_ModelName.clear();
		scene.m_ModelShapeHash = 0;
		scene.m_Names.clear();
		scene.m_Parents.clear();
		scene.m_Locals.clear();
		scene.m_IsVisible.clear();
		scene.m_ModelInstances.clear();
		scene.m_SourceNodes.clear();
		scene::SceneRuntime& runtime = scene.m_Runtime;
		const u64 version = runtime.m_Version + 1;

		// Keep the generations so handles from before the clear stay stale.
		for (u32 slot = 0; slot < runtime.m_SlotRows.size(); ++slot)
		{
			if (runtime.m_SlotRows[slot] != scene::NO_ROW)
			{
				FreeSlot(runtime, slot);
			}
		}

		ResetRuntimeColumns(runtime, 0);
		runtime.m_Slots.clear();
		runtime.m_LevelStarts.clear();
		runtime.m_IsStructureDirty = false;
		runtime.m_HasDirtyRows = false;
		runtime.m_HasChangedRows = false;
		runtime.m_DeadCount = 0;
		runtime.m_Version = version;
		++runtime.m_TransformVersion;
		++runtime.m_StructureVersion;
	}

	void ReserveNodes(scene::SceneTables& scene, u32 rowCapacity)
	{
		scene::SceneRuntime& runtime = scene.m_Runtime;
		scene.m_Names.reserve(rowCapacity);
		scene.m_Parents.reserve(rowCapacity);
		scene.m_Locals.reserve(rowCapacity);
		scene.m_IsVisible.reserve(rowCapacity);
		scene.m_ModelInstances.reserve(rowCapacity);
		scene.m_SourceNodes.reserve(rowCapacity);
		runtime.m_Worlds.reserve(rowCapacity);
		runtime.m_Slots.reserve(rowCapacity);
		runtime.m_Depths.reserve(rowCapacity);
		runtime.m_LocalDirty.reserve(rowCapacity);
		runtime.m_WorldChanged.reserve(rowCapacity);
		runtime.m_IsShown.reserve(rowCapacity);
		runtime.m_IsSelected.reserve(rowCapacity);
		runtime.m_IsDead.reserve(rowCapacity);
		runtime.m_SlotRows.reserve(rowCapacity);
		runtime.m_SlotGenerations.reserve(rowCapacity);
	}

	bool IsAlive(const scene::SceneTables& scene, scene::NodeHandle node)
	{
		return IsSlotAlive(scene.m_Runtime, node);
	}

	u32 NodeCount(scene::SceneTables& scene)
	{
		FlushStructure(scene);

		return static_cast<u32>(scene.m_Parents.size());
	}

	u32 LevelCount(scene::SceneTables& scene)
	{
		FlushStructure(scene);

		return scene.m_Runtime.m_LevelStarts.empty()
			? 0
			: static_cast<u32>(scene.m_Runtime.m_LevelStarts.size() - 1);
	}

	u32 RowOf(scene::SceneTables& scene, scene::NodeHandle node)
	{
		FlushStructure(scene);

		return RowOfNoFlush(scene.m_Runtime, node);
	}

	scene::NodeHandle HandleAt(const scene::SceneTables& scene, u32 row)
	{
		const scene::SceneRuntime& runtime = scene.m_Runtime;

		if (row >= runtime.m_Slots.size())
		{
			return {};
		}

		const u32 slot = runtime.m_Slots[row];

		return { .m_Index = slot, .m_Generation = runtime.m_SlotGenerations[slot] };
	}

	scene::NodeHandle ParentOf(scene::SceneTables& scene, scene::NodeHandle node)
	{
		const u32 row = RowOf(scene, node);

		const bool isRoot = row == scene::NO_ROW || scene.m_Parents[row] == scene::NO_ROW;

		return isRoot ? scene::NodeHandle{} : HandleAt(scene, scene.m_Parents[row]);
	}

	// ------------------------------------------------------------------------------------------------ edits
	bool FindNodeRecord(scene::SceneTables& scene, scene::NodeHandle node, NodeRecord& out)
	{
		const u32 row = RowOfNoFlush(scene.m_Runtime, node);

		if (row == scene::NO_ROW)
		{
			return false;
		}

		// Field by field, not through a temporary record: the name is copied into the memory `out` already has, so a
		// caller that reads every frame into one record (the outliner inspector) takes nothing from the heap.
		out.m_Name.assign(scene.m_Names[row]);
		out.m_Local = scene.m_Locals[row];
		out.m_IsVisible = scene.m_IsVisible[row] != 0;
		out.m_ModelInstance = scene.m_ModelInstances[row];
		out.m_SourceNode = scene.m_SourceNodes[row];

		return true;
	}

	bool SetNodeRecord(scene::SceneTables& scene, scene::NodeHandle node, const NodeRecord& record)
	{
		const u32 row = RowOfNoFlush(scene.m_Runtime, node);
		const bool isFinite = IsFiniteLocal(record.m_Local);

		if (row == scene::NO_ROW || !isFinite)
		{
			return false;
		}

		scene.m_Names[row] = record.m_Name;
		scene.m_Locals[row] = record.m_Local;
		scene.m_IsVisible[row] = record.m_IsVisible ? 1 : 0;
		scene.m_ModelInstances[row] = record.m_ModelInstance;
		scene.m_SourceNodes[row] = record.m_SourceNode;
		Touch(scene, row);

		return true;
	}

	bool SetName(scene::SceneTables& scene, scene::NodeHandle node, std::string name)
	{
		const u32 row = RowOfNoFlush(scene.m_Runtime, node);

		if (row == scene::NO_ROW)
		{
			return false;
		}

		scene.m_Names[row] = std::move(name);
		++scene.m_Runtime.m_Version;

		return true;
	}

	bool SetLocal(scene::SceneTables& scene, scene::NodeHandle node, const scene::LocalTransformComponent& local)
	{
		const u32 row = RowOfNoFlush(scene.m_Runtime, node);
		const bool isFinite = IsFiniteLocal(local);

		if (row == scene::NO_ROW || !isFinite)
		{
			return false;
		}

		scene.m_Locals[row] = local;
		Touch(scene, row);

		return true;
	}

	bool SetVisible(scene::SceneTables& scene, scene::NodeHandle node, bool isVisible)
	{
		const u32 row = RowOfNoFlush(scene.m_Runtime, node);

		if (row == scene::NO_ROW)
		{
			return false;
		}

		scene.m_IsVisible[row] = isVisible ? 1 : 0;
		Touch(scene, row);

		return true;
	}

	// ------------------------------------------------------------------------------------------------ selection
	void SetSelected(scene::SceneTables& scene, scene::NodeHandle node, bool isSelected)
	{
		const u32 row = RowOfNoFlush(scene.m_Runtime, node);

		if (row != scene::NO_ROW)
		{
			scene.m_Runtime.m_IsSelected[row] = isSelected ? 1 : 0;
			++scene.m_Runtime.m_Version;
		}
	}

	void ClearSelection(scene::SceneTables& scene)
	{
		std::fill(scene.m_Runtime.m_IsSelected.begin(), scene.m_Runtime.m_IsSelected.end(), u8{ 0 });

		++scene.m_Runtime.m_Version;
	}

	bool IsSelected(const scene::SceneTables& scene, scene::NodeHandle node)
	{
		const u32 row = RowOfNoFlush(scene.m_Runtime, node);

		return row != scene::NO_ROW && scene.m_Runtime.m_IsSelected[row] != 0;
	}

	void CollectSelection(scene::SceneTables& scene, std::vector<scene::NodeHandle>& out)
	{
		FlushStructure(scene);
		out.clear();

		for (u32 row = 0; row < scene.m_Runtime.m_IsSelected.size(); ++row)
		{
			if (scene.m_Runtime.m_IsSelected[row])
			{
				out.push_back(HandleAt(scene, row));
			}
		}
	}

	u32 SelectionCount(const scene::SceneTables& scene)
	{
		u32 count = 0;

		for (u8 flag : scene.m_Runtime.m_IsSelected)
		{
			count += flag != 0 ? 1 : 0;
		}

		return count;
	}

	// ------------------------------------------------------------------------------------------------ transforms
	void UpdateTransforms(scene::SceneTables& scene, jobs::JobSystem& jobs)
	{
		if (!BeginPropagation(scene))
		{
			return;
		}

		const PropagateColumns columns = MakePropagateColumns(scene);
		const std::vector<u32>& starts = scene.m_Runtime.m_LevelStarts;

		for (size_t level = 0; level + 1 < starts.size(); ++level)
		{
			const u32 first = starts[level];
			const u32 count = starts[level + 1] - first;

			if (count < PARALLEL_LEVEL_MIN_ROWS)
			{
				PropagateRows(columns, first, first + count);
				continue;
			}

			jobs::ParallelFor
			(
				jobs,
				"scene.propagate",
				count,
				PROPAGATE_ROWS_PER_JOB,
				[&columns, first](u32 begin, u32 end, u32)
				{
					PropagateRows(columns, first + begin, first + end);
				}
			);
		}

		EndPropagation(scene);
	}

	void UpdateTransformsSerial(scene::SceneTables& scene)
	{
		if (!BeginPropagation(scene))
		{
			return;
		}

		const PropagateColumns columns = MakePropagateColumns(scene);
		// level order: one pass over all rows is in order
		PropagateRows(columns, 0, static_cast<u32>(scene.m_Parents.size()));
		EndPropagation(scene);
	}

	void MarkAllDirty(scene::SceneTables& scene)
	{
		std::fill(scene.m_Runtime.m_LocalDirty.begin(), scene.m_Runtime.m_LocalDirty.end(), u8{ 1 });

		scene.m_Runtime.m_HasDirtyRows = true;
		CountTransformEdit(scene.m_Runtime);
	}

	const core::Affine& WorldOf(scene::SceneTables& scene, scene::NodeHandle node)
	{
		const u32 row = RowOf(scene, node);

		return row == scene::NO_ROW ? IDENTITY_AFFINE : scene.m_Runtime.m_Worlds[row];
	}

	// ------------------------------------------------------------------------------------------------ checks
	// True when the five saved columns all have one entry per row.
	bool AreSavedColumnsSized(const scene::SceneTables& scene, size_t rows)
	{
		const size_t nameCount = scene.m_Names.size();
		const size_t localCount = scene.m_Locals.size();
		const size_t visibleCount = scene.m_IsVisible.size();
		const size_t instanceCount = scene.m_ModelInstances.size();
		const size_t sourceCount = scene.m_SourceNodes.size();

		return nameCount == rows && localCount == rows && visibleCount == rows && instanceCount == rows &&
			sourceCount == rows;
	}

	// True when the five runtime columns that CheckInvariants compares all have one entry per row.
	bool AreRuntimeColumnsSized(const scene::SceneRuntime& runtime, size_t rows)
	{
		const size_t worldCount = runtime.m_Worlds.size();
		const size_t slotCount = runtime.m_Slots.size();
		const size_t depthCount = runtime.m_Depths.size();
		const size_t dirtyCount = runtime.m_LocalDirty.size();
		const size_t selectedCount = runtime.m_IsSelected.size();

		return worldCount == rows && slotCount == rows && depthCount == rows && dirtyCount == rows && selectedCount == rows;
	}

	// The first row of the level whose depth is not the level, or scene::NO_ROW when every row fits.
	u32 FindRowOutsideLevel(const scene::SceneRuntime& runtime, size_t level)
	{
		for (u32 row = runtime.m_LevelStarts[level]; row < runtime.m_LevelStarts[level + 1]; ++row)
		{
			if (runtime.m_Depths[row] != level)
			{
				return row;
			}
		}

		return scene::NO_ROW;
	}

	// Walks up from `up` and collects the rows into `chain` until it reaches a root or a measured row (left in `up`).
	// False when the chain is longer than MAX_HIERARCHY_DEPTH.
	bool CollectUnmeasuredChain(
		const scene::SceneTables& scene,
		const std::vector<u32>& chainLengths,
		std::vector<u32>& chain,
		u32& up
	)
	{
		chain.clear();

		while (up != scene::NO_ROW && chainLengths[up] == 0)
		{
			// A cycle never reaches a root or a measured row, so it ends here too.
			if (chain.size() >= MAX_HIERARCHY_DEPTH)
			{
				return false;
			}

			chain.push_back(up);
			up = scene.m_Parents[up];
		}

		return true;
	}

	SceneCheck CheckInvariants(const scene::SceneTables& scene)
	{
		const scene::SceneRuntime& runtime = scene.m_Runtime;
		const size_t rows = scene.m_Parents.size();
		auto fail = [](const char* message, u32 row)
		{
			return SceneCheck{ .m_IsValid = false,
				.m_Message =
				std::string(message) + " (row " + std::to_string(row) + ")" };
		};

		if (runtime.m_IsStructureDirty)
		{
			return fail("structure not flushed", 0);
		}

		const bool areSavedColumnsSized = AreSavedColumnsSized(scene, rows);
		const bool areRuntimeColumnsSized = AreRuntimeColumnsSized(runtime, rows);

		if (!areSavedColumnsSized || !areRuntimeColumnsSized)
		{
			return fail("column sizes differ", 0);
		}

		if (rows == 0)
		{
			return runtime.m_LevelStarts.size() <= 1 ? SceneCheck{} : fail("level table is not empty", 0);
		}

		u32 previousDepth = 0;

		for (u32 row = 0; row < rows; ++row)
		{
			const u32 parent = scene.m_Parents[row];
			const u32 depth = runtime.m_Depths[row];

			if (parent == scene::NO_ROW ? depth != 0
				: (parent >= row || depth != runtime.m_Depths[parent] + 1))
			{
				const bool isParentNotBefore = parent != scene::NO_ROW && parent >= row;
				const char* const message =
					isParentNotBefore ? "parent row is not before the child" : "depth does not follow the parent";

				return fail(message, row);
			}

			if (depth < previousDepth || depth >= MAX_HIERARCHY_DEPTH)
			{
				return fail("rows are not in level order", row);
			}

			previousDepth = depth;
			const u32 slot = runtime.m_Slots[row];
			const size_t slotRowCount = runtime.m_SlotRows.size();

			if (slot >= slotRowCount || runtime.m_SlotRows[slot] != row)
			{
				return fail("slot does not map back to its row", row);
			}
		}

		const size_t levels = runtime.m_Depths[rows - 1] + 1;

		const size_t levelStartCount = runtime.m_LevelStarts.size();

		if (levelStartCount != levels + 1)
		{
			return fail("level table does not match the rows", 0);
		}

		const u32 lastLevelStart = runtime.m_LevelStarts.back();

		if (lastLevelStart != rows)
		{
			return fail("level table does not match the rows", 0);
		}

		for (size_t level = 0; level < levels; ++level)
		{
			const u32 misplacedRow = FindRowOutsideLevel(runtime, level);

			if (misplacedRow != scene::NO_ROW)
			{
				return fail("row is outside its level range", misplacedRow);
			}
		}

		return {};
	}

	SceneCheck CheckSavedColumns(const scene::SceneTables& scene)
	{
		const size_t rows = scene.m_Parents.size();

		if (scene.m_FileVersion != SCENE_FILE_VERSION)
		{
			return { .m_IsValid = false,
				.m_Message =
				"unsupported scene file version " + std::to_string(scene.m_FileVersion) };
		}

		const bool areColumnsSized = AreSavedColumnsSized(scene, rows);

		if (!areColumnsSized)
		{
			return { .m_IsValid = false, .m_Message = "the columns have different lengths" };
		}

		for (u32 row = 0; row < rows; ++row)
		{
			const u32 parent = scene.m_Parents[row];

			if (parent != scene::NO_ROW && (parent >= rows || parent == row))
			{
				return { .m_IsValid = false,
					.m_Message = "row " + std::to_string(row) + " has an invalid parent" };
			}

			// A zero rotation passes: it can be edited and saved, and the load turns it into the identity (RepairRotation).
			if (!IsFiniteLocal(scene.m_Locals[row]))
			{
				return
				{
					.m_IsValid = false,
					.m_Message = "row " + std::to_string(row) + " has a transform that is not finite",
				};
			}
		}

		// Each row's chain is walked once: rows above an already measured row reuse its length. Walking up from every row on
		// its own would cost rows times depth. 0 = not measured yet; a root has length 1.
		const char* const BAD_CHAIN = "the parent column has a cycle or is deeper than MAX_HIERARCHY_DEPTH";
		std::vector<u32> chainLengths(rows, 0);
		std::vector<u32> chain;

		for (u32 row = 0; row < rows; ++row)
		{
			u32 up = row;
			const bool isChainShallow = CollectUnmeasuredChain(scene, chainLengths, chain, up);

			if (!isChainShallow)
			{
				return { .m_IsValid = false, .m_Message = BAD_CHAIN };
			}

			u32 length = up == scene::NO_ROW ? 0 : chainLengths[up];

			if (chain.size() + length > MAX_HIERARCHY_DEPTH)
			{
				return { .m_IsValid = false, .m_Message = BAD_CHAIN };
			}

			for (size_t i = chain.size(); i-- > 0;)
			{
				chainLengths[chain[i]] = ++length;
			}
		}

		return {};
	}

	SceneCheck RebuildRuntime(scene::SceneTables& scene)
	{
		scene::SceneRuntime& runtime = scene.m_Runtime;
		const SceneCheck saved = CheckSavedColumns(scene);

		if (!saved.m_IsValid)
		{
			return saved;
		}

		const u32 rowCount = static_cast<u32>(scene.m_Parents.size());
		ResetRuntimeColumns(runtime, rowCount);
		// Slots 0..rowCount-1 map to the rows; older generations are kept so handles from before stay stale.
		const u32 slotCount = std::max(rowCount, static_cast<u32>(runtime.m_SlotGenerations.size()));

		runtime.m_SlotGenerations.resize(slotCount, 1);
		runtime.m_SlotRows.assign(slotCount, scene::NO_ROW);
		runtime.m_Slots.resize(rowCount);
		runtime.m_FreeSlots.clear();

		for (u32 slot = slotCount; slot-- > rowCount;)
		{
			runtime.m_FreeSlots.push_back(slot);
		}

		for (u32 row = 0; row < rowCount; ++row)
		{
			runtime.m_Slots[row] = row;
			runtime.m_SlotRows[row] = row;
		}

		runtime.m_DeadCount = 0;
		runtime.m_IsStructureDirty = true;
		runtime.m_HasDirtyRows = true;
		runtime.m_HasChangedRows = false;
		CountTransformEdit(runtime);
		FlushStructure(scene);

		return CheckInvariants(scene);
	}

	u64 SceneChecksum(scene::SceneTables& scene)
	{
		FlushStructure(scene);
		u64 hash = 0;
		auto mix = [&hash](const void* data, size_t size)
		{
			hash = core::HashBytes64(data, size, hash);
		};

		for (u32 row = 0; row < scene.m_Parents.size(); ++row)
		{
			mix(scene.m_Names[row].data(), scene.m_Names[row].size());
			mix(&scene.m_Parents[row], sizeof(u32));
			mix(scene.m_Runtime.m_Worlds[row].m_Values, sizeof(core::Affine));
		}

		return hash;
	}
} // namespace scene
