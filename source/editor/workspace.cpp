// source/editor/workspace.cpp
// PrismLab editor workspace: dock layout, panels, popups and the glue between the canvas events and the document.
#include <algorithm>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>

#include <core/Log.h>
#include <editor/catalogue.h>
#include <editor/inspector_reflect.h>
#include <editor/workspace.h>
#include <profile/Profile.h>
#include <ui/Theme.h>

#include "imgui.h"
#include "imgui_internal.h"

namespace editor
{
namespace
{
constexpr f32 DOCK_LEFT_FRACTION = 0.19f;
constexpr f32 DOCK_RIGHT_FRACTION = 0.25f;
constexpr f32 DOCK_BOTTOM_FRACTION = 0.28f;
constexpr f32 DOCK_BOTTOM_FRACTION_WIDE = 0.58f;
constexpr f32 DOCK_PREVIEW_FRACTION = 0.38f;
constexpr f32 STATUS_BAR_HEIGHT = 28.0f;
constexpr std::size_t LOG_CAPACITY = 400;
constexpr f32 PALETTE_WIDTH = 580.0f;
constexpr u32 SEARCH_ROWS = 10;
constexpr f32 FONT_HEADING = 15.0f;
constexpr f32 ROW_HEIGHT = 26.0f;
constexpr f32 INITIAL_MIN_ZOOM = 0.62f;  // small scenes open readable (cropped) instead of fitted at 35 percent

ImVec4 Vec4(u32 packed)
{
    return ImGui::ColorConvertU32ToFloat4(packed);
}
ui::Vec2 FromImVec2(ImVec2 v)
{
    return ui::Vec2{ v.x, v.y };
}

