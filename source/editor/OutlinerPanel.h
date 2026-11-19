// source/editor/OutlinerPanel.h
// "Outliner" dock panel: the editor scene (source/scene) as a tree. Select (click, ctrl-click), rename (double click or F2),
// reparent (drag a row onto another row, or onto the empty area to make it a root), show / hide, add and delete nodes, undo / redo,
// save / load the scene as JSON. A second section inspects the active node with the generic reflection widgets (scene::NodeRecord).
//
// The panel owns the scene tables and the edit history. The host (ModelViewerGpu) fills the scene from the loaded glTF model
// (SetOutlinerModel), advances it once per frame (UpdateOutliner) and sends the world matrices to the model viewer.
//
// Interaction is written as plain functions over OutlinerPanel so the headless selftest (SelfTest.cpp) can drive the same code the
// mouse reaches: OutlinerSelect, OutlinerBeginRename / OutlinerCommitRename, OutlinerReparent, OutlinerDeleteSelection, OutlinerUndo.
#pragma once

#include <string>
#include <vector>

#include <app/EngineContext.h>
#include <core/BasicTypes.h>
#include <render/ModelAsset.h>
#include <scene/Scene.h>
#include <scene/SceneHistory.h>
#include <ui/Inspector.h>

namespace jobs
{
class JobSystem;
}

namespace reflect
{
struct Registry;
struct TypeInfo;
}  // namespace reflect

namespace editor
{
constexpr u32 OUTLINER_NAME_CAPACITY = 128;
constexpr u32 OUTLINER_PATH_CAPACITY = 260;

// Where a tree row was drawn last frame (screen pixels); the selftest clicks and drags these.
struct OutlinerRowRect
{
    scene::NodeHandle m_Node;
    f32 m_MinX = 0.0f;
    f32 m_MinY = 0.0f;
    f32 m_MaxX = 0.0f;
    f32 m_MaxY = 0.0f;
};

struct OutlinerPanel
{
    // True in the frame the focused Outliner handled an undo or redo key. The workspace reads and clears it, so one key press
    // undoes one document: until a single history orders the scene and graph steps, the focused panel owns the key.
    bool m_IsHistoryKeyConsumed = false;
    scene::SceneTables m_Scene;
    scene::SceneHistory m_History;
    jobs::JobSystem* m_Jobs = nullptr;  // propagation job system, owned by the host; null = the serial path
    const reflect::Registry* m_Registry = nullptr;  // the application's finalized registry (scene file, node inspector); null = none
    const reflect::TypeInfo* m_NodeRecordType = nullptr;  // scene::NodeRecord in that registry
    std::vector<ui::InspectorRow> m_NodeRecordRows;  // the inspector rows of that type, built once (ui/Inspector.h)

    scene::NodeHandle m_Active;  // the node the inspector section shows (the last one clicked)
    scene::NodeHandle m_Renaming;
    char m_RenameBuffer[OUTLINER_NAME_CAPACITY] = {};
    bool m_ShouldFocusRename = false;
    char m_ScenePath[OUTLINER_PATH_CAPACITY] = "scene.json";
    std::string m_Status;
    std::string m_ModelKey;  // what the scene was filled from ("" = the built-in grid, otherwise the glTF path); "\x01" = nothing yet
    bool m_WasInspectorEdited = false;  // the inspector changed a value last frame: the next change continues the same undo step
    u64 m_SceneVersionSent = 0;  // m_Scene.m_Runtime.m_Version when the host last sent the matrices to the viewer
    u32 m_ModelInstanceCount = 0;  // ModelAsset::m_Instances.size() of the model the scene links to
    u32 m_DrawnRowCount = 0;  // rows the tree drew last frame (tests)
    std::vector<OutlinerRowRect> m_RowRects;  // the rows drawn last frame, for the selftest
};

// Connects the panel to the application's job system and registry (EngineContext) and builds the node inspector rows. The registry may
// be null (no reflection in this build): the inspector section and the scene file then say so.
void BindOutliner(OutlinerPanel& panel, const app::EngineContext& engine);

// Replaces the scene with the nodes of `model` and clears the history and selection. `key` names the model (its path); the call is
// a no-op when the scene was already filled from the same key, so an edited scene survives the viewer re-reading the same file.
bool SetOutlinerModel(OutlinerPanel& panel, const render::ModelAsset& model, const std::string& key);

// Once per frame: propagates the transforms (job when m_Jobs is set).
void UpdateOutliner(OutlinerPanel& panel);

// Editing operations (the mouse and keyboard paths of the panel call these).
void OutlinerSelect(OutlinerPanel& panel, scene::NodeHandle node, bool isAdditive);
void OutlinerBeginRename(OutlinerPanel& panel, scene::NodeHandle node);
bool OutlinerCommitRename(OutlinerPanel& panel);  // applies m_RenameBuffer through the history; false when nothing changed
scene::SceneResult OutlinerReparent(OutlinerPanel& panel, scene::NodeHandle node, scene::NodeHandle newParent);
scene::NodeHandle OutlinerAddNode(OutlinerPanel& panel, scene::NodeHandle parent, const std::string& name);
void OutlinerDeleteSelection(OutlinerPanel& panel);  // destroys the selected subtrees; the history is cleared (handles die)
bool OutlinerUndo(OutlinerPanel& panel);
bool OutlinerRedo(OutlinerPanel& panel);
bool OutlinerSave(OutlinerPanel& panel);  // m_ScenePath, through reflection
bool OutlinerLoad(OutlinerPanel& panel);

// The Outliner window (ImGui). Needs the reflection build for the inspector section and for save / load.
void DrawOutlinerPanel(OutlinerPanel& panel);
}  // namespace editor
