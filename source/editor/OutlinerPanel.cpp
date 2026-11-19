// source/editor/OutlinerPanel.cpp
// The Outliner window and the editing functions behind it. Paradigm: DOD (free functions over the public OutlinerPanel).
#include <editor/OutlinerPanel.h>

#include <algorithm>
#include <cstdio>
#include <cstring>

#include <editor/NodeSettingsInspector.h>
#include <jobs/JobSystem.h>
#include <scene/ModelScene.h>
#include <scene/SceneJson.h>

#include "imgui.h"

#if defined(PRISMLAB_HAS_REFLECT)
#include <reflect/Registry.h>
#endif

namespace
{
constexpr f32 INSPECTOR_ROWS = 7.0f;  // frame heights reserved under the tree for the inspector block
constexpr f32 MIN_TREE_ROWS = 8.0f;  // text lines the tree keeps even in a short window
constexpr const char* DRAG_PAYLOAD_TYPE = "SCENE_NODE";
constexpr f32 VISIBILITY_COLUMN_WIDTH = 28.0f;
constexpr f32 ROOT_DROP_MIN_HEIGHT = 24.0f;

using scene::NodeHandle;
using scene::NO_ROW;

// Children lists of the rows (first child / next sibling), rebuilt every frame the tree is drawn: two arrays, O(rows).
struct TreeLinks
{
    std::vector<u32> m_FirstChild;
    std::vector<u32> m_NextSibling;
    u32 m_FirstRoot = NO_ROW;
};

TreeLinks BuildTreeLinks(scene::SceneTables& sceneTables)
{
    const u32 rowCount = scene::NodeCount(sceneTables);
    TreeLinks links;
    links.m_FirstChild.assign(rowCount, NO_ROW);
    links.m_NextSibling.assign(rowCount, NO_ROW);
    for (u32 row = rowCount; row-- > 0;)  // backwards, so siblings come out in row order
    {
        const u32 parent = sceneTables.m_Parents[row];
        u32& head = parent == NO_ROW ? links.m_FirstRoot : links.m_FirstChild[parent];
        links.m_NextSibling[row] = head;
        head = row;
    }
    return links;
}

void SetStatus(editor::OutlinerPanel& panel, const char* text)
{
    panel.m_Status = text;
}

const char* ResultText(scene::SceneResult result)
{
    switch (result)
    {
        case scene::SceneResult::OK:
            return "";
        case scene::SceneResult::STALE_HANDLE:
            return "reparent: the node no longer exists";
        case scene::SceneResult::SELF_PARENT:
            return "reparent: a node cannot be its own parent";
        case scene::SceneResult::CYCLE:
            return "reparent: the new parent is inside the node's own subtree";
        case scene::SceneResult::TOO_DEEP:
            return "reparent: the hierarchy would get too deep";
    }
    return "";
}

struct RowContext
{
    editor::OutlinerPanel* m_Panel = nullptr;
    const TreeLinks* m_Links = nullptr;
    u32 m_DrawnRows = 0;
};

void DrawRow(RowContext& context, u32 row);

void DrawChildren(RowContext& context, u32 row)
{
    for (u32 child = context.m_Links->m_FirstChild[row]; child != NO_ROW; child = context.m_Links->m_NextSibling[child])
    {
        DrawRow(context, child);
    }
}

void DrawRow(RowContext& context, u32 row)
{
    editor::OutlinerPanel& panel = *context.m_Panel;
    scene::SceneTables& sceneTables = panel.m_Scene;
    const NodeHandle node = scene::HandleAt(sceneTables, row);
    const bool hasChildren = context.m_Links->m_FirstChild[row] != NO_ROW;
    ++context.m_DrawnRows;
    ImGui::PushID(static_cast<int>(node.m_Index));
    ImGuiTreeNodeFlags flags = ImGuiTreeNodeFlags_OpenOnArrow | ImGuiTreeNodeFlags_SpanAvailWidth |
                               ImGuiTreeNodeFlags_DefaultOpen;
    flags |= hasChildren ? 0 : ImGuiTreeNodeFlags_Leaf;
    flags |= sceneTables.m_Runtime.m_IsSelected[row] ? ImGuiTreeNodeFlags_Selected : 0;
    const bool isRenaming = panel.m_Renaming == node;
    bool isOpen = false;
    const ImVec2 rowCursor = ImGui::GetCursorScreenPos();
    if (isRenaming)
    {
        isOpen = ImGui::TreeNodeEx("##rename", flags | ImGuiTreeNodeFlags_AllowOverlap, "%s", "");
        ImGui::SameLine();
        if (panel.m_ShouldFocusRename)
        {
            ImGui::SetKeyboardFocusHere();
            panel.m_ShouldFocusRename = false;
        }
        const bool isDone = ImGui::InputText
        (
            "##name",
            panel.m_RenameBuffer,
            sizeof(panel.m_RenameBuffer),
            ImGuiInputTextFlags_EnterReturnsTrue | ImGuiInputTextFlags_AutoSelectAll
        );
        if (isDone)
        {
            editor::OutlinerCommitRename(panel);
        }
        else if (ImGui::IsItemDeactivated())
        {
            panel.m_Renaming = {};  // clicked away or Escape: keep the old name
        }
    }
    else
    {
        const bool isHidden = sceneTables.m_Runtime.m_IsShown[row] == 0;
        if (isHidden)
        {
            ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
        }
        isOpen = ImGui::TreeNodeEx("##node", flags, "%s", sceneTables.m_Names[row].c_str());
        if (isHidden)
        {
            ImGui::PopStyleColor();
        }
        if (ImGui::IsItemClicked(ImGuiMouseButton_Left) && !ImGui::IsItemToggledOpen())
        {
            editor::OutlinerSelect(panel, node, ImGui::GetIO().KeyCtrl);
        }
        if (ImGui::IsItemHovered() && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left))
        {
            editor::OutlinerBeginRename(panel, node);
        }
    }
    // Where the row is on screen: the cursor before the row and the width of the window's content area.
    panel.m_RowRects.push_back({ .m_Node = node,
                                 .m_MinX = rowCursor.x,
                                 .m_MinY = rowCursor.y,
                                 .m_MaxX = ImGui::GetItemRectMax().x,
                                 .m_MaxY = rowCursor.y + ImGui::GetTextLineHeight() });
    if (ImGui::BeginPopupContextItem("##context"))
    {
        if (ImGui::MenuItem("Add child"))
        {
            editor::OutlinerAddNode(panel, node, "New node");
        }
        if (ImGui::MenuItem("Rename", "F2"))
        {
            editor::OutlinerBeginRename(panel, node);
        }
        if (ImGui::MenuItem("Make root", nullptr, false, sceneTables.m_Parents[row] != NO_ROW))
        {
            editor::OutlinerReparent(panel, node, {});
        }
        if (ImGui::MenuItem("Delete", "Del"))
        {
            editor::OutlinerSelect(panel, node, false);
            editor::OutlinerDeleteSelection(panel);
        }
        ImGui::EndPopup();
    }
    if (ImGui::BeginDragDropSource())
    {
        ImGui::SetDragDropPayload(DRAG_PAYLOAD_TYPE, &node, sizeof(node));
        ImGui::TextUnformatted(sceneTables.m_Names[row].c_str());
        ImGui::EndDragDropSource();
    }
    if (ImGui::BeginDragDropTarget())
    {
        if (const ImGuiPayload* payload = ImGui::AcceptDragDropPayload(DRAG_PAYLOAD_TYPE))
        {
            NodeHandle dragged;
            std::memcpy(&dragged, payload->Data, sizeof(dragged));
            const scene::SceneResult result = editor::OutlinerReparent(panel, dragged, node);
            SetStatus(panel, ResultText(result));
        }
        ImGui::EndDragDropTarget();
    }
    // The visibility toggle at the right edge of the row.
    ImGui::SameLine(ImGui::GetWindowWidth() - VISIBILITY_COLUMN_WIDTH - ImGui::GetStyle().ScrollbarSize);
    bool isVisible = sceneTables.m_IsVisible[row] != 0;
    if (ImGui::Checkbox("##visible", &isVisible))
    {
        scene::EditSetVisible(sceneTables, panel.m_History, node, isVisible);
    }
    if (isOpen)
    {
        DrawChildren(context, row);
        ImGui::TreePop();
    }
    ImGui::PopID();
}