    // Small dot in front of the next item, in the given colour; advances nothing.
void DrawDot(ImDrawList* drawList, ImVec2 centre, f32 radius, u32 color)
{
    drawList->AddCircleFilled(centre, radius, color, 14);
}

const char* const LEVEL_NAMES[] = { "INFO", "OK", "WARN", "ERROR" };

u32 LevelColor(LogLevel level)
{
    switch (level)
    {
        case LogLevel::OK:
            return ui::ThemeColor(ui::ColorRole::STATUS_OK);
        case LogLevel::WARN:
            return ui::ThemeColor(ui::ColorRole::STATUS_WARNING);
        case LogLevel::ERR:
            return ui::ThemeColor(ui::ColorRole::STATUS_ERROR);
        case LogLevel::INFO:
        default:
            return ui::ThemeColor(ui::ColorRole::TEXT_DIMMED);
    }
}

void SelectedFlags(const ui::CanvasState& canvas, std::vector<u32>& nodes)
{
    nodes.clear();
    for (u32 i = 0; i < canvas.m_IsNodeSelected.size(); ++i)
    {
        if (canvas.m_IsNodeSelected[i])
        {
            nodes.push_back(i);
        }
    }
}

// ---------------------------------------------------------------------------------------------------------------------
// Commands (menu items and the command palette share this table).

enum class Cmd : u8
{
    UNDO,
    REDO,
    FIT,
    FIT_SELECTION,
    SELECT_ALL,
    DELETE_SELECTION,
    BYPASS,
    FRAME,
    ADD_NODE,
    TOGGLE_MINIMAP,
    TOGGLE_GRID,
    RESET_LAYOUT,
    SCENE_MATERIAL,
    SCENE_STRESS,
    SCENE_SHOWCASE,
    SCENE_EMPTY,
    STRING_COUNT,
};

struct CommandInfo
{
    Cmd m_Id;
    const char* m_Name;
    const char* m_Shortcut;
};

const CommandInfo COMMANDS[] = {
    { Cmd::UNDO, "Edit: Undo", "Ctrl+Z" },
    { Cmd::REDO, "Edit: Redo", "Ctrl+Shift+Z" },
    { Cmd::ADD_NODE, "Node: Add node...", "Shift+A" },
    { Cmd::DELETE_SELECTION, "Node: Delete selection", "X" },
    { Cmd::BYPASS, "Node: Bypass selection", "M" },
    { Cmd::FRAME, "Node: Frame selection", "Ctrl+J" },
    { Cmd::SELECT_ALL, "Select: All", "A" },
    { Cmd::FIT, "View: Fit all", "Home" },
    { Cmd::FIT_SELECTION, "View: Fit selection", "." },
    { Cmd::TOGGLE_MINIMAP, "View: Toggle minimap", "" },
    { Cmd::TOGGLE_GRID, "View: Toggle grid", "" },
    { Cmd::RESET_LAYOUT, "View: Reset panel layout", "" },
    { Cmd::SCENE_MATERIAL, "Scene: Material (copper)", "" },
    { Cmd::SCENE_STRESS, "Scene: Stress (200 nodes)", "" },
    { Cmd::SCENE_SHOWCASE, "Scene: Showcase (card states)", "" },
    { Cmd::SCENE_EMPTY, "Scene: Empty", "" },
};

void OpenSearch(Workspace& workspace, ui::Vec2 world, u32 fromSocket)
{
    workspace.m_SearchOpen = true;
    workspace.m_SearchJustOpened = true;
    workspace.m_SearchQuery[0] = '\0';
    workspace.m_SearchIndex = 0;
    workspace.m_SearchWorld = world;
    workspace.m_SearchFromSocket = fromSocket;
}

void SelectOnly(Workspace& workspace, u32 node)
{
    ui::ClearSelection(workspace.m_Canvas);
    workspace.m_Canvas.m_IsNodeSelected.resize(workspace.m_Doc->View().m_Nodes.size(), 0);
    if (node < workspace.m_Canvas.m_IsNodeSelected.size())
    {
        workspace.m_Canvas.m_IsNodeSelected[node] = 1;
    }
}

void RunCommand(Workspace& workspace, Cmd cmd)
{
    IDocument& doc = *workspace.m_Doc;
    ui::CanvasState& canvas = workspace.m_Canvas;
    switch (cmd)
    {
        case Cmd::UNDO:
            if (doc.CanUndo())
            {
                WorkspaceLog(workspace, LogLevel::INFO, "Undo: %s", doc.UndoLabel());
                doc.Undo();
                ui::ClearSelection(canvas);
            }
            break;
        case Cmd::REDO:
            if (doc.CanRedo())
            {
                WorkspaceLog(workspace, LogLevel::INFO, "Redo: %s", doc.RedoLabel());
                doc.Redo();
                ui::ClearSelection(canvas);
            }
            break;
        case Cmd::FIT:
            ui::FitView(canvas, doc.View(), false);
            break;
        case Cmd::FIT_SELECTION:
            ui::FitView(canvas, doc.View(), true);
            break;
        case Cmd::SELECT_ALL:
            ui::SelectAll(canvas, doc.View());
            break;
        case Cmd::DELETE_SELECTION:
            if (ui::SelectedNodeCount(canvas) > 0)
            {
                WorkspaceLog(workspace, LogLevel::INFO, "Deleted %u node(s)", ui::SelectedNodeCount(canvas));
            }
            doc.DeleteSelection(canvas.m_IsNodeSelected, canvas.m_IsFrameSelected);
            ui::ClearSelection(canvas);
            break;
        case Cmd::BYPASS:
            doc.ToggleFlag(canvas.m_IsNodeSelected, ui::NODE_BYPASSED);
            break;
        case Cmd::FRAME:
            doc.WrapInFrame(canvas.m_IsNodeSelected, "Frame");
            break;
        case Cmd::ADD_NODE:
            OpenSearch(workspace, workspace.m_GraphCentreWorld, ui::INVALID_INDEX);
            break;
        case Cmd::TOGGLE_MINIMAP:
            workspace.m_CanvasOptions.m_ShowMinimap = !workspace.m_CanvasOptions.m_ShowMinimap;
            break;
        case Cmd::TOGGLE_GRID:
            workspace.m_CanvasOptions.m_ShowGrid = !workspace.m_CanvasOptions.m_ShowGrid;
            break;
        case Cmd::RESET_LAYOUT:
            workspace.m_ResetLayout = true;
            break;
        case Cmd::SCENE_MATERIAL:
            workspace.m_PendingScene = "material";
            break;
        case Cmd::SCENE_STRESS:
            workspace.m_PendingScene = "stress";
            break;
        case Cmd::SCENE_SHOWCASE:
            workspace.m_PendingScene = "showcase";
            break;
        case Cmd::SCENE_EMPTY:
            workspace.m_PendingScene = "empty";
            break;
        case Cmd::STRING_COUNT:
            break;
    }
}

bool CommandEnabled(const Workspace& workspace, Cmd cmd)
{
    switch (cmd)
    {
        case Cmd::UNDO:
            return workspace.m_Doc->CanUndo();
        case Cmd::REDO:
            return workspace.m_Doc->CanRedo();
        case Cmd::DELETE_SELECTION:
        case Cmd::BYPASS:
        case Cmd::FRAME:
        case Cmd::FIT_SELECTION:
            return ui::SelectedNodeCount(workspace.m_Canvas) > 0;
        default:
            return true;
    }
}

// ---------------------------------------------------------------------------------------------------------------------
// Dock layout

void BuildDefaultLayout(ImGuiID dockspace, const ImGuiViewport* viewport, f32 bottomFraction)
{
    ImGui::DockBuilderRemoveNode(dockspace);
    ImGui::DockBuilderAddNode(dockspace, ImGuiDockNodeFlags_DockSpace);
    ImGui::DockBuilderSetNodeSize(dockspace, viewport->WorkSize);
    ImGuiID centre = dockspace;
    const ImGuiID left = ImGui::DockBuilderSplitNode(centre, ImGuiDir_Left, DOCK_LEFT_FRACTION, nullptr, &centre);
    const ImGuiID right = ImGui::DockBuilderSplitNode
    (
        centre,
        ImGuiDir_Right,
        DOCK_RIGHT_FRACTION / (1.0f - DOCK_LEFT_FRACTION),
        nullptr,
        &centre
    );
    ImGuiID bottom = ImGui::DockBuilderSplitNode(centre, ImGuiDir_Down, bottomFraction, nullptr, &centre);
    const ImGuiID bottomLeft =
        ImGui::DockBuilderSplitNode(bottom, ImGuiDir_Left, DOCK_PREVIEW_FRACTION, nullptr, &bottom);
    ImGui::DockBuilderDockWindow("Library", left);
    ImGui::DockBuilderDockWindow("Inspector", right);
    ImGui::DockBuilderDockWindow("Viewport", bottomLeft);
    ImGui::DockBuilderDockWindow("Log", bottom);
    ImGui::DockBuilderDockWindow("Renderer Stress", bottom);
    ImGui::DockBuilderDockWindow("Model Viewer", bottom);
    ImGui::DockBuilderDockWindow("Frame Graph", bottom);  // a tab beside the log
    ImGui::DockBuilderDockWindow("Graph", centre);
    if (ImGuiDockNode* node = ImGui::DockBuilderGetNode(centre))
    {
        node->SetLocalFlags(static_cast<ImGuiDockNodeFlags>
        (
            static_cast<int>(ImGuiDockNodeFlags_HiddenTabBar) | static_cast<int>(ImGuiDockNodeFlags_NoUndocking)
        ));
    }
    ImGui::DockBuilderFinish(dockspace);
}

// ---------------------------------------------------------------------------------------------------------------------
// Menu bar and status bar

void DrawMenuBar(Workspace& workspace)
{
    if (!ImGui::BeginMainMenuBar())
    {
        return;
    }
    const ui::Fonts& fonts = ui::GetFonts();
    ImGui::PushFont(fonts.m_Bold, FONT_HEADING);
    ImGui::TextColored(Vec4(ui::ThemeColor(ui::ColorRole::ACCENT)), "PrismLab");
    ImGui::PopFont();
    ImGui::Dummy(ImVec2(6.0f, 0.0f));
    auto item = [&](const char* label, Cmd cmd, const char* shortcut)
    {
        if (ImGui::MenuItem(label, shortcut, false, CommandEnabled(workspace, cmd)))
        {
            RunCommand(workspace, cmd);
        }
    };
    if (ImGui::BeginMenu("File"))
    {
        item("New: Material scene", Cmd::SCENE_MATERIAL, "");
        item("New: Stress scene (200 nodes)", Cmd::SCENE_STRESS, "");
        item("New: Showcase scene", Cmd::SCENE_SHOWCASE, "");
        item("New: Empty", Cmd::SCENE_EMPTY, "");
        ImGui::Separator();
        if (ImGui::MenuItem("Quit", "Alt+F4"))
        {
            workspace.m_QuitRequested = true;
        }
        ImGui::EndMenu();
    }
    if (ImGui::BeginMenu("Edit"))
    {
        char label[96];
        std::snprintf
        (
            label,
            sizeof(label),
            workspace.m_Doc->CanUndo() ? "Undo %s" : "Undo",
            workspace.m_Doc->UndoLabel()
        );
        if (ImGui::MenuItem(label, "Ctrl+Z", false, workspace.m_Doc->CanUndo()))
        {
            RunCommand(workspace, Cmd::UNDO);
        }
        std::snprintf
        (
            label,
            sizeof(label),
            workspace.m_Doc->CanRedo() ? "Redo %s" : "Redo",
            workspace.m_Doc->RedoLabel()
        );
        if (ImGui::MenuItem(label, "Ctrl+Shift+Z", false, workspace.m_Doc->CanRedo()))
        {
            RunCommand(workspace, Cmd::REDO);
        }
        ImGui::Separator();
        item("Select all", Cmd::SELECT_ALL, "A");
        item("Delete", Cmd::DELETE_SELECTION, "X");
        ImGui::EndMenu();
    }
    if (ImGui::BeginMenu("View"))
    {
        item("Fit all", Cmd::FIT, "Home");
        item("Fit selection", Cmd::FIT_SELECTION, ".");
        ImGui::Separator();
        ImGui::MenuItem("Minimap", nullptr, &workspace.m_CanvasOptions.m_ShowMinimap);
        ImGui::MenuItem("Grid", nullptr, &workspace.m_CanvasOptions.m_ShowGrid);
        ImGui::MenuItem("Zoom controls and status", nullptr, &workspace.m_CanvasOptions.m_ShowOverlays);
        ImGui::Separator();
        item("Reset panel layout", Cmd::RESET_LAYOUT, "");
        ImGui::EndMenu();
    }
    if (ImGui::BeginMenu("Node"))
    {
        item("Add node...", Cmd::ADD_NODE, "Shift+A");
        item("Bypass", Cmd::BYPASS, "M");
        item("Frame selection", Cmd::FRAME, "Ctrl+J");
        ImGui::EndMenu();
    }
    if (ImGui::BeginMenu("Help"))
    {
        if (ImGui::MenuItem("Command palette...", "Ctrl+P"))
        {
            workspace.m_PaletteOpen = true;
            workspace.m_PaletteJustOpened = true;
            workspace.m_PaletteQuery[0] = '\0';
        }
        ImGui::EndMenu();
    }
    // right side: compile status chip
    char chipText[96] = "Compile: OK 3.2 ms (mock)";
    u32 chipColor = ui::ThemeColor(ui::ColorRole::STATUS_OK);
    if (const MaterialResult* m = workspace.m_Doc->Material())
    {
        if (m->m_Ok)
        {
            std::snprintf
            (
                chipText,
                sizeof(chipText),
                "Compile: OK %.2f ms, %u instr",
                static_cast<double>(m->m_CompileMillis),
                m->m_InstructionCount
            );
        }
        else
        {
            std::snprintf(chipText, sizeof(chipText), "Compile: %u error(s)", m->m_ErrorCount);
            chipColor = ui::ThemeColor(ui::ColorRole::STATUS_ERROR);
        }
    }
    const char* chip = chipText;
    const f32 chipWidth = ImGui::CalcTextSize(chip).x + 28.0f;
    ImGui::SetCursorPosX(ImGui::GetWindowWidth() - chipWidth - 12.0f);
    const ImVec2 p = ImGui::GetCursorScreenPos();
    ImDrawList* drawList = ImGui::GetWindowDrawList();
    DrawDot(drawList, ImVec2(p.x + 6.0f, p.y + ImGui::GetTextLineHeight() * 0.5f + 3.0f), 3.5f, chipColor);
    ImGui::SetCursorPosX(ImGui::GetCursorPosX() + 18.0f);
    ImGui::TextDisabled("%s", chip);
    ImGui::EndMainMenuBar();
}

void DrawStatusBar(Workspace& workspace)
{
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(14.0f, 5.0f));
    ImGui::PushStyleColor(ImGuiCol_WindowBg, Vec4(ui::ThemeColor(ui::ColorRole::TITLE_BACKGROUND)));
    const ImGuiWindowFlags flags = ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoSavedSettings;
    const bool open =
        ImGui::BeginViewportSideBar("##statusbar", ImGui::GetMainViewport(), ImGuiDir_Down, STATUS_BAR_HEIGHT, flags);
    if (open)
    {
        ImDrawList* drawList = ImGui::GetWindowDrawList();
        const ImVec2 p = ImGui::GetCursorScreenPos();
        DrawDot
        (
            drawList,
            ImVec2(p.x + 4.0f, p.y + ImGui::GetTextLineHeight() * 0.5f),
            4.0f,
            ui::ThemeColor(ui::ColorRole::STATUS_OK)
        );
        ImGui::SetCursorPosX(ImGui::GetCursorPosX() + 16.0f);
        ImGui::TextUnformatted("Ready");
        ImGui::SameLine();
        ImGui::TextDisabled("   %s", workspace.m_Doc->Name());
        const u32 selected = ui::SelectedNodeCount(workspace.m_Canvas);
        if (selected > 0)
        {
            ImGui::SameLine();
            ImGui::TextDisabled("   %u selected", selected);
        }
        char right[160];
        const ui::CanvasStats& stats = workspace.m_Canvas.m_Stats;
        std::snprintf
        (
            right,
            sizeof(right),
            "%d%%   %u nodes   %u links   canvas %.2f ms   %.0f fps",
            static_cast<int>(std::lround(workspace.m_Canvas.m_View.m_Zoom * 100.0f)),
            stats.m_NodeCount,
            stats.m_LinkCount,
            static_cast<double>(stats.m_CpuMilliseconds),
            static_cast<double>(workspace.m_FramesPerSecond)
        );
        ImGui::SameLine();
        ImGui::SetCursorPosX(ImGui::GetWindowWidth() - ImGui::CalcTextSize(right).x - 14.0f);
        ImGui::TextDisabled("%s", right);
    }
    ImGui::End();
    ImGui::PopStyleColor();
    ImGui::PopStyleVar();
}

// ---------------------------------------------------------------------------------------------------------------------
// Panels

void DrawLibrary(Workspace& workspace)
{
    if (!ImGui::Begin("Library"))
    {
        ImGui::End();
        return;
    }
    ImGui::SetNextItemWidth(-1.0f);
    ImGui::InputTextWithHint
    (
        "##library_filter",
        "Search nodes...",
        workspace.m_LibraryFilter,
        sizeof(workspace.m_LibraryFilter)
    );
    ImGui::Spacing();
    const std::vector<NodeKind>& kinds = workspace.m_Doc->Kinds();
    const bool filtering = workspace.m_LibraryFilter[0] != '\0';
    static const ui::NodeCategory ORDER[] = { ui::NodeCategory::INPUT,  ui::NodeCategory::TEXTURE, ui::NodeCategory::COLOR,
                                          ui::NodeCategory::VECTOR, ui::NodeCategory::SHADER,  ui::NodeCategory::UTILITY,
                                          ui::NodeCategory::OUTPUT };
    ImGui::BeginChild("##library_list", ImVec2(0, 0), ImGuiChildFlags_None);
    for (ui::NodeCategory category : ORDER)
    {
        u32 count = 0;
        for (const NodeKind& kind : kinds)
        {
            count +=
                (kind.m_Category == category && (!filtering || KindMatches(kind, workspace.m_LibraryFilter))) ? 1u : 0u;
        }
        if (count == 0)
        {
            continue;
        }
        char header[64];
        std::snprintf
        (
            header,
            sizeof(header),
            "      %s  (%u)###cat%d",
            ui::NodeCategoryName(category),
            count,
            static_cast<int>(category)
        );
        if (filtering)
        {
            ImGui::SetNextItemOpen(true, ImGuiCond_Always);
        }
        const bool open = ImGui::TreeNodeEx
        (
            header,
            ImGuiTreeNodeFlags_DefaultOpen | ImGuiTreeNodeFlags_Framed | ImGuiTreeNodeFlags_SpanAvailWidth
        );
        const ImVec2 itemMin = ImGui::GetItemRectMin();
        const f32 midY = (itemMin.y + ImGui::GetItemRectMax().y) * 0.5f;
        ImDrawList* drawList = ImGui::GetWindowDrawList();
        drawList->AddRectFilled
        (
            ImVec2(itemMin.x + 22.0f, midY - 6.0f),
            ImVec2(itemMin.x + 34.0f, midY + 6.0f),
            ui::NodeCategoryColor(category),
            3.0f
        );
        if (!open)
        {
            continue;
        }
        for (u32 i = 0; i < kinds.size(); ++i)
        {
            const NodeKind& kind = kinds[i];
            if (kind.m_Category != category || (filtering && !KindMatches(kind, workspace.m_LibraryFilter)))
            {
                continue;
            }
            ImGui::PushID(static_cast<int>(i));
            const ImVec2 rowMin = ImGui::GetCursorScreenPos();
            const f32 rowWidth = ImGui::GetContentRegionAvail().x;
            if (ImGui::Selectable("##kind", false, ImGuiSelectableFlags_None, ImVec2(0.0f, ROW_HEIGHT - 2.0f)))
            {
                const u32 node = workspace.m_Doc->AddNode(i, workspace.m_GraphCentreWorld);
                SelectOnly(workspace, node);
                WorkspaceLog(workspace, LogLevel::INFO, "Added %s", kind.m_Name);
            }
            if (ImGui::BeginDragDropSource(ImGuiDragDropFlags_SourceAllowNullID))
            {
                ImGui::SetDragDropPayload("NODE_KIND", &i, sizeof(i));
                ImGui::TextUnformatted(kind.m_Name);
                ImGui::EndDragDropSource();
            }
            if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal))
            {
                ImGui::SetTooltip("%s", kind.m_Description);
            }
            ImDrawList* rowDl = ImGui::GetWindowDrawList();
            const f32 cy = rowMin.y + (ROW_HEIGHT - 2.0f) * 0.5f;
            rowDl->AddText
            (
                ImVec2(rowMin.x + 12.0f, cy - ImGui::GetFontSize() * 0.5f),
                ui::ThemeColor(ui::ColorRole::TEXT),
                kind.m_Name
            );
            f32 dotX = rowMin.x + rowWidth - 10.0f;
            for (std::size_t o = kind.m_Outputs.size(); o-- > 0;)
            {
                DrawDot(rowDl, ImVec2(dotX, cy), 3.5f, ui::SocketColor(kind.m_Outputs[o].m_Type));
                dotX -= 11.0f;
            }
            ImGui::PopID();
        }
        ImGui::TreePop();
    }
    ImGui::EndChild();
    ImGui::End();
}

