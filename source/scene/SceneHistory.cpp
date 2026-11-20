// source/scene/SceneHistory.cpp
// Scene edit history: record, undo, redo. Paradigm: DOD (free functions over the public SceneHistory).
#include "SceneHistory.h"

#include <cstring>

namespace scene
{
namespace
{
bool SameLocal(const LocalTransformComponent& a, const LocalTransformComponent& b)
{
    return std::memcmp(&a, &b, sizeof(LocalTransformComponent)) == 0;
}

u32 AddString(SceneHistory& history, const std::string& text)
{
    history.m_Strings.push_back(text);
    return static_cast<u32>(history.m_Strings.size() - 1);
}

// Starts a record: drops the redo tail (its strings stay in m_Strings until ClearHistory) and stamps the open group.
SceneEdit& PushEdit(SceneHistory& history, EditType kind, NodeHandle node)
{
    if (history.m_UndoCount < history.m_Edits.size())
    {
        history.m_Edits.resize(history.m_UndoCount);
    }
    SceneEdit edit;
    edit.m_Type = kind;
    edit.m_GroupId = history.m_GroupDepth > 0 ? history.m_OpenGroupId : 0;
    edit.m_Node = node;
    history.m_Edits.push_back(edit);
    ++history.m_UndoCount;
    return history.m_Edits.back();
}

// The newest edit when it is `kind` on `node`, nothing was undone since and it is not in a group: the one a continuation extends.
SceneEdit* FindContinuable(SceneHistory& history, EditType kind, NodeHandle node)
{
    if (history.m_UndoCount == 0 || history.m_UndoCount != history.m_Edits.size())
    {
        return nullptr;
    }
    SceneEdit& last = history.m_Edits.back();
    return last.m_Type == kind && last.m_Node == node && last.m_GroupId == 0 ? &last : nullptr;
}

// Applies one edit forwards (isRedo) or backwards. A dead node skips the edit.
void Apply(SceneTables& scene, const SceneHistory& history, const SceneEdit& edit, bool isRedo)
{
    switch (edit.m_Type)
    {
        case EditType::RENAME:
            SetName(scene, edit.m_Node, history.m_Strings[isRedo ? edit.m_NameAfter : edit.m_NameBefore]);
            break;
        case EditType::REPARENT:
            SetParent(scene, edit.m_Node, isRedo ? edit.m_ParentAfter : edit.m_ParentBefore);
            break;
        case EditType::SET_LOCAL:
            SetLocal(scene, edit.m_Node, isRedo ? edit.m_LocalAfter : edit.m_LocalBefore);
            break;
        case EditType::SET_VISIBLE:
            SetVisible(scene, edit.m_Node, isRedo ? edit.m_VisibleAfter : edit.m_VisibleBefore);
            break;
    }
}
}  // namespace

void BeginHistoryGroup(SceneHistory& history)
{
    if (history.m_GroupDepth++ == 0)
    {
        history.m_OpenGroupId = history.m_NextGroupId++;
    }
}

void EndHistoryGroup(SceneHistory& history)
{
    if (history.m_GroupDepth > 0)
    {
        --history.m_GroupDepth;
    }
}

void ClearHistory(SceneHistory& history)
{
    history.m_Edits.clear();
    history.m_Strings.clear();
    history.m_UndoCount = 0;
}

bool EditRename(SceneTables& scene, SceneHistory& history, NodeHandle node, const std::string& name, bool isContinuation)
{
    NodeRecord before;
    if (!GetNodeRecord(scene, node, before) || before.m_Name == name)
    {
        return false;
    }
    if (SceneEdit* last = isContinuation ? FindContinuable(history, EditType::RENAME, node) : nullptr)
    {
        history.m_Strings[last->m_NameAfter] = name;
        return SetName(scene, node, name);
    }
    const u32 nameBefore = AddString(history, before.m_Name);
    const u32 nameAfter = AddString(history, name);
    SceneEdit& edit = PushEdit(history, EditType::RENAME, node);
    edit.m_NameBefore = nameBefore;
    edit.m_NameAfter = nameAfter;
    return SetName(scene, node, name);
}

SceneResult EditReparent(SceneTables& scene, SceneHistory& history, NodeHandle node, NodeHandle parent)
{
    const NodeHandle before = ParentOf(scene, node);
    const SceneResult result = SetParent(scene, node, parent);
    if (result == SceneResult::OK && !(before == parent))
    {
        SceneEdit& edit = PushEdit(history, EditType::REPARENT, node);
        edit.m_ParentBefore = before;
        edit.m_ParentAfter = parent;
    }
    return result;
}

bool EditSetLocal(SceneTables& scene, SceneHistory& history, NodeHandle node, const LocalTransformComponent& local, bool isContinuation)
{
    NodeRecord before;
    if (!GetNodeRecord(scene, node, before) || SameLocal(before.m_Local, local))
    {
        return false;
    }
    if (SceneEdit* last = isContinuation ? FindContinuable(history, EditType::SET_LOCAL, node) : nullptr)
    {
        last->m_LocalAfter = local;
        return SetLocal(scene, node, local);
    }
    SceneEdit& edit = PushEdit(history, EditType::SET_LOCAL, node);
    edit.m_LocalBefore = before.m_Local;
    edit.m_LocalAfter = local;
    return SetLocal(scene, node, local);
}

bool EditSetVisible(SceneTables& scene, SceneHistory& history, NodeHandle node, bool isVisible)
{
    NodeRecord before;
    if (!GetNodeRecord(scene, node, before) || before.m_IsVisible == isVisible)
    {
        return false;
    }
    SceneEdit& edit = PushEdit(history, EditType::SET_VISIBLE, node);
    edit.m_VisibleBefore = before.m_IsVisible;
    edit.m_VisibleAfter = isVisible;
    return SetVisible(scene, node, isVisible);
}

bool CanUndo(const SceneHistory& history)
{
    return history.m_UndoCount > 0;
}

bool CanRedo(const SceneHistory& history)
{
    return history.m_UndoCount < history.m_Edits.size();
}

bool UndoEdit(SceneTables& scene, SceneHistory& history)
{
    if (!CanUndo(history))
    {
        return false;
    }
    const u32 group = history.m_Edits[history.m_UndoCount - 1].m_GroupId;
    do
    {
        --history.m_UndoCount;
        Apply(scene, history, history.m_Edits[history.m_UndoCount], false);
    } while (group != 0 && history.m_UndoCount > 0 && history.m_Edits[history.m_UndoCount - 1].m_GroupId == group);
    return true;
}

bool RedoEdit(SceneTables& scene, SceneHistory& history)
{
    if (!CanRedo(history))
    {
        return false;
    }
    const u32 group = history.m_Edits[history.m_UndoCount].m_GroupId;
    do
    {
        Apply(scene, history, history.m_Edits[history.m_UndoCount], true);
        ++history.m_UndoCount;
    } while (group != 0 && history.m_UndoCount < history.m_Edits.size() &&
             history.m_Edits[history.m_UndoCount].m_GroupId == group);
    return true;
}
}  // namespace scene