void DrawToolbar(editor::OutlinerPanel& panel)
{
    ImGui::BeginDisabled(!scene::CanUndo(panel.m_History));
    if (ImGui::Button("Undo"))
    {
        editor::OutlinerUndo(panel);
    }
    ImGui::EndDisabled();
    ImGui::SameLine();
    ImGui::BeginDisabled(!scene::CanRedo(panel.m_History));
    if (ImGui::Button("Redo"))
    {
        editor::OutlinerRedo(panel);
    }
    ImGui::EndDisabled();
    ImGui::SameLine();
    if (ImGui::Button("Add"))
    {
        std::vector<NodeHandle> selection;
        scene::CollectSelection(panel.m_Scene, selection);
        editor::OutlinerAddNode(panel, selection.empty() ? NodeHandle{} : selection.front(), "New node");
    }
    ImGui::SameLine();
    if (ImGui::Button("Delete"))
    {
        editor::OutlinerDeleteSelection(panel);
    }
    ImGui::SameLine();
    if (ImGui::Button("Save"))
    {
        editor::OutlinerSave(panel);
    }
    ImGui::SameLine();
    if (ImGui::Button("Load"))
    {
        editor::OutlinerLoad(panel);
    }
    ImGui::SetNextItemWidth(-1.0f);
    ImGui::InputText("##path", panel.m_ScenePath, sizeof(panel.m_ScenePath));
}