void DrawInspectorSocket(Workspace& workspace, const ui::GraphView& view, u32 socketIndex, bool isInput)
{
    const ui::SocketRow& socket = view.m_Sockets[socketIndex];
    ImGui::PushID(static_cast<int>(socketIndex));
    const ImVec2 p = ImGui::GetCursorScreenPos();
    DrawDot
    (
        ImGui::GetWindowDrawList(),
        ImVec2(p.x + 5.0f, p.y + ImGui::GetFrameHeight() * 0.5f),
        4.5f,
        ui::SocketColor(socket.m_Type)
    );
    ImGui::Dummy(ImVec2(14.0f, 0.0f));
    ImGui::SameLine();
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted(socket.m_Name);
    ImGui::SameLine(ImGui::GetContentRegionAvail().x * 0.42f + 20.0f);
    ImGui::SetNextItemWidth(-1.0f);
    bool linked = false;
    for (const ui::LinkRow& link : view.m_Links)
    {
        linked = linked || link.m_ToSocket == socketIndex;
    }
    if (!isInput)
    {
        ImGui::TextDisabled("%s", ui::SocketTypeName(socket.m_Type));
    }
    else if (linked)
    {
        ImGui::TextDisabled("linked");
    }
    else if (!socket.m_HasValue)
    {
        ImGui::TextDisabled("%s", ui::SocketTypeName(socket.m_Type));
    }
    else if (socket.m_Type == ui::SocketType::COLOR)
    {
        f32 channels[3] = { socket.m_Color.m_Red, socket.m_Color.m_Green, socket.m_Color.m_Blue };
        if (ImGui::ColorEdit3("##c", channels, ImGuiColorEditFlags_NoInputs | ImGuiColorEditFlags_NoLabel))
        {
            workspace.m_Doc->SetSocketColor(socketIndex, { channels[0], channels[1], channels[2], 1.0f });
        }
    }
    else if (socket.m_Type == ui::SocketType::BOOL)
    {
        bool on = socket.m_Value > 0.5f;
        if (ImGui::Checkbox("##b", &on))
        {
            workspace.m_Doc->SetSocketValue(socketIndex, on ? 1.0f : 0.0f);
        }
    }
    else if (socket.m_Type == ui::SocketType::INT)
    {
        int v = static_cast<int>(socket.m_Value);
        if (ImGui::DragInt("##i", &v))
        {
            workspace.m_Doc->SetSocketValue(socketIndex, static_cast<f32>(v));
        }
    }
    else
    {
        f32 v = socket.m_Value;
        if (ImGui::DragFloat("##f", &v, 0.005f, 0.0f, 0.0f, "%.3f"))
        {
            workspace.m_Doc->SetSocketValue(socketIndex, v);
        }
    }
    ImGui::PopID();
}

