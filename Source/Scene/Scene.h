// Source/Scene/Scene.h
// The editor scene as data tables (DOD): a struct of arrays with one row per node, generational handles for the editor.
//
// Tables:
//   - Rows are kept in level order: every parent row is before its children, rows of one depth are contiguous.
//   - World transforms are propagated level by level as a job.
//   - The saved columns are reflected so the inspector and the JSON file work through Source/Reflect.
//
// Usage:
//   scene::SceneTables scene;
//   scene::NodeHandle root = scene::CreateNode(scene, { .m_Name = "root" });
//   scene::NodeHandle child = scene::CreateNode(scene, { .m_Parent = root, .m_Name = "child", .m_Local = { .m_Position = { 1, 0, 0 } } });
//   scene::SetParent(scene, child, scene::NodeHandle{});                  // OK, STALE_HANDLE, SELF_PARENT, CYCLE, TOO_DEEP
//   scene::UpdateTransforms(scene, jobSystem);                             // ParallelFor per hierarchy level
//   const core::Affine& world = scene::WorldOf(scene, child);
//
// When rows move:
//   - Rows move only inside FlushStructure (Update and every row reader call it).
//   - CreateNode appends, SetParent edits the parent column, DestroyNode marks the subtree.
//   - The next flush counting-sorts the rows by depth.
//   - ReviveNodes and SetSiblingIndex (undo) place rows themselves.
//   - Handles stay valid across a flush, row numbers do not.
//
// Renderer:
//   - The supported renderer link is ModelScene.h ExportInstanceWorlds.
//   - The editor compares m_TransformVersion before exporting.

#pragma once

#include <span>
#include <string>
#include <vector>

#include "Transform.h"

#include "Core/BasicTypes.h"
#include "Core/HandlePool.h"
#include "Core/Math.h"
#include "Reflect/MetaTags.h"

namespace jobs
{
	struct JobSystem;
}

namespace scene
{
	// ------------------------------------------------------------------------------------------------ named values
	inline constexpr u32 NO_ROW = 0xffffffffu; // no parent, no row
	inline constexpr u32 NO_LINK = 0xffffffffu; // no model instance, no source node
	// deepest level + 1; one ParallelFor per level, so a deeper tree would only add serial work
	inline constexpr u32 MAX_HIERARCHY_DEPTH = 4096;
	inline constexpr u32 PROPAGATE_ROWS_PER_JOB = 2048; // rows per ParallelFor chunk of propagation
	// a level with fewer rows runs on the calling thread
	inline constexpr u32 PARALLEL_LEVEL_MIN_ROWS = 4096;
	inline constexpr u32 SCENE_FILE_VERSION = 1;

	struct NodeTag
	{};

	using NodeHandle = core::Handle<NodeTag>; // 32-bit slot + 32-bit generation; null = default

	enum class SceneResult : u8
	{
		OK,
		STALE_HANDLE, // a handle is null or its node was destroyed
		SELF_PARENT, // SetParent(a, a)
		CYCLE, // the new parent is inside the child's own subtree
		TOO_DEEP, // the result would be MAX_HIERARCHY_DEPTH levels or deeper
	};

	// ------------------------------------------------------------------------------------------------ node view
	// One node as a row view (what the inspector draws and undo stores). The tables below are the storage; this is a copy.
	META_STRUCT(inspect)

	struct NodeRecord
	{
		META_PROPERTY(tooltip = "Name of the node; rename it in the Outliner tree with F2 or a double-click")
		std::string m_Name;

		META_PROPERTY(tooltip = "Transform relative to the parent: scale first, then rotation, then translation")
		LocalTransformComponent m_Local;

		META_PROPERTY(tooltip = "Show this node; switching it off also hides everything under it")
		bool m_IsVisible = true;

		META_PROPERTY(tooltip = "Index of the model instance this node draws, 4294967295 for none")
		u32 m_ModelInstance = NO_LINK;

		META_PROPERTY(tooltip = "Index of the glTF node this node was imported from, 4294967295 for none")
		u32 m_SourceNode = NO_LINK;
	};