void HandleShortcuts(editor::OutlinerPanel& panel)
{
    if (!ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows) || ImGui::GetIO().WantTextInput)
    {
        return;
    }
    const ImGuiIO& io = ImGui::GetIO();
    if (io.KeyCtrl && ImGui::IsKeyPressed(ImGuiKey_Z, false))
    {
        panel.m_IsHistoryKeyConsumed = true;
        if (io.KeyShift)
        {
            editor::OutlinerRedo(panel);
        }
        else
        {
            editor::OutlinerUndo(panel);
        }
    }
    else if (io.KeyCtrl && ImGui::IsKeyPressed(ImGuiKey_Y, false))
    {
        panel.m_IsHistoryKeyConsumed = true;
        editor::OutlinerRedo(panel);
    }
    else if (ImGui::IsKeyPressed(ImGuiKey_F2, false))
    {
        editor::OutlinerBeginRename(panel, panel.m_Active);
    }
    else if (ImGui::IsKeyPressed(ImGuiKey_Delete, false))
    {
        editor::OutlinerDeleteSelection(panel);
    }
}

// The inspector section: scene::NodeRecord of the active node through the generic reflection widgets. Each change becomes a history
// step; consecutive changes of the same widget (a drag) share one.
void DrawNodeInspector(editor::OutlinerPanel& panel)
{
#if defined(PRISMLAB_HAS_REFLECT)
    scene::NodeRecord record;
    const reflect::TypeInfo* type = panel.m_NodeRecordType;
    if (type == nullptr || !scene::GetNodeRecord(panel.m_Scene, panel.m_Active, record))
    {
        ImGui::TextDisabled("Select a node to inspect it.");
        panel.m_WasInspectorEdited = false;
        return;
    }
    const scene::NodeRecord before = record;
    std::vector<ui::FieldEdit> edits;
    ui::DrawInspector(panel.m_NodeRecordRows, &record, type->m_Id, edits);
    for (const ui::FieldEdit& edit : edits)
    {
        ui::ApplyFieldEdit(&record, edit, true);
    }
    const bool isChanged = !edits.empty();
    if (isChanged)
    {
        const bool isContinuation = panel.m_WasInspectorEdited && ImGui::IsMouseDown(ImGuiMouseButton_Left);
        scene::EditSetLocal(panel.m_Scene, panel.m_History, panel.m_Active, record.m_Local, isContinuation);
        if (record.m_IsVisible != before.m_IsVisible)
        {
            scene::EditSetVisible(panel.m_Scene, panel.m_History, panel.m_Active, record.m_IsVisible);
        }
    }
    panel.m_WasInspectorEdited = isChanged;
#else
    ImGui::TextDisabled("The inspector needs the reflection build.");
    MARK_UNUSED(panel);
#endif
}
}  // namespace