void DrawInspector(Workspace& workspace)
{
    if (!ImGui::Begin("Inspector"))
    {
        ImGui::End();
        return;
    }
    const ui::GraphView view = workspace.m_Doc->View();
    std::vector<u32> selected;
    SelectedFlags(workspace.m_Canvas, selected);
    if (selected.empty())
    {
        ImGui::Spacing();
        ImGui::TextDisabled("No node selected");
        ImGui::Spacing();
        ImGui::TextWrapped
        (
            "Click a node to edit its inputs here. Drag from a socket onto empty canvas to create a connected node."
        );
        ImGui::End();
        return;
    }
    const u32 node = selected.front();
    const ui::NodeRow& row = view.m_Nodes[node];
    const ui::Fonts& fonts = ui::GetFonts();
    // Title band in the category colour.
    {
        const ImVec2 a = ImGui::GetCursorScreenPos();
        const f32 w = ImGui::GetContentRegionAvail().x;
        ImDrawList* drawList = ImGui::GetWindowDrawList();
        drawList
            ->AddRectFilled(a, ImVec2(a.x + w, a.y + 34.0f), ui::ScaleBrightness(ui::NodeCategoryColor(row.m_Category), 0.9f), 7.0f);
        ImGui::PushFont(fonts.m_Bold, FONT_HEADING);
        drawList->AddText(ImVec2(a.x + 12.0f, a.y + 8.0f), ui::ThemeColor(ui::ColorRole::TEXT), row.m_Title);
        ImGui::PopFont();
        const char* cat = ui::NodeCategoryName(row.m_Category);
        drawList->AddText
        (
            ImVec2(a.x + w - ImGui::CalcTextSize(cat).x - 12.0f, a.y + 9.0f),
            ui::WithAlpha(ui::ThemeColor(ui::ColorRole::TEXT), 170),
            cat
        );
        ImGui::Dummy(ImVec2(w, 38.0f));
    }
    if (selected.size() > 1)
    {
        ImGui::TextDisabled("+ %u more selected", static_cast<unsigned>(selected.size() - 1));
    }
    if (const char* message = workspace.m_Doc->NodeMessage(node))
    {
        ImGui::PushStyleColor(ImGuiCol_Text, ui::ThemeColor(ui::ColorRole::STATUS_ERROR));
        ImGui::TextWrapped("%s", message);
        ImGui::PopStyleColor();
    }
    const u32 kind = workspace.m_Doc->KindOf(node);
    if (kind != ui::INVALID_INDEX)
    {
        ImGui::TextDisabled("%s", workspace.m_Doc->Kinds()[kind].m_Description);
    }
    ImGui::Spacing();
    if (ReflectionAvailable())
    {
        // Generated from the NodeSettings type table (engine/reflect): add a tagged field there and it shows up here.
        const NodeSettings before = ReadNodeSettings(row);
        NodeSettings after = before;
        if (ImGui::CollapsingHeader("Node", ImGuiTreeNodeFlags_DefaultOpen) && DrawNodeSettingsInspector(after))
        {
            ApplyNodeSettings(*workspace.m_Doc, workspace.m_Canvas.m_IsNodeSelected, node, before, after);
        }
    }
    else
    {
        bool preview = (row.m_Flags & ui::NODE_SHOW_PREVIEW) != 0;
        bool bypass = (row.m_Flags & ui::NODE_BYPASSED) != 0;
        bool active = (row.m_Flags & ui::NODE_ACTIVE) != 0;
        if (ImGui::Checkbox("Thumbnail", &preview))
        {
            workspace.m_Doc->ToggleFlag(workspace.m_Canvas.m_IsNodeSelected, ui::NODE_SHOW_PREVIEW);
        }
        ImGui::SameLine();
        if (ImGui::Checkbox("Bypass", &bypass))
        {
            workspace.m_Doc->ToggleFlag(workspace.m_Canvas.m_IsNodeSelected, ui::NODE_BYPASSED);
        }
        ImGui::SameLine();
        if (ImGui::Checkbox("Preview this", &active))
        {
            workspace.m_Doc->SetActive(active ? node : ui::INVALID_INDEX);
        }
    }
    ImGui::Spacing();
    if (row.m_InputCount > 0 && ImGui::CollapsingHeader("Inputs", ImGuiTreeNodeFlags_DefaultOpen))
    {
        for (u32 s = 0; s < row.m_InputCount; ++s)
        {
            DrawInspectorSocket(workspace, view, row.m_FirstSocket + row.m_OutputCount + s, true);
        }
    }
    if (row.m_OutputCount > 0 && ImGui::CollapsingHeader("Outputs", ImGuiTreeNodeFlags_DefaultOpen))
    {
        for (u32 s = 0; s < row.m_OutputCount; ++s)
        {
            DrawInspectorSocket(workspace, view, row.m_FirstSocket + s, false);
        }
    }
    if (ImGui::CollapsingHeader("Compiled term", ImGuiTreeNodeFlags_None))
    {
        ImGui::PushFont(fonts.m_Monospace, 14.0f);
        ImGui::TextDisabled("t%u = %s(", node, row.m_Title);
        ImGui::TextDisabled("  ...)  ; term inspector arrives with the compiler");
        ImGui::PopFont();
    }
    ImGui::End();
}

void DrawViewport(Workspace& workspace)
{
    if (!ImGui::Begin("Viewport"))
    {
        ImGui::End();
        return;
    }
    ViewportSlot& slot = workspace.m_Viewport;
    ImGuiIO& io = ImGui::GetIO();
    const ImVec2 origin = ImGui::GetCursorScreenPos();
    const ImVec2 avail = ImGui::GetContentRegionAvail();
    slot.m_PanelOrigin = ui::Vec2{ origin.x, origin.y };
    slot.m_PanelWidth = static_cast<u32>(std::max(avail.x, 0.0f));
    slot.m_PanelHeight = static_cast<u32>(std::max(avail.y, 0.0f));
    ImDrawList* drawList = ImGui::GetWindowDrawList();
    drawList->AddRectFilled
    (
        origin,
        ImVec2(origin.x + avail.x, origin.y + avail.y),
        ui::ThemeColor(ui::ColorRole::CANVAS_BACKGROUND),
        6.0f
    );
    const char* title = "none";
    if (slot.m_Texture != 0 && slot.m_Width > 0 && slot.m_Height > 0)
    {
        // letterbox: keep the aspect ratio, centre the image
        const f32 scale = std::min(avail.x / static_cast<f32>(slot.m_Width), avail.y / static_cast<f32>(slot.m_Height));
        const ImVec2 size(static_cast<f32>(slot.m_Width) * scale, static_cast<f32>(slot.m_Height) * scale);
        const ImVec2 a(origin.x + (avail.x - size.x) * 0.5f, origin.y + (avail.y - size.y) * 0.5f);
        drawList
            ->AddImage(ImTextureRef(static_cast<ImTextureID>(slot.m_Texture)), a, ImVec2(a.x + size.x, a.y + size.y));
        title = "renderer";
    }
    else
    {
        const ui::GraphView view = workspace.m_Doc->View();
        ui::ColorRgba baseColor = { 0.502f, 0.502f, 0.502f, 1.0f };
        for (const ui::NodeRow& n : view.m_Nodes)
        {
            if (n.m_Flags & ui::NODE_ACTIVE)
            {
                baseColor = n.m_PreviewColor;
                title = n.m_Title;
                break;
            }
        }
        if (const MaterialResult* m = workspace.m_Doc->Material())
        {
            // The material's own surface, evaluated by the CPU interpreter, until the renderer publishes a texture.
            auto encode = [](f32 c)
            {
                return std::pow(std::clamp(c, 0.0f, 1.0f), 1.0f / ui::DISPLAY_GAMMA);
            };
            baseColor = { encode(m->m_BaseColor[0]), encode(m->m_BaseColor[1]), encode(m->m_BaseColor[2]), 1.0f };
            title = m->m_Ok ? "material result" : "material (last good compile)";
        }
        const ImVec2 centre(origin.x + avail.x * 0.5f, origin.y + avail.y * 0.5f);
        const f32 radius = std::max(std::min(avail.x, avail.y) * 0.36f, 10.0f);
        const u32 base = ui::PackColor(baseColor);
        // Lit sphere from stacked discs: dark rim to bright core, drifting toward the light.
        constexpr int STEPS = 28;
        for (int i = 0; i < STEPS; ++i)
        {
            const f32 t = static_cast<f32>(i) / static_cast<f32>(STEPS - 1);
            const f32 r = radius * (1.0f - t * 0.92f);
            const ImVec2 c(centre.x - radius * 0.28f * t, centre.y - radius * 0.32f * t);
            const u32 color = ui::MixColors(ui::ScaleBrightness(base, 0.35f), ui::MixColors(base, ui::PACKED_WHITE, 0.55f), t);
            drawList->AddCircleFilled(c, r, color, 48);
        }
        drawList->AddCircle(centre, radius, ui::WithAlpha(ui::PACKED_BLACK, 90), 64, 1.5f);
        drawList->AddText
        (
            ImVec2(origin.x + 12.0f, origin.y + avail.y - 24.0f),
            ui::WithAlpha(ui::ThemeColor(ui::ColorRole::TEXT_DIMMED), 150),
            "CPU placeholder (no GPU preview available)"
        );
    }
    drawList->AddText(ImVec2(origin.x + 12.0f, origin.y + 10.0f), ui::ThemeColor(ui::ColorRole::TEXT_DIMMED), title);
    if (slot.m_OverlayText[0] != '\0')
    {
        const ImVec2 textSize = ImGui::CalcTextSize(slot.m_OverlayText);
        const ImVec2 box(origin.x + 10.0f, origin.y + 30.0f);
        drawList->AddRectFilled
        (
            box,
            ImVec2(box.x + textSize.x + 14.0f, box.y + textSize.y + 10.0f),
            ui::ThemeColor(ui::ColorRole::OVERLAY_BACKGROUND),
            4.0f
        );
        drawList->AddText(ImVec2(box.x + 7.0f, box.y + 5.0f), ui::ThemeColor(ui::ColorRole::TEXT), slot.m_OverlayText);
    }

    // Input forwarding: one invisible button over the whole panel; button state is kept while a drag leaves the panel.
    ImGui::InvisibleButton
    (
        "##viewport_input",
        ImVec2(std::max(avail.x, 1.0f), std::max(avail.y, 1.0f)),
        ImGuiButtonFlags_MouseButtonLeft | ImGuiButtonFlags_MouseButtonRight | ImGuiButtonFlags_MouseButtonMiddle
    );
    ViewportInput& in = slot.m_Input;
    const bool hovered = ImGui::IsItemHovered();
    in.m_Hovered = hovered;
    in.m_Focused = ImGui::IsWindowFocused();
    in.m_Mouse = ui::Vec2{ io.MousePos.x - origin.x, io.MousePos.y - origin.y };
    in.m_Delta = ui::Vec2{ io.MouseDelta.x, io.MouseDelta.y };
    in.m_Wheel = hovered ? io.MouseWheel : 0.0f;
    constexpr int BUTTONS[3] = { ImGuiMouseButton_Left, ImGuiMouseButton_Right, ImGuiMouseButton_Middle };
    for (int b = 0; b < 3; ++b)
    {
        in.m_Pressed[b] = hovered && ImGui::IsMouseClicked(BUTTONS[b]);
        in.m_Released[b] = ImGui::IsMouseReleased(BUTTONS[b]);
        if (in.m_Pressed[b])
        {
            in.m_Down[b] = true;
        }
        if (!ImGui::IsMouseDown(BUTTONS[b]))
        {
            in.m_Down[b] = false;
        }
    }
    ImGui::End();
}