	// ------------------------------------------------------------------------------------------------ tables
	// Everything the scene recomputes or the editor holds only while it runs. Not reflected, not saved.
	struct SceneRuntime
	{
		std::vector<core::Affine> m_Worlds; // object to world, written by propagation
		std::vector<u32> m_Slots; // row -> handle slot
		std::vector<u32> m_Depths; // 0 for roots
		std::vector<u8> m_LocalDirty; // 1 = recompute this row's world matrix
		// 1 = the world matrix or visibility changed in the last propagation
		std::vector<u8> m_WorldChanged;
		std::vector<u8> m_IsShown; // own visibility and every ancestor's
		std::vector<u8> m_IsSelected;
		std::vector<u8> m_IsDead; // destroyed, removed at the next flush
		// level L = rows [m_LevelStarts[L], m_LevelStarts[L + 1]); one extra entry at the end
		std::vector<u32> m_LevelStarts;
		std::vector<u32> m_SlotRows; // handle slot -> row, NO_ROW for a free slot
		std::vector<u32> m_SlotGenerations;
		std::vector<u32> m_FreeSlots;
		// Scratch of FlushStructure and SetParent: one output buffer per column element type, so a flush moves every column
		// without allocating once the buffers have grown. Their content is meaningless between calls; the capacity is kept.
		// m_ScratchRows also holds the walk-up chain and the per-level cursors of a flush before it holds column data.
		std::vector<std::string> m_ScratchNames;
		std::vector<LocalTransformComponent> m_ScratchLocals;
		std::vector<core::Affine> m_ScratchWorlds;
		std::vector<u32> m_ScratchRows;
		std::vector<u8> m_ScratchBytes;
		// Old row -> new row of the flush in progress; it must outlive the column moves, so it cannot share m_ScratchRows.
		std::vector<u32> m_ScratchNewRows;
		bool m_IsStructureDirty = false;
		bool m_HasDirtyRows = false;
		bool m_HasChangedRows = false; // some m_WorldChanged byte is 1
		u32 m_DeadCount = 0;
		u64 m_Version = 0; // bumped by every edit: panels compare it to know when to refresh
		// Bumped by the edits that can change world matrices, visibility, the rows or their model links (what
		// ExportInstanceWorlds returns), so not by a selection or a rename: the renderer link compares this one.
		u64 m_TransformVersion = 0;
		u64 m_StructureVersion = 0;
	};

	// The scene. The reflected columns are the file format (one entry per row, parent as the row number of the parent); rows are in
	// level order, so a loaded file needs no sorting and a parent is always before its children.
	META_STRUCT()

	struct SceneTables
	{
		u32 m_FileVersion = SCENE_FILE_VERSION;
		// reflect::LayoutHashOf(scene::LocalTransformComponent) of the build that wrote the file (SceneToJSON); 0 in files
		// that carry no hash. SceneFromJSON compares it with its own and reports a change (SceneCheck::m_Message).
		u64 m_LocalsLayoutHash = 0;
		// The model whose parts m_ModelInstances and m_SourceNodes count: a name for people, "" when it is not known.
		std::string m_ModelName;
		// A hash of what the rows count by number (the nodes and instances of that model), 0 when it is not known.
		u64 m_ModelShapeHash = 0;
		std::vector<std::string> m_Names;
		std::vector<u32> m_Parents; // row of the parent, NO_ROW for a root
		std::vector<LocalTransformComponent> m_Locals;
		std::vector<u8> m_IsVisible;
		// index into render::ModelAsset::m_Instances, NO_LINK for none
		std::vector<u32> m_ModelInstances;
		// index into render::ModelAsset::m_Nodes (the glTF node), NO_LINK for none
		std::vector<u32> m_SourceNodes;

		META_PROPERTY(skip)
		SceneRuntime m_Runtime;
	};

	struct NodeDesc
	{
		NodeHandle m_Parent = {};
		std::string m_Name = {};
		LocalTransformComponent m_Local = {};
		bool m_IsVisible = true;
		u32 m_ModelInstance = NO_LINK;
		u32 m_SourceNode = NO_LINK;
	};

	// A node with its handle, row and sibling index, so undo can restore its identity and sibling order.
	struct NodeSnapshot
	{
		NodeHandle m_Handle = {};
		NodeHandle m_Parent = {};
		u32 m_Row = NO_ROW;
		u32 m_SiblingIndex = NO_ROW;
		NodeRecord m_Record = {};
	};

	// ------------------------------------------------------------------------------------------------ structure
	// Returns a null handle when the parent is stale or the tree would get deeper than MAX_HIERARCHY_DEPTH.
	NodeHandle CreateNode(SceneTables& scene, const NodeDesc& desc);

	// Reparents `child` under `parent` (a null parent makes it a root), keeping its local transform.
	SceneResult SetParent(SceneTables& scene, NodeHandle child, NodeHandle parent);

	// The node and its whole subtree go; their handles are stale at once, the rows go at the next flush.
	void DestroyNode(SceneTables& scene, NodeHandle node);

	// DestroyNode for each of `nodes` in turn (stale, repeated and nested ones allowed), with the same order of freed
	// handle slots, but with one flush and one pass over the rows instead of one per node.
	void DestroyNodes(SceneTables& scene, std::span<const NodeHandle> nodes);

	// Replaces `out` with `roots` and everything under them, in row order (parents first). Stale handles are ignored.
	void SnapshotSubtrees(SceneTables& scene, std::span<const NodeHandle> roots, std::vector<NodeSnapshot>& out);