namespace editor
{
void BindOutliner(OutlinerPanel& panel, const app::EngineContext& engine)
{
    panel.m_Jobs = engine.m_Jobs;
    panel.m_Registry = engine.m_Registry;
    panel.m_NodeRecordType = nullptr;
    panel.m_NodeRecordRows.clear();
#if defined(PRISMLAB_HAS_REFLECT)
    if (engine.m_Registry != nullptr)
    {
        panel.m_NodeRecordType = scene::NodeRecordType(*engine.m_Registry);
        if (panel.m_NodeRecordType != nullptr)
        {
            ui::BuildInspectorRows(*panel.m_NodeRecordType, panel.m_NodeRecordRows);
        }
    }
#endif
}

bool SetOutlinerModel(OutlinerPanel& panel, const render::ModelAsset& model, const std::string& key)
{
    if (panel.m_ModelKey == key)
    {
        return false;
    }
    scene::ClearScene(panel.m_Scene);
    scene::ClearHistory(panel.m_History);
    scene::FillSceneFromModel(panel.m_Scene, model);
    panel.m_Active = {};
    panel.m_Renaming = {};
    panel.m_ModelKey = key;
    panel.m_ModelInstanceCount = static_cast<u32>(model.m_Instances.size());
    panel.m_SceneVersionSent = 0;
    panel.m_Status = "scene from " + (key.empty() ? std::string("the built-in model") : key);
    return true;
}

void UpdateOutliner(OutlinerPanel& panel)
{
    if (panel.m_Jobs != nullptr)
    {
        scene::UpdateTransforms(panel.m_Scene, *panel.m_Jobs);
    }
    else
    {
        scene::UpdateTransformsSerial(panel.m_Scene);
    }
}

void OutlinerSelect(OutlinerPanel& panel, NodeHandle node, bool isAdditive)
{
    if (!scene::IsAlive(panel.m_Scene, node))
    {
        return;
    }
    if (!isAdditive)
    {
        scene::ClearSelection(panel.m_Scene);
        scene::SetSelected(panel.m_Scene, node, true);
    }
    else
    {
        scene::SetSelected(panel.m_Scene, node, !scene::IsSelected(panel.m_Scene, node));
    }
    panel.m_Active = node;
}

void OutlinerBeginRename(OutlinerPanel& panel, NodeHandle node)
{
    scene::NodeRecord record;
    if (!scene::GetNodeRecord(panel.m_Scene, node, record))
    {
        return;
    }
    std::snprintf(panel.m_RenameBuffer, sizeof(panel.m_RenameBuffer), "%s", record.m_Name.c_str());
    panel.m_Renaming = node;
    panel.m_ShouldFocusRename = true;
}

bool OutlinerCommitRename(OutlinerPanel& panel)
{
    const NodeHandle node = panel.m_Renaming;
    panel.m_Renaming = {};
    return scene::EditRename(panel.m_Scene, panel.m_History, node, panel.m_RenameBuffer);
}

scene::SceneResult OutlinerReparent(OutlinerPanel& panel, NodeHandle node, NodeHandle newParent)
{
    const scene::SceneResult result = scene::EditReparent(panel.m_Scene, panel.m_History, node, newParent);
    SetStatus(panel, ResultText(result));
    return result;
}

NodeHandle OutlinerAddNode(OutlinerPanel& panel, NodeHandle parent, const std::string& name)
{
    const NodeHandle node = scene::CreateNode(panel.m_Scene, { .m_Parent = parent, .m_Name = name });
    scene::ClearHistory(panel.m_History);  // older edits may name nodes that a later undo would resurrect out of order
    if (node.m_Generation != 0)
    {
        OutlinerSelect(panel, node, false);
    }
    return node;
}

void OutlinerDeleteSelection(OutlinerPanel& panel)
{
    std::vector<NodeHandle> selection;
    scene::CollectSelection(panel.m_Scene, selection);
    for (NodeHandle node : selection)
    {
        scene::DestroyNode(panel.m_Scene, node);  // a node already gone with an earlier subtree is skipped by the stale check
    }
    if (!selection.empty())
    {
        scene::ClearHistory(panel.m_History);
        panel.m_Active = {};
        panel.m_Renaming = {};
    }
}

bool OutlinerUndo(OutlinerPanel& panel)
{
    return scene::UndoEdit(panel.m_Scene, panel.m_History);
}

bool OutlinerRedo(OutlinerPanel& panel)
{
    return scene::RedoEdit(panel.m_Scene, panel.m_History);
}

bool OutlinerSave(OutlinerPanel& panel)
{
#if defined(PRISMLAB_HAS_REFLECT)
    std::string error;
    if (panel.m_Registry == nullptr || !scene::SaveSceneFile(panel.m_Scene, *panel.m_Registry, panel.m_ScenePath, &error))
    {
        panel.m_Status = "save: " + error;
        return false;
    }
    panel.m_Status = std::string("saved ") + panel.m_ScenePath;
    return true;
#else
    panel.m_Status = "save needs the reflection build";
    return false;
#endif
}

bool OutlinerLoad(OutlinerPanel& panel)
{
#if defined(PRISMLAB_HAS_REFLECT)
    std::string error;
    if (panel.m_Registry == nullptr || !scene::LoadSceneFile(panel.m_Scene, *panel.m_Registry, panel.m_ScenePath, &error))
    {
        panel.m_Status = "load: " + error;
        return false;
    }
    scene::ClearHistory(panel.m_History);
    panel.m_Active = {};
    panel.m_Renaming = {};
    panel.m_Status = std::string("loaded ") + panel.m_ScenePath;
    // The loaded nodes link to model instances by index; the renderer keeps the model it has.
    return true;
#else
    panel.m_Status = "load needs the reflection build";
    return false;
#endif
}

void DrawOutlinerPanel(OutlinerPanel& panel)
{
    if (!ImGui::Begin("Outliner"))
    {
        ImGui::End();
        return;
    }
    HandleShortcuts(panel);
    DrawToolbar(panel);
    ImGui::TextDisabled("%u nodes, %u selected", scene::NodeCount(panel.m_Scene), scene::SelectionCount(panel.m_Scene));
    if (!panel.m_Status.empty())
    {
        ImGui::SameLine();
        ImGui::TextDisabled("| %s", panel.m_Status.c_str());
    }
    // The tree gets what the inspector below it leaves, but never less than MIN_TREE_ROWS rows: in a short dock the window scrolls
    // instead of squeezing the tree to nothing.
    const f32 inspectorHeight = ImGui::GetFrameHeightWithSpacing() * INSPECTOR_ROWS;
    const f32 treeHeight = std::max(ImGui::GetContentRegionAvail().y - inspectorHeight, ImGui::GetTextLineHeightWithSpacing() * MIN_TREE_ROWS);
    if (ImGui::BeginChild("##tree", ImVec2(0.0f, treeHeight), ImGuiChildFlags_Borders))
    {
        panel.m_RowRects.clear();
        const TreeLinks links = BuildTreeLinks(panel.m_Scene);
        RowContext context = { .m_Panel = &panel, .m_Links = &links };
        for (u32 root = links.m_FirstRoot; root != NO_ROW; root = links.m_NextSibling[root])
        {
            DrawRow(context, root);
        }
        panel.m_DrawnRowCount = context.m_DrawnRows;
        // The empty area below the tree: drop a row here to make it a root.
        const f32 rest = std::max(ROOT_DROP_MIN_HEIGHT, ImGui::GetContentRegionAvail().y);
        ImGui::InvisibleButton("##root-drop", ImVec2(-1.0f, rest));
        if (ImGui::BeginDragDropTarget())
        {
            if (const ImGuiPayload* payload = ImGui::AcceptDragDropPayload(DRAG_PAYLOAD_TYPE))
            {
                NodeHandle dragged;
                std::memcpy(&dragged, payload->Data, sizeof(dragged));
                editor::OutlinerReparent(panel, dragged, {});
            }
            ImGui::EndDragDropTarget();
        }
    }
    ImGui::EndChild();
    DrawNodeInspector(panel);
    ImGui::End();
}
}  // namespace editor