void DrawLog(Workspace& workspace)
{
    if (!ImGui::Begin("Log"))
    {
        ImGui::End();
        return;
    }
    if (ImGui::SmallButton("Clear"))
    {
        workspace.m_Log.clear();
    }
    ImGui::Separator();
    ImGui::BeginChild("##log_lines", ImVec2(0, 0), ImGuiChildFlags_None);
    ImGui::PushFont(ui::GetFonts().m_Monospace, 14.0f);
    for (const LogLine& line : workspace.m_Log)
    {
        ImGui::PushStyleColor(ImGuiCol_Text, LevelColor(line.m_Level));
        ImGui::Text("%-5s", LEVEL_NAMES[static_cast<u32>(line.m_Level)]);
        ImGui::PopStyleColor();
        ImGui::SameLine();
        ImGui::TextUnformatted(line.m_Text.c_str());
    }
    ImGui::PopFont();
    if (workspace.m_LogScrollToEnd)
    {
        ImGui::SetScrollHereY(1.0f);
        workspace.m_LogScrollToEnd = false;
    }
    ImGui::EndChild();
    ImGui::End();
}

// ---------------------------------------------------------------------------------------------------------------------
// Graph panel: canvas, drag and drop, context menu, event handling

void ApplyCanvasEvents(Workspace& workspace, const ui::GraphView& viewAtDraw)
{
    ui::CanvasEvents& ev = workspace.m_Events;
    IDocument& doc = *workspace.m_Doc;
    ui::CanvasState& canvas = workspace.m_Canvas;
    if (!ev.m_MovedNodes.empty() || !ev.m_MovedFrames.empty())
    {
        doc.MoveSelection(ev.m_MovedNodes, ev.m_MovedFrames, ev.m_MoveDelta);
    }
    std::sort(ev.m_RemovedLinks.begin(), ev.m_RemovedLinks.end(), std::greater<u32>());
    for (u32 link : ev.m_RemovedLinks)
    {
        doc.Disconnect(link);
    }
    for (const ui::LinkRow& c : ev.m_AddedLinks)
    {
        if (doc.Connect(c.m_FromSocket, c.m_ToSocket))
        {
            WorkspaceLog
            (
                workspace,
                LogLevel::INFO,
                "Connected %s -> %s",
                ui::SocketTypeName(viewAtDraw.m_Sockets[c.m_FromSocket].m_Type),
                ui::SocketTypeName(viewAtDraw.m_Sockets[c.m_ToSocket].m_Type)
            );
        }
    }
    if (ev.m_WasLinkDroppedOnEmpty)
    {
        OpenSearch
        (
            workspace,
            ui::ScreenToWorld(canvas.m_View, canvas.m_ScreenOrigin, FromImVec2(ImGui::GetIO().MousePos)),
            ev.m_DroppedLinkSocket
        );
    }
    if (ev.m_WasEmptyDoubleClicked)
    {
        OpenSearch(workspace, ev.m_ClickWorldPosition, ui::INVALID_INDEX);
    }
    if (ev.m_IsAddNodeRequested)
    {
        OpenSearch(workspace, ev.m_ClickWorldPosition, ui::INVALID_INDEX);
    }
    if (ev.m_NewActiveNode != ui::INVALID_INDEX)
    {
        doc.SetActive(ev.m_NewActiveNode);
        WorkspaceLog(workspace, LogLevel::INFO, "Preview shows %s", viewAtDraw.m_Nodes[ev.m_NewActiveNode].m_Title);
    }
    if (ev.m_IsDeleteRequested)
    {
        RunCommand(workspace, Cmd::DELETE_SELECTION);
    }
    if (ev.m_IsBypassRequested)
    {
        RunCommand(workspace, Cmd::BYPASS);
    }
    if (ev.m_IsFrameSelectionRequested)
    {
        RunCommand(workspace, Cmd::FRAME);
    }
    if (ev.m_IsContextMenuRequested)
    {
        workspace.m_ContextOpen = true;
        workspace.m_ContextNode = ev.m_ContextMenuNode;
        workspace.m_ContextWorld = ev.m_ClickWorldPosition;
        ImGui::OpenPopup("##graph_context");
    }
}