	// Brings destroyed nodes back with their old handles and sibling order, using their old rows where possible.
	// `nodes` is in row order. False, changing nothing, when a handle's slot is in use or a parent is missing.
	bool ReviveNodes(SceneTables& scene, std::span<const NodeSnapshot> nodes);

	// Removes dead rows, orders rows by depth, rebuilds the level table and the handle map. Cheap when nothing changed.
	void FlushStructure(SceneTables& scene);

	// Forgets all nodes and handles (the arrays keep their capacity).
	void ClearScene(SceneTables& scene);

	void ReserveNodes(SceneTables& scene, u32 rowCapacity);

	bool IsAlive(const SceneTables& scene, NodeHandle node);

	u32 NodeCount(SceneTables& scene); // live nodes (flushes)

	// Flushes pending structural changes before counting levels.
	u32 LevelCount(SceneTables& scene);

	// Row of a live node (flushes), NO_ROW for a stale handle. Valid until the next structural change.
	u32 RowOf(SceneTables& scene, NodeHandle node);

	// Handle of the node in `row` (the scene must be flushed).
	[[nodiscard]] NodeHandle HandleAt(const SceneTables& scene, u32 row);

	[[nodiscard]] NodeHandle ParentOf(SceneTables& scene, NodeHandle node); // null for a root or a stale handle

	// The position of `node` among the children of its parent (among the roots for a root), in row order (flushes).
	// NO_ROW for a stale handle.
	[[nodiscard]] u32 SiblingIndexOf(SceneTables& scene, NodeHandle node);

	// Moves `node` to `siblingIndex` among its siblings (an index past the end: last); no other node changes its order.
	// A stale handle changes nothing.
	void SetSiblingIndex(SceneTables& scene, NodeHandle node, u32 siblingIndex);

	// ------------------------------------------------------------------------------------------------ edits

	// Returns false for a stale handle, leaving `out` unchanged.
	bool FindNodeRecord(SceneTables& scene, NodeHandle node, NodeRecord& out);

	// Writes name, local transform and visibility (the model links too); marks the row dirty.
	bool SetNodeRecord(SceneTables& scene, NodeHandle node, const NodeRecord& record);

	// Returns false for a stale handle.
	bool SetName(SceneTables& scene, NodeHandle node, std::string name);

	// Returns false for a stale handle; a successful edit marks the row dirty.
	bool SetLocal(SceneTables& scene, NodeHandle node, const LocalTransformComponent& local);

	// Returns false for a stale handle; a successful edit marks the row dirty.
	bool SetVisible(SceneTables& scene, NodeHandle node, bool isVisible);

	// ------------------------------------------------------------------------------------------------ selection (editor)

	// Stale handles are ignored.
	void SetSelected(SceneTables& scene, NodeHandle node, bool isSelected);

	void ClearSelection(SceneTables& scene);

	bool IsSelected(const SceneTables& scene, NodeHandle node);

	// Flushes the scene and replaces `out`.
	void CollectSelection(SceneTables& scene, std::vector<NodeHandle>& out); // row order

	u32 SelectionCount(const SceneTables& scene);

	// ------------------------------------------------------------------------------------------------ transforms
	// Propagates local transforms to world matrices (and own-and-ancestors visibility). Level L is one ParallelFor over its rows
	// (levels with few rows run inline); a row is recomputed when it or its parent changed. Does nothing when no row is dirty.
	void UpdateTransforms(SceneTables& scene, jobs::JobSystem& jobs);

	// The same kernel on the calling thread, level by level.
	void UpdateTransformsSerial(SceneTables& scene);

	// Marks every row dirty (after a load, or to force a full recompute).
	void MarkAllDirty(SceneTables& scene);

	// World matrix of a live node; call UpdateTransforms first. Identity for a stale handle.
	const core::Affine& WorldOf(SceneTables& scene, NodeHandle node);

	// ------------------------------------------------------------------------------------------------ checks
	struct SceneCheck
	{
		bool m_IsValid = true;
		std::string m_Message; // the first problem found
	};

	// Hierarchy invariants: column sizes agree, every parent row is before its child, depths follow parents and are non-decreasing,
	// the level table matches, every slot maps to its row and back, no cycles. A loaded file must pass this.
	SceneCheck CheckInvariants(const SceneTables& scene);

	// Checks only the saved columns: version, equal lengths, parents in range, finite transforms, no cycle, depth limit. No
	// runtime state needed.
	SceneCheck CheckSavedColumns(const SceneTables& scene);

	// Rebuilds the runtime arrays from the saved columns (after ReadJSON): validates them, sorts if needed, allocates handles
	// (generations of earlier handles are kept, so they stay stale), marks every row dirty.
	SceneCheck RebuildRuntime(SceneTables& scene);

	// FNV-1a 64 over names, parents and world matrix bytes in row order: one number per scene state (tests, benchmark).
	u64 SceneChecksum(SceneTables& scene);
} // namespace scene
