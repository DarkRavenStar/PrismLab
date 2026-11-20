// source/scene/SceneHistory.h
// Undo / redo for scene edits: a command list in the style of graph::CommandStack (plain records in an array, group ids, no
// virtual apply / undo), kept separate because the graph stack stores node / socket / link rows and cannot hold these.
// Undoable: rename, reparent, local transform, visibility. Structural changes that remove or re-create nodes (destroy, load,
// clear) invalidate the handles older commands hold, so the history is cleared there (ClearHistory).
//
// Usage:
//   scene::SceneHistory history;
//   scene::BeginHistoryGroup(history);                       // optional: several edits undone as one step
//   scene::EditReparent(scene, history, node, newParent);    // returns the SceneResult, records only when it changed something
//   scene::EditRename(scene, history, node, "Wheel");
//   scene::EndHistoryGroup(history);
//   scene::UndoEdit(scene, history);   scene::RedoEdit(scene, history);
#pragma once

#include <string>
#include <vector>

#include "Scene.h"

namespace scene
{
enum class EditType : u8
{
    RENAME,
    REPARENT,
    SET_LOCAL,
    SET_VISIBLE,
};

// One undoable step. Only the fields of its kind are used. Strings live in SceneHistory::m_Strings (indices keep the record small).
struct SceneEdit
{
    EditType m_Type = EditType::RENAME;
    u32 m_GroupId = 0;  // 0 = alone; edits with the same nonzero id are undone together
    NodeHandle m_Node;
    NodeHandle m_ParentBefore;
    NodeHandle m_ParentAfter;
    LocalTransformComponent m_LocalBefore;
    LocalTransformComponent m_LocalAfter;
    u32 m_NameBefore = 0;  // index into m_Strings
    u32 m_NameAfter = 0;
    bool m_VisibleBefore = true;
    bool m_VisibleAfter = true;
};

struct SceneHistory
{
    std::vector<SceneEdit> m_Edits;  // [0, m_UndoCount) can be undone (newest last); the rest can be redone
    std::vector<std::string> m_Strings;
    u32 m_UndoCount = 0;
    u32 m_GroupDepth = 0;
    u32 m_OpenGroupId = 0;
    u32 m_NextGroupId = 1;
};

void BeginHistoryGroup(SceneHistory& history);
void EndHistoryGroup(SceneHistory& history);
void ClearHistory(SceneHistory& history);

// Each applies the edit to the scene and records it (dropping the redo tail). A no-op edit (same value) records nothing.
// `isContinuation` folds the edit into the previous step when that was the same kind of edit on the same node (a drag or typing in an
// inspector widget makes one undo step, not one per frame).
bool EditRename(SceneTables& scene, SceneHistory& history, NodeHandle node, const std::string& name, bool isContinuation = false);
SceneResult EditReparent(SceneTables& scene, SceneHistory& history, NodeHandle node, NodeHandle parent);
bool EditSetLocal(SceneTables& scene, SceneHistory& history, NodeHandle node, const LocalTransformComponent& local, bool isContinuation = false);
bool EditSetVisible(SceneTables& scene, SceneHistory& history, NodeHandle node, bool isVisible);

bool CanUndo(const SceneHistory& history);
bool CanRedo(const SceneHistory& history);
// Undo / redo one step (a whole group at once). False when there is nothing to do; an edit whose node died is skipped.
bool UndoEdit(SceneTables& scene, SceneHistory& history);
bool RedoEdit(SceneTables& scene, SceneHistory& history);
}  // namespace scene