void DrawGraph(Workspace& workspace)
{
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
    ImGui::PushStyleColor(ImGuiCol_WindowBg, Vec4(ui::ThemeColor(ui::ColorRole::CANVAS_BACKGROUND)));
    const bool open = ImGui::Begin
    (
        "Graph",
        nullptr,
        ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse | ImGuiWindowFlags_NoNavInputs
    );
    ImGui::PopStyleColor();
    ImGui::PopStyleVar();
    if (!open)
    {
        ImGui::End();
        return;
    }
    const ui::GraphView view = workspace.m_Doc->View();
    ui::DrawCanvas(workspace.m_Canvas, view, workspace.m_CanvasOptions, workspace.m_Events);
    workspace.m_GraphCentreWorld = ScreenToWorld
    (
        workspace.m_Canvas.m_View,
        workspace.m_Canvas.m_ScreenOrigin,
        workspace.m_Canvas.m_ScreenOrigin + workspace.m_Canvas.m_ScreenSize * 0.5f
    );

    if (ImGui::BeginDragDropTarget())
    {
        if (const ImGuiPayload* payload = ImGui::AcceptDragDropPayload("NODE_KIND"))
        {
            u32 kind = 0;
            std::memcpy(&kind, payload->Data, sizeof(kind));
            const ui::Vec2 world =
                ScreenToWorld(workspace.m_Canvas.m_View, workspace.m_Canvas.m_ScreenOrigin, FromImVec2(ImGui::GetIO().MousePos));
            const u32 node = workspace.m_Doc->AddNode(kind, world);
            SelectOnly(workspace, node);
            WorkspaceLog(workspace, LogLevel::INFO, "Added %s", workspace.m_Doc->Kinds()[kind].m_Name);
        }
        ImGui::EndDragDropTarget();
    }
    if (ImGui::BeginPopup("##graph_context"))
    {
        const bool onNode = workspace.m_ContextNode != ui::INVALID_INDEX;
        if (ImGui::MenuItem("Add node...", "Shift+A"))
        {
            OpenSearch(workspace, workspace.m_ContextWorld, ui::INVALID_INDEX);
        }
        ImGui::Separator();
        if (ImGui::MenuItem("Bypass", "M", false, onNode))
        {
            RunCommand(workspace, Cmd::BYPASS);
        }
        if (ImGui::MenuItem("Frame selection", "Ctrl+J", false, onNode))
        {
            RunCommand(workspace, Cmd::FRAME);
        }
        if (ImGui::MenuItem("Preview this node", nullptr, false, onNode))
        {
            workspace.m_Doc->SetActive(workspace.m_ContextNode);
        }
        if (ImGui::MenuItem("Delete", "X", false, onNode))
        {
            RunCommand(workspace, Cmd::DELETE_SELECTION);
        }
        ImGui::EndPopup();
    }
    ApplyCanvasEvents(workspace, view);
    ImGui::End();
}

// ---------------------------------------------------------------------------------------------------------------------
// Popups: add-node search and the command palette

void ConnectNewNode(Workspace& workspace, u32 newNode, u32 fromSocket)
{
    const ui::GraphView view = workspace.m_Doc->View();
    if (fromSocket >= view.m_Sockets.size())
    {
        return;
    }
    const ui::SocketType type = view.m_Sockets[fromSocket].m_Type;
    // Which side did the dragged link start on?
    bool fromOutput = false;
    for (const ui::NodeRow& n : view.m_Nodes)
    {
        if (fromSocket >= n.m_FirstSocket && fromSocket < n.m_FirstSocket + n.m_OutputCount + n.m_InputCount)
        {
            fromOutput = (fromSocket - n.m_FirstSocket) < n.m_OutputCount;
        }
    }
    const ui::NodeRow& fresh = view.m_Nodes[newNode];
    const u32 begin = fromOutput ? fresh.m_OutputCount : 0u;
    const u32 end = fromOutput ? static_cast<u32>(fresh.m_OutputCount) + fresh.m_InputCount : fresh.m_OutputCount;
    for (u32 s = begin; s < end; ++s)
    {
        const u32 candidate = fresh.m_FirstSocket + s;
        const ui::SocketType other = view.m_Sockets[candidate].m_Type;
        if (fromOutput ? ui::AreSocketsCompatible(type, other) : ui::AreSocketsCompatible(other, type))
        {
            if (fromOutput)
            {
                workspace.m_Doc->Connect(fromSocket, candidate);
            }
            else
            {
                workspace.m_Doc->Connect(candidate, fromSocket);
            }
            return;
        }
    }
}

void DrawSearchPopup(Workspace& workspace)
{
    if (!workspace.m_SearchOpen)
    {
        return;
    }
    const ui::GraphView view = workspace.m_Doc->View();
    bool fromOutput = true;
    ui::SocketType linkType = ui::SocketType::FLOAT;
    const bool filterByLink =
        workspace.m_SearchFromSocket != ui::INVALID_INDEX && workspace.m_SearchFromSocket < view.m_Sockets.size();
    if (filterByLink)
    {
        linkType = view.m_Sockets[workspace.m_SearchFromSocket].m_Type;
        for (const ui::NodeRow& n : view.m_Nodes)
        {
            if (workspace.m_SearchFromSocket >= n.m_FirstSocket &&
                workspace.m_SearchFromSocket < n.m_FirstSocket + n.m_OutputCount + n.m_InputCount)
            {
                fromOutput = (workspace.m_SearchFromSocket - n.m_FirstSocket) < n.m_OutputCount;
            }
        }
    }
    const std::vector<NodeKind>& kinds = workspace.m_Doc->Kinds();
    std::vector<u32> hits;
    for (u32 i = 0; i < kinds.size(); ++i)
    {
        if (KindMatches(kinds[i], workspace.m_SearchQuery) &&
            (!filterByLink || KindAcceptsLink(kinds[i], linkType, fromOutput)))
        {
            hits.push_back(i);
        }
    }
    workspace.m_SearchIndex =
        hits.empty() ? 0 : std::clamp(workspace.m_SearchIndex, 0, static_cast<i32>(hits.size()) - 1);

    const ImVec2 mouse = ImGui::GetIO().MousePos;
    if (workspace.m_SearchJustOpened)
    {
        const ImGuiViewport* vp = ImGui::GetMainViewport();
        const bool mouseKnown = mouse.x > -10000.0f;  // headless runs have no mouse position
        ImGui::SetNextWindowPos
        (
            mouseKnown ? ImVec2(mouse.x + 8.0f, mouse.y + 8.0f)
                       : ImVec2(vp->WorkPos.x + vp->WorkSize.x * 0.42f, vp->WorkPos.y + vp->WorkSize.y * 0.25f)
        );
    }
    ImGui::SetNextWindowSize(ImVec2(340.0f, 0.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(8.0f, 8.0f));
    const ImGuiWindowFlags flags = ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize |
                                   ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoSavedSettings |
                                   ImGuiWindowFlags_NoDocking;
    bool keepOpen = true;
    if (ImGui::Begin("##add_node_search", &keepOpen, flags))
    {
        ImGui::PushFont(ui::GetFonts().m_Bold, FONT_HEADING);
        if (filterByLink)
        {
            ImGui::TextColored
            (
                Vec4(ui::SocketColor(linkType)),
                "Add node  (%s %s)",
                ui::SocketTypeName(linkType),
                fromOutput ? "output" : "input"
            );
        }
        else
        {
            ImGui::TextUnformatted("Add node");
        }
        ImGui::PopFont();
        if (workspace.m_SearchJustOpened)
        {
            ImGui::SetKeyboardFocusHere();
        }
        ImGui::SetNextItemWidth(-1.0f);
        if (ImGui::InputTextWithHint
            (
                "##q",
                "Type to search...",
                workspace.m_SearchQuery,
                sizeof(workspace.m_SearchQuery)
            ))
        {
            workspace.m_SearchIndex = 0;
        }
        if (ImGui::IsKeyPressed(ImGuiKey_DownArrow))
        {
            workspace.m_SearchIndex = std::min(workspace.m_SearchIndex + 1, static_cast<i32>(hits.size()) - 1);
        }
        if (ImGui::IsKeyPressed(ImGuiKey_UpArrow))
        {
            workspace.m_SearchIndex = std::max(workspace.m_SearchIndex - 1, 0);
        }
        i32 chosen = -1;
        const u32 first = static_cast<u32>(std::max(workspace.m_SearchIndex - static_cast<i32>(SEARCH_ROWS) + 1, 0));
        for (u32 row = first; row < hits.size() && row < first + SEARCH_ROWS; ++row)
        {
            const NodeKind& kind = kinds[hits[row]];
            ImGui::PushID(static_cast<int>(row));
            const ImVec2 p = ImGui::GetCursorScreenPos();
            if (ImGui::Selectable
                (
                    "##hit",
                    static_cast<i32>(row) == workspace.m_SearchIndex,
                    ImGuiSelectableFlags_None,
                    ImVec2(0.0f, ROW_HEIGHT - 2.0f)
                ))
            {
                chosen = static_cast<i32>(row);
            }
            ImDrawList* drawList = ImGui::GetWindowDrawList();
            const f32 cy = p.y + (ROW_HEIGHT - 2.0f) * 0.5f;
            drawList->AddRectFilled
            (
                ImVec2(p.x + 6.0f, cy - 5.0f),
                ImVec2(p.x + 16.0f, cy + 5.0f),
                ui::NodeCategoryColor(kind.m_Category),
                3.0f
            );
            drawList->AddText
            (
                ImVec2(p.x + 26.0f, cy - ImGui::GetFontSize() * 0.5f),
                ui::ThemeColor(ui::ColorRole::TEXT),
                kind.m_Name
            );
            const char* cat = ui::NodeCategoryName(kind.m_Category);
            drawList->AddText
            (
                ImVec2
                (
                    p.x + ImGui::GetContentRegionAvail().x - ImGui::CalcTextSize(cat).x - 6.0f,
                    cy - ImGui::GetFontSize() * 0.5f
                ),
                ui::ThemeColor(ui::ColorRole::TEXT_DIMMED),
                cat
            );
            ImGui::PopID();
        }
        if (hits.empty())
        {
            ImGui::TextDisabled("No matching node");
        }
        if (ImGui::IsKeyPressed(ImGuiKey_Enter) && !hits.empty())
        {
            chosen = workspace.m_SearchIndex;
        }
        if (chosen >= 0)
        {
            const u32 kindIndex = hits[static_cast<u32>(chosen)];
            ui::Vec2 pos = workspace.m_SearchWorld;
            pos.y -= 20.0f;
            if (filterByLink && !fromOutput)
            {
                pos.x -= ui::NODE_WIDTH;
            }
            const u32 node = workspace.m_Doc->AddNode(kindIndex, pos);
            if (filterByLink)
            {
                ConnectNewNode(workspace, node, workspace.m_SearchFromSocket);
            }
            SelectOnly(workspace, node);
            WorkspaceLog(workspace, LogLevel::INFO, "Added %s", kinds[kindIndex].m_Name);
            keepOpen = false;
        }
        if (ImGui::IsKeyPressed(ImGuiKey_Escape))
        {
            keepOpen = false;
        }
        if (!workspace.m_SearchJustOpened && !ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows))
        {
            keepOpen = false;
        }
    }
    ImGui::End();
    ImGui::PopStyleVar();
    workspace.m_SearchJustOpened = false;
    workspace.m_SearchOpen = keepOpen;
}

