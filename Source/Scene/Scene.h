// Source/Scene/Scene.h
// The editor scene as data tables (DOD): a struct of arrays with one row per node, generational handles for the editor, rows kept
// in level order (every parent row is before its children, rows of one depth are contiguous), world transforms propagated level
// by level as a job, and the saved columns reflected so the inspector and the JSON file work through Engine/Reflect.
//
// Usage:
//   scene::SceneTables scene;
//   scene::NodeHandle root = scene::CreateNode(scene, { .m_Name = "root" });
//   scene::NodeHandle child = scene::CreateNode(scene, { .m_Parent = root, .m_Name = "child", .m_Local = { .m_Position = { 1, 0, 0 } } });
//   scene::SetParent(scene, child, scene::NodeHandle{});                  // OK, STALE_HANDLE, SELF_PARENT, CYCLE, TOO_DEEP
//   scene::UpdateTransforms(scene, jobSystem);                             // ParallelFor per hierarchy level
//   const core::Affine& world = scene::WorldOf(scene, child);
//
// Two backends run the per-frame part (propagation of world matrices and visibility); the tables stay the document in both:
//   SceneBackend::DOD  the level-order kernel below (ParallelFor per level),
//   SceneBackend::ENTITIES  an Engine/Entities world mirrors the rows (Scene/Entity/EntityMirror.h) and its hierarchy pass propagates (any
//                      depth); a build without Engine/Entities (PRISMLAB_WITH_ENTITIES off) falls back to DOD.
// The default comes from the CMake option PRISMLAB_SCENE_BACKEND (dod or entities); SetSceneBackend switches one scene at run time.
//
// Rows move only inside FlushStructure (Update and every row reader call it): CreateNode appends, SetParent edits the parent
// column, DestroyNode marks the subtree; the next flush counting-sorts the rows by depth. Handles stay valid across a flush,
// row numbers do not.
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
	constexpr u32 NO_ROW = 0xffffffffu; // no parent, no row
	constexpr u32 NO_LINK = 0xffffffffu; // no model instance, no source node, no render row
	constexpr u32 MAX_HIERARCHY_DEPTH =
		4096; // deepest level + 1; one ParallelFor per level, so a deeper tree would only add serial work
	constexpr u32 PROPAGATE_ROWS_PER_JOB = 2048; // rows per ParallelFor chunk of propagation
	constexpr u32 PARALLEL_LEVEL_MIN_ROWS = 4096; // a level with fewer rows runs on the calling thread
	constexpr u32 SCENE_FILE_VERSION = 1;

	struct NodeTag
	{};

	enum class SceneBackend : u8
	{
		DOD, // the level-order kernel in Scene.cpp
		ENTITIES, // the Engine/Entities mirror (Scene/Entity/EntityMirror.h)
	};

#if defined(PRISMLAB_SCENE_BACKEND_ENTITIES)
	constexpr SceneBackend DEFAULT_SCENE_BACKEND = SceneBackend::ENTITIES;
#else
	constexpr SceneBackend DEFAULT_SCENE_BACKEND = SceneBackend::DOD;
