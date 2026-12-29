// Source/Scene/SceneHistory.h
// Undo / redo for scene edits on the undo tree (Source/Undo).
//
// How it works:
//   - The history is an undo::UndoHistory.
//   - The scene is one change domain (SCENE_CHANGES) bound to the SceneTables for each call.
//   - Undoing and then editing keeps the old branch, as in every other document (Docs/Learn/05-UndoTree.md).
//
// Undoable:
//   - Rename (string payload), reparent (the new parent's handle), local transform and visibility (byte patches).
//   - Adding and deleting nodes (EditCreateNode, EditDestroyNodes: a deleted node comes back with its old handle and row).
//
// Limits:
//   - Load, clear and the unrecorded CreateNode / DestroyNode invalidate what older changes name.
//   - Clear the history there (ClearHistory).
//
// Usage:
//   scene::SceneHistory history;
//   scene::BeginHistoryGroup(history);                       // optional: several edits undone as one step
//   scene::EditReparent(scene, history, node, newParent);    // returns the SceneResult, records only when it changed something
//   scene::EditRename(scene, history, node, "Wheel");
//   scene::EndHistoryGroup(scene, history);
//   scene::UndoEdit(scene, history);   scene::RedoEdit(scene, history);
//   // the tree itself (step rows, changes, payload bytes) is history.m_Undo: undo::JumpToStep, HistoryPanel, the debugger view.

#pragma once

#include "Scene.h"

#include "Undo/UndoHistory.h"

namespace scene
{
	// What a change of SCENE_CHANGES does; UndoChange::m_Op. The target is the node's handle (m_TargetIndex, m_TargetGeneration).
	enum class SceneChangeOp : u16
	{
		RENAME, // payload: the characters of the name
		REPARENT, // payload: a ReparentPayload
		SET_LOCAL, // payload: the bytes of a LocalTransformComponent
		SET_VISIBLE, // payload: one byte, 0 or 1
		CREATE_NODES, // new payload: the node's snapshot
		DESTROY_NODES, // old payload: the snapshots of the deleted subtrees
		COUNT,
	};

	// The scene's change domain; every undo call needs it bound to the SceneTables (undo::DomainBinding).
	extern const undo::ChangeDomain SCENE_CHANGES;

	// One side of a REPARENT: the parent (a null handle = a root) and the place among its children, so an undo puts the
	// node back where the outliner showed it.
	struct ReparentPayload
	{
		NodeHandle m_Parent = {};
		u32 m_SiblingIndex = 0;
	};

	struct SceneHistory
	{
		// oldest steps are pruned past the limit
		undo::UndoHistory m_Undo = undo::CreateHistory(undo::DEFAULT_STEP_LIMIT);
	};

	// A group makes the edits between Begin and End one step (nesting is allowed; the outermost pair counts).
	void BeginHistoryGroup(SceneHistory& history);

	// prunes the oldest steps past the limit
	void EndHistoryGroup(SceneTables& scene, SceneHistory& history);

	// Forgets every step; the scene is the new root. Call it after the scene was cleared or loaded, or had nodes created
	// or destroyed without the history.
	void ClearHistory(SceneTables& scene, SceneHistory& history);

	// CreateNode as one step; a null handle (nothing recorded) where CreateNode returns one.
	[[nodiscard]] NodeHandle EditCreateNode(SceneTables& scene, SceneHistory& history, const NodeDesc& desc);

	// DestroyNodes as one step; false, recording nothing, when every handle is stale.
	bool EditDestroyNodes(SceneTables& scene, SceneHistory& history, std::span<const NodeHandle> nodes);

	// Each applies the edit to the scene and records it as one step. A no-op edit (same value) records nothing.
	// `isContinuation` folds the edit into the previous step when that was the same kind of edit on the same node (a drag or typing in an
	// inspector widget makes one undo step, not one per frame).
	bool EditRename
	(
		SceneTables& scene,
		SceneHistory& history,
		NodeHandle node,
		const std::string& name,
		bool isContinuation = false
	);

	// Records a step only when the parent changes successfully; a null parent makes the node a root.
	SceneResult EditReparent(SceneTables& scene, SceneHistory& history, NodeHandle node, NodeHandle parent);

	// False for a stale node or unchanged transform; continuation can coalesce with the preceding matching edit.
	bool EditSetLocal
	(
		SceneTables& scene,
		SceneHistory& history,
		NodeHandle node,
		const LocalTransformComponent& local,
		bool isContinuation = false
	);

	// False for a stale node or unchanged visibility; no history step is recorded in either case.
	bool EditSetVisible(SceneTables& scene, SceneHistory& history, NodeHandle node, bool isVisible);

	bool CanUndo(const SceneHistory& history);

	bool CanRedo(const SceneHistory& history);

	// Undo / redo one step (a whole group at once). False when there is nothing to do; an edit whose node died is skipped.
	bool UndoEdit(SceneTables& scene, SceneHistory& history);

	bool RedoEdit(SceneTables& scene, SceneHistory& history);

	// Moves to any step of the tree (the History panel's click, :undo N). False when the step does not exist or a step is open.
	bool JumpToHistoryStep(SceneTables& scene, SceneHistory& history, u32 step);
} // namespace scene