void DrawPalette(Workspace& workspace)
{
    if (!workspace.m_PaletteOpen)
    {
        return;
    }
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos
    (
        ImVec2(vp->WorkPos.x + vp->WorkSize.x * 0.5f, vp->WorkPos.y + vp->WorkSize.y * 0.14f),
        ImGuiCond_Always,
        ImVec2(0.5f, 0.0f)
    );
    ImGui::SetNextWindowSize(ImVec2(PALETTE_WIDTH, 0.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(10.0f, 10.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 12.0f);
    ImGui::PushStyleColor(ImGuiCol_Border, Vec4(ui::ThemeColor(ui::ColorRole::ACCENT)));
    const ImGuiWindowFlags flags = ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize |
                                   ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoSavedSettings |
                                   ImGuiWindowFlags_NoDocking | ImGuiWindowFlags_NoMove;
    bool keepOpen = true;
    if (ImGui::Begin("##command_palette", &keepOpen, flags))
    {
        std::vector<u32> hits;
        for (u32 i = 0; i < sizeof(COMMANDS) / sizeof(COMMANDS[0]); ++i)
        {
            if (ContainsNoCase(COMMANDS[i].m_Name, workspace.m_PaletteQuery))
            {
                hits.push_back(i);
            }
        }
        workspace.m_PaletteIndex =
            hits.empty() ? 0 : std::clamp(workspace.m_PaletteIndex, 0, static_cast<i32>(hits.size()) - 1);
        if (workspace.m_PaletteJustOpened)
        {
            ImGui::SetKeyboardFocusHere();
        }
        ImGui::PushFont(ui::GetFonts().m_Regular, 18.0f);
        ImGui::SetNextItemWidth(-1.0f);
        if (ImGui::InputTextWithHint
            (
                "##pq",
                "Type a command...",
                workspace.m_PaletteQuery,
                sizeof(workspace.m_PaletteQuery)
            ))
        {
            workspace.m_PaletteIndex = 0;
        }
        ImGui::PopFont();
        if (ImGui::IsKeyPressed(ImGuiKey_DownArrow))
        {
            workspace.m_PaletteIndex = std::min(workspace.m_PaletteIndex + 1, static_cast<i32>(hits.size()) - 1);
        }
        if (ImGui::IsKeyPressed(ImGuiKey_UpArrow))
        {
            workspace.m_PaletteIndex = std::max(workspace.m_PaletteIndex - 1, 0);
        }
        i32 chosen = -1;
        const u32 maxRows = 12;
        const u32 first = static_cast<u32>(std::max(workspace.m_PaletteIndex - static_cast<i32>(maxRows) + 1, 0));
        for (u32 row = first; row < hits.size() && row < first + maxRows; ++row)
        {
            const CommandInfo& info = COMMANDS[hits[row]];
            const bool enabled = CommandEnabled(workspace, info.m_Id);
            ImGui::PushID(static_cast<int>(row));
            const ImVec2 p = ImGui::GetCursorScreenPos();
            if (ImGui::Selectable
                (
                    "##cmd",
                    static_cast<i32>(row) == workspace.m_PaletteIndex,
                    ImGuiSelectableFlags_None,
                    ImVec2(0.0f, ROW_HEIGHT)
                ) &&
                enabled)
            {
                chosen = static_cast<i32>(row);
            }
            ImDrawList* drawList = ImGui::GetWindowDrawList();
            const f32 cy = p.y + ROW_HEIGHT * 0.5f - ImGui::GetFontSize() * 0.5f;
            const u32 textColor =
                enabled ? ui::ThemeColor(ui::ColorRole::TEXT) : ui::WithAlpha(ui::ThemeColor(ui::ColorRole::TEXT_DIMMED), 110);
            drawList->AddText(ImVec2(p.x + 10.0f, cy), textColor, info.m_Name);
            if (info.m_Shortcut[0])
            {
                const f32 w = ImGui::CalcTextSize(info.m_Shortcut).x;
                const ImVec2 a(p.x + ImGui::GetContentRegionAvail().x - w - 16.0f, cy - 2.0f);
                drawList->AddRectFilled
                (
                    a,
                    ImVec2(a.x + w + 12.0f, a.y + ImGui::GetFontSize() + 4.0f),
                    ui::ThemeColor(ui::ColorRole::WIDGET_BACKGROUND),
                    5.0f
                );
                drawList->AddText(ImVec2(a.x + 6.0f, cy), ui::ThemeColor(ui::ColorRole::TEXT_DIMMED), info.m_Shortcut);
            }
            ImGui::PopID();
        }
        if (hits.empty())
        {
            ImGui::TextDisabled("No matching command");
        }
        if (ImGui::IsKeyPressed(ImGuiKey_Enter) && !hits.empty() &&
            CommandEnabled(workspace, COMMANDS[hits[static_cast<u32>(workspace.m_PaletteIndex)]].m_Id))
        {
            chosen = workspace.m_PaletteIndex;
        }
        if (chosen >= 0)
        {
            RunCommand(workspace, COMMANDS[hits[static_cast<u32>(chosen)]].m_Id);
            keepOpen = false;
        }
        if (ImGui::IsKeyPressed(ImGuiKey_Escape) ||
            (!workspace.m_PaletteJustOpened && !ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows)))
        {
            keepOpen = false;
        }
    }
    ImGui::End();
    ImGui::PopStyleColor();
    ImGui::PopStyleVar(2);
    workspace.m_PaletteJustOpened = false;
    workspace.m_PaletteOpen = keepOpen;
}

void HandleGlobalShortcuts(Workspace& workspace)
{
    ImGuiIO& io = ImGui::GetIO();
    if (io.WantTextInput)
    {
        return;
    }
    if (io.KeyCtrl && ImGui::IsKeyPressed(ImGuiKey_Z, false))
    {
        RunCommand(workspace, io.KeyShift ? Cmd::REDO : Cmd::UNDO);
    }
    if (io.KeyCtrl && ImGui::IsKeyPressed(ImGuiKey_Y, false))
    {
        RunCommand(workspace, Cmd::REDO);
    }
    if (io.KeyCtrl && ImGui::IsKeyPressed(ImGuiKey_P, false))
    {
        workspace.m_PaletteOpen = true;
        workspace.m_PaletteJustOpened = true;
        workspace.m_PaletteQuery[0] = '\0';
        workspace.m_PaletteIndex = 0;
    }
}

// Selection and view requests from the command line, applied once the canvas knows its size (second frame).
void ApplyStartup(Workspace& workspace)
{
    const ui::GraphView view = workspace.m_Doc->View();
    workspace.m_Canvas.m_IsNodeSelected.assign(view.m_Nodes.size(), 0);
    workspace.m_Canvas.m_IsFrameSelected.assign(view.m_Frames.size(), 0);
    const char* s = workspace.m_Options.m_Select;
    while (*s)
    {
        char* end = nullptr;
        const long index = std::strtol(s, &end, 10);
        if (end == s)
        {
            break;
        }
        if (index >= 0 && static_cast<std::size_t>(index) < view.m_Nodes.size())
        {
            workspace.m_Canvas.m_IsNodeSelected[static_cast<std::size_t>(index)] = 1;
        }
        s = (*end == ',') ? end + 1 : end;
    }
    if (workspace.m_Options.m_HaveZoom && workspace.m_Canvas.m_ScreenSize.x > 1.0f)
    {
        ui::ComputeLayout(workspace.m_Canvas, view);
        ui::Vec2 target = ui::RectCenter(workspace.m_Canvas.m_Bounds);
        if (workspace.m_Options.m_Focus >= 0 &&
            static_cast<std::size_t>(workspace.m_Options.m_Focus) < view.m_Nodes.size())
        {
            target = ui::RectCenter
            (
                workspace.m_Canvas.m_NodeLayouts[static_cast<std::size_t>(workspace.m_Options.m_Focus)].m_Rect
            );
        }
        workspace.m_Canvas.m_View.m_Zoom = workspace.m_Options.m_Zoom;
        workspace.m_Canvas.m_View = ui::CenterViewOn(workspace.m_Canvas.m_View, workspace.m_Canvas.m_ScreenSize, target);
        workspace.m_Canvas.m_IsFitPending = false;
    }
    if (std::strcmp(workspace.m_Options.m_Open, "framegraph") == 0)
    {
        ImGui::SetWindowFocus("Frame Graph");
    }
    else if (std::strncmp(workspace.m_Options.m_Open, "model-viewer", 12) == 0)
    {
        workspace.m_ModelViewer.m_Request.m_UseGraphMaterial =
            std::strcmp(workspace.m_Options.m_Open, "model-viewer-graph") == 0;
        ImGui::SetWindowFocus("Model Viewer");
    }
    else if (std::strncmp(workspace.m_Options.m_Open, "stress", 6) == 0)
    {
        workspace.m_Stress.m_View = std::strcmp(workspace.m_Options.m_Open, "stress-3d") == 0 ? 1 : 0;
        workspace.m_Stress.m_ToViewport = std::strcmp(workspace.m_Options.m_Open, "stress-viewport") == 0;
        ImGui::SetWindowFocus("Renderer Stress");
    }
    else if (std::strcmp(workspace.m_Options.m_Open, "palette") == 0)
    {
        workspace.m_PaletteOpen = true;
        workspace.m_PaletteJustOpened = true;
    }
    else if (std::strcmp(workspace.m_Options.m_Open, "search") == 0)
    {
        OpenSearch(workspace, workspace.m_GraphCentreWorld, ui::INVALID_INDEX);
        std::snprintf(workspace.m_SearchQuery, sizeof(workspace.m_SearchQuery), "%s", "tex");
    }
}
}  // namespace