#endif

	struct EntityMirror; // Scene/Entity/EntityMirror.h; only built with PRISMLAB_WITH_ENTITIES

	// Owns the entity store mirror of a scene. The mirror is a cache of the tables, so a copied scene starts without one and builds its own
	// on its first entity store update; a moved scene takes it along.
	struct EntityMirrorSlot
	{
		EntityMirror* m_Mirror = nullptr;

		EntityMirrorSlot() = default;
		EntityMirrorSlot(const EntityMirrorSlot& other);
		EntityMirrorSlot(EntityMirrorSlot&& other) noexcept;
		EntityMirrorSlot& operator=(const EntityMirrorSlot& other);
		EntityMirrorSlot& operator=(EntityMirrorSlot&& other) noexcept;
		~EntityMirrorSlot();
	};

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
		std::vector<u32> m_RenderRows; // row in the renderer's InstanceTable, NO_LINK before extraction
		std::vector<u32> m_RenderLinks; // model-instance link represented by each render row
		std::vector<u8> m_LocalDirty; // 1 = recompute this row's world matrix
		std::vector<u8> m_WorldChanged; // 1 = the world matrix or visibility changed in the last propagation
		std::vector<u8> m_IsShown; // own visibility and every ancestor's
		std::vector<u8> m_IsSelected;
		std::vector<u8> m_IsDead; // destroyed, removed at the next flush
		std::vector<u32>
			m_LevelStarts; // level L = rows [m_LevelStarts[L], m_LevelStarts[L + 1]); one extra entry at the end
		std::vector<u32> m_SlotRows; // handle slot -> row, NO_ROW for a free slot
		std::vector<u32> m_SlotGenerations;
		std::vector<u32> m_FreeSlots;
		std::vector<u32> m_RemovedRenderRows; // InstanceTable rows of destroyed nodes, released by the next extraction
		// Scratch of ExtractToInstances (ModelScene.cpp): the moved InstanceTable rows and their matrices, in step, for one
		// render::SetTransforms call. Empty between calls; the capacity is kept.
		std::vector<u32> m_MovedRenderRows;
		std::vector<core::Affine> m_MovedWorlds;
		bool m_IsStructureDirty = false;
		bool m_HasDirtyRows = false;
		bool m_HasChangedRows = false; // some m_WorldChanged byte is 1
		u32 m_DeadCount = 0;
		u64 m_Version = 0; // bumped by every edit: panels compare it to know when to refresh
		// Bumped by the edits that can change world matrices, visibility, the rows or their model links (what
		// ExportInstanceWorlds returns), so not by a selection or a rename: the renderer link compares this one.
		u64 m_TransformVersion = 0;
		u64 m_StructureVersion =
			0; // bumped when rows were added, removed or reordered (the entity store mirror rebuilds on a change)
		SceneBackend m_Backend = DEFAULT_SCENE_BACKEND;
		u32 m_EntityFallbackCount =
			0; // entity store propagations that ran on the DOD kernel instead (too deep, or no Engine/Entities in the build)
		EntityMirrorSlot m_EntityMirror;
	};

	// The scene. The reflected columns are the file format (one entry per row, parent as the row number of the parent); rows are in
	// level order, so a loaded file needs no sorting and a parent is always before its children.
	META_STRUCT()
	struct SceneTables
	{
		u32 m_FileVersion = SCENE_FILE_VERSION;
		// reflect::LayoutHashOf(scene::LocalTransformComponent) of the build that wrote the file (SceneToJson); 0 in files
		// written before the hash existed. SceneFromJson compares it with its own and reports a change (SceneCheck::m_Message).
		u64 m_LocalsLayoutHash = 0;
		std::vector<std::string> m_Names;
		std::vector<u32> m_Parents; // row of the parent, NO_ROW for a root
		std::vector<LocalTransformComponent> m_Locals;
		std::vector<u8> m_IsVisible;
		std::vector<u32> m_ModelInstances; // index into render::ModelAsset::m_Instances, NO_LINK for none
		std::vector<u32> m_SourceNodes; // index into render::ModelAsset::m_Nodes (the glTF node), NO_LINK for none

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

	// ------------------------------------------------------------------------------------------------ structure
	// Returns a null handle when the parent is stale or the tree would get deeper than MAX_HIERARCHY_DEPTH.
	NodeHandle CreateNode(SceneTables& scene, const NodeDesc& desc);
	// Reparents `child` under `parent` (a null parent makes it a root), keeping its local transform.
	SceneResult SetParent(SceneTables& scene, NodeHandle child, NodeHandle parent);
	// The node and its whole subtree go; their handles are stale at once, the rows go at the next flush.
	void DestroyNode(SceneTables& scene, NodeHandle node);
	// DestroyNode for each of `nodes` in turn (stale, repeated and nested ones allowed), with the same order of freed
	// handle slots and render rows, but with one flush and one pass over the rows instead of one per node.
	void DestroyNodes(SceneTables& scene, std::span<const NodeHandle> nodes);
	// Removes dead rows, orders rows by depth, rebuilds the level table and the handle map. Cheap when nothing changed.
	void FlushStructure(SceneTables& scene);
	// Forgets all nodes and handles (the arrays keep their capacity).
	void ClearScene(SceneTables& scene);
	void ReserveNodes(SceneTables& scene, u32 rowCapacity);

	bool IsAlive(const SceneTables& scene, NodeHandle node);
	u32 NodeCount(SceneTables& scene); // live nodes (flushes)
	u32 LevelCount(SceneTables& scene);
	// Row of a live node (flushes), NO_ROW for a stale handle. Valid until the next structural change.
	u32 RowOf(SceneTables& scene, NodeHandle node);
	// Handle of the node in `row` (the scene must be flushed).
	NodeHandle HandleAt(const SceneTables& scene, u32 row);
	NodeHandle ParentOf(SceneTables& scene, NodeHandle node); // null for a root or a stale handle

	// ------------------------------------------------------------------------------------------------ edits
	bool GetNodeRecord(SceneTables& scene, NodeHandle node, NodeRecord& out);
	// Writes name, local transform and visibility (the model links too); marks the row dirty.
	bool SetNodeRecord(SceneTables& scene, NodeHandle node, const NodeRecord& record);
	bool SetName(SceneTables& scene, NodeHandle node, std::string name);
	bool SetLocal(SceneTables& scene, NodeHandle node, const LocalTransformComponent& local);
	bool SetVisible(SceneTables& scene, NodeHandle node, bool isVisible);

	// ------------------------------------------------------------------------------------------------ selection (editor)
	void SetSelected(SceneTables& scene, NodeHandle node, bool isSelected);
	void ClearSelection(SceneTables& scene);
	bool IsSelected(const SceneTables& scene, NodeHandle node);
	void CollectSelection(SceneTables& scene, std::vector<NodeHandle>& out); // row order
	u32 SelectionCount(const SceneTables& scene);

	// ------------------------------------------------------------------------------------------------ transforms
	// Propagates local transforms to world matrices (and own-and-ancestors visibility). Level L is one ParallelFor over its rows
	// (levels with few rows run inline); a row is recomputed when it or its parent changed. Does nothing when no row is dirty.
	void UpdateTransforms(SceneTables& scene, jobs::JobSystem& jobs);
	// The same kernel on the calling thread, level by level (the entity store backend runs its schedule in inline mode).
	void UpdateTransformsSerial(SceneTables& scene);
	// Picks the backend of the next propagation. Switching drops nothing: the tables are the data, the entity store mirror is rebuilt.
	void SetSceneBackend(SceneTables& scene, SceneBackend backend);
	// "dod" / "entities" (command lines: --scene-backend=entities); false for anything else.
	bool ParseSceneBackend(const char* text, SceneBackend& out);
	const char* SceneBackendName(SceneBackend backend);
	// True when this build has the entity store backend (PRISMLAB_WITH_ENTITIES).
	bool IsEntityBackendAvailable();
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
	// Checks only the saved columns: version, equal lengths, parents in range, finite rotations, no cycle, depth limit. No
	// runtime state needed.
	SceneCheck CheckSavedColumns(const SceneTables& scene);
	// Rebuilds the runtime arrays from the saved columns (after ReadJson): validates them, sorts if needed, allocates handles
	// (generations of earlier handles are kept, so they stay stale), marks every row dirty.
	SceneCheck RebuildRuntime(SceneTables& scene);

	// FNV-1a 64 over names, parents and world matrix bytes in row order: one number per scene state (tests, benchmark).
	u64 SceneChecksum(SceneTables& scene);
} // namespace scene