void WorkspaceLog(Workspace& workspace, LogLevel level, const char* format, ...)
{
    char text[256];
    std::va_list args;
    va_start(args, format);
    std::vsnprintf(text, sizeof(text), format, args);
    va_end(args);
    if (workspace.m_Log.size() >= LOG_CAPACITY)
    {
        workspace.m_Log.erase(workspace.m_Log.begin());
    }
    workspace.m_Log.push_back({ level, text });
    workspace.m_LogScrollToEnd = true;
}

void LoadScene(Workspace& workspace, const char* name)
{
    std::unique_ptr<IDocument> doc = MakeScene(name);
    if (!doc)
    {
        WorkspaceLog(workspace, LogLevel::ERR, "Unknown scene '%s'", name);
        return;
    }
    workspace.m_Doc = std::move(doc);
    workspace.m_Canvas.m_IsNodeSelected.clear();
    workspace.m_Canvas.m_IsFrameSelected.clear();
    workspace.m_Canvas.m_IsFitPending = true;
    workspace.m_Canvas.m_InitialMinZoom =
        std::strcmp(name, "stress") == 0 ? 0.0f : INITIAL_MIN_ZOOM;  // stress opens zoomed out
    workspace.m_Canvas.m_DragKind = ui::DragKind::NONE;
    const ui::GraphView view = workspace.m_Doc->View();
    WorkspaceLog
    (
        workspace,
        LogLevel::OK,
        "Scene '%s' loaded: %u nodes, %u links, %u frames",
        name,
        static_cast<unsigned>(view.m_Nodes.size()),
        static_cast<unsigned>(view.m_Links.size()),
        static_cast<unsigned>(view.m_Frames.size())
    );
}

void InitWorkspace(Workspace& workspace, const WorkspaceOptions& options)
{
    workspace.m_Options = options;
    workspace.m_ResetLayout = options.m_ResetLayout;
    WorkspaceLog(workspace, LogLevel::INFO, "PrismLab editor started");
    WorkspaceLog
    (
        workspace,
        LogLevel::INFO,
        "Document: engine::graph with a UI sidecar (undo through graph command groups)"
    );
    WorkspaceLog
    (
        workspace,
        LogLevel::INFO,
        "Viewport: live GPU preview when a GPU and DXC are available, else a CPU placeholder"
    );
    SetFrameGraph(workspace.m_FrameGraph, MakeDemoFrameGraph(), false);
    if (RegisterEditorReflection())
    {
        WorkspaceLog(workspace, LogLevel::OK, "Inspector: generated from engine/reflect type tables");
    }
    else
    {
        WorkspaceLog(workspace, LogLevel::WARN, "Inspector: reflection not built in, using the hand-written panel");
    }
    LoadScene(workspace, options.m_Scene);
    if (!workspace.m_Doc)
    {
        LoadScene(workspace, "material");
    }
    if (!workspace.m_Doc)
    {
        LoadScene(workspace, "material");
    }
}

void DrawWorkspace(Workspace& workspace, f32 framesPerSecond)
{
    PROFILE_ZONE("DrawWorkspace");
    workspace.m_FramesPerSecond = framesPerSecond;
    if (!workspace.m_PendingScene.empty())
    {
        LoadScene(workspace, workspace.m_PendingScene.c_str());
        workspace.m_PendingScene.clear();
    }
    workspace.m_Doc->Update();
    if (const MaterialResult* m = workspace.m_Doc->Material())
    {
        if (m->m_Version != workspace.m_LastCompileVersion || m->m_ErrorCount != workspace.m_LastErrorCount)
        {
            if (m->m_Ok)
            {
                WorkspaceLog
                (
                    workspace,
                    LogLevel::OK,
                    "Compiled material: %u instructions, %.2f ms",
                    m->m_InstructionCount,
                    static_cast<double>(m->m_CompileMillis)
                );
            }
            else if (m->m_ErrorCount > 0)
            {
                WorkspaceLog
                (
                    workspace,
                    LogLevel::ERR,
                    "Material does not compile: %u diagnostic(s), showing the last good result",
                    m->m_ErrorCount
                );
            }
            workspace.m_LastCompileVersion = m->m_Version;
            workspace.m_LastErrorCount = m->m_ErrorCount;
        }
    }
    DrawMenuBar(workspace);
    DrawStatusBar(workspace);

    const ImGuiViewport* viewport = ImGui::GetMainViewport();
    const ImGuiID dockspace = ImGui::GetID("PrismLabDock");
    const bool firstRun = ImGui::DockBuilderGetNode(dockspace) == nullptr;
    if (firstRun || workspace.m_ResetLayout)
    {
        // `--open framegraph` gives the bottom dock most of the height so the plan is readable
        BuildDefaultLayout
        (
            dockspace,
            viewport,
            std::strcmp(workspace.m_Options.m_Open, "framegraph") == 0 ||
                    std::strncmp(workspace.m_Options.m_Open, "stress", 6) == 0
                ? DOCK_BOTTOM_FRACTION_WIDE
                : DOCK_BOTTOM_FRACTION
        );
        workspace.m_ResetLayout = false;
    }
    ImGui::DockSpaceOverViewport(dockspace, viewport);

    if (workspace.m_FrameIndex < 3 && !workspace.m_Options.m_HaveZoom)
    {
        workspace.m_Canvas.m_IsFitPending =
            true;  // the dock layout settles over the first frames: fit again with the final size
    }
    DrawGraph(workspace);
    DrawLibrary(workspace);
    DrawInspector(workspace);
    DrawViewport(workspace);
    DrawLog(workspace);
    DrawFrameGraphPanel(workspace.m_FrameGraph);
    DrawStressPanel(workspace.m_Stress);
    workspace.m_ModelViewer.m_HaveGraphMaterial = workspace.m_Doc->Material() != nullptr;
    DrawModelViewerPanel(workspace.m_ModelViewer);
    HandleGlobalShortcuts(workspace);
    if (!workspace.m_StartupApplied && workspace.m_FrameIndex >= 3)
    {
        ApplyStartup(workspace);
        workspace.m_StartupApplied = true;
    }
    DrawSearchPopup(workspace);
    DrawPalette(workspace);
    ++workspace.m_FrameIndex;
}
}  // namespace editor
