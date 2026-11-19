// source/editor/SelfTest.cpp
// Scripted interaction test: injects mouse and key events into ImGui's input queue and checks the editor state afterwards.
#include <cmath>
#include <cstdio>
#include <string>

#include <editor/SelfTest.h>
#include <reflect/Registry.h>
#include <scene/SceneJson.h>
#include <ui/Canvas.h>

#include "imgui.h"

namespace
{
using namespace editor;

constexpr i32 WARMUP_FRAMES = 6;  // the dock layout settles and the canvas fits during the first frames
constexpr i32 DRAG_STEPS = 6;
constexpr i32 DRAG_FRAMES = DRAG_STEPS + 4;
constexpr f32 TOLERANCE_PIXELS = 1.5f;
constexpr u32 SCENE_VALUE_NODE = 7;  // material scene: Value
constexpr u32 SCENE_PRINCIPLED_NODE = 8;
constexpr u32 SCENE_MIX_NODE = 6;

struct TestContext
{
    Workspace& m_Workspace;
    ImGuiIO& m_Io;
};

// Memory shared between the input phase and the check of one test.
struct CaseMemory
{
    ui::Vec2 m_From;  // drag endpoints, fixed when the drag starts (a dragged node moves its own header)
    ui::Vec2 m_To;
    ui::Vec2 m_WorldPoint;
    ui::Vec2 m_Pan;
    ui::Vec2 m_NodePosition;
    f32 m_Zoom = 1.0f;
    size_t m_LinkCount = 0;
    size_t m_NodeCount = 0;
    u32 m_SelectedCount = 0;
};
CaseMemory g_CaseMemory;

ui::Vec2 ToScreen(const TestContext& context, ui::Vec2 world)
{
    return ui::WorldToScreen(context.m_Workspace.m_Canvas.m_View, context.m_Workspace.m_Canvas.m_ScreenOrigin, world);
}

ui::Vec2 NodeHeaderPoint(const TestContext& context, u32 node)
{
    const ui::Rect& nodeRect = context.m_Workspace.m_Canvas.m_NodeLayouts[node].m_Rect;
    return ToScreen(context, { nodeRect.min.x + 70.0f, nodeRect.min.y + ui::NODE_HEADER_HEIGHT * 0.5f });
}

ui::Vec2 SocketPoint(const TestContext& context, u32 socket)
{
    return ToScreen(context, context.m_Workspace.m_Canvas.m_SocketPositions[socket]);
}

ui::Vec2 MousePoint(const TestContext& context)
{
    return { context.m_Io.MousePos.x, context.m_Io.MousePos.y };
}

ui::Vec2 CanvasCenter(const TestContext& context)
{
    return context.m_Workspace.m_Canvas.m_ScreenOrigin + context.m_Workspace.m_Canvas.m_ScreenSize * 0.5f;
}

void MoveMouse(TestContext& context, ui::Vec2 point)
{
    context.m_Io.AddMousePosEvent(point.x, point.y);
}

// A scripted drag over DRAG_FRAMES frames: t0 move there, t1 press, t2.. move in steps, then release.
void Drag(TestContext& context, i32 caseFrame, int button, ui::Vec2 from, ui::Vec2 to)
{
    if (caseFrame == 0)
    {
        MoveMouse(context, from);
    }
    else if (caseFrame == 1)
    {
        context.m_Io.AddMouseButtonEvent(button, true);
    }
    else if (caseFrame >= 2 && caseFrame < 2 + DRAG_STEPS)
    {
        const f32 progress = static_cast<f32>(caseFrame - 1) / static_cast<f32>(DRAG_STEPS);
        MoveMouse(context, from + (to - from) * progress);
    }
    else if (caseFrame == 2 + DRAG_STEPS)
    {
        context.m_Io.AddMouseButtonEvent(button, false);
    }
}

// A screen point inside the canvas that hits no node, frame or overlay.
ui::Vec2 FindEmptyPoint(const TestContext& context)
{
    const ui::CanvasState& canvas = context.m_Workspace.m_Canvas;
    const ui::GraphView view = context.m_Workspace.m_Document->View();
    for (f32 fy = 0.1f; fy < 0.9f; fy += 0.05f)
    {
        for (f32 fx = 0.1f; fx < 0.7f; fx += 0.05f)
        {
            const ui::Vec2 screenPoint =
                canvas.m_ScreenOrigin + ui::Vec2{ canvas.m_ScreenSize.x * fx, canvas.m_ScreenSize.y * fy };
            const ui::Vec2 worldPoint = ui::ScreenToWorld(canvas.m_View, canvas.m_ScreenOrigin, screenPoint);
            if (ui::HitTestNode(canvas, view, worldPoint) == ui::INVALID_INDEX &&
                ui::HitTestFrameHeader(view, worldPoint) == ui::INVALID_INDEX &&
                ui::HitTestSocket(canvas, view, worldPoint, 40.0f) == ui::INVALID_INDEX)
            {
                bool insideFrame = false;
                for (const ui::FrameRow& f : view.m_Frames)
                {
                    insideFrame = insideFrame || ui::ContainsPoint(ui::MakeRect(f.m_Position, f.m_Size), worldPoint);
                }
                if (!insideFrame)
                {
                    return screenPoint;
                }
            }
        }
    }
    return CanvasCenter(context);
}

size_t NodeCount(const TestContext& context)
{
    return context.m_Workspace.m_Document->View().m_Nodes.size();
}
size_t LinkCount(const TestContext& context)
{
    return context.m_Workspace.m_Document->View().m_Links.size();
}

bool IsNear(f32 a, f32 b, f32 tolerance)
{
    return std::fabs(a - b) <= tolerance;
}

struct SelfTestCase
{
    const char* m_Name;
    i32 m_FrameCount;
    void (*m_Pre)(TestContext&, i32);
    bool (*m_Post)(TestContext&);
};

void FitViewOnFirstFrame(TestContext& context, i32 caseFrame)
{
    if (caseFrame == 0)
    {
        ui::FitView(context.m_Workspace.m_Canvas, context.m_Workspace.m_Document->View(), false);
        ui::ClearSelection(context.m_Workspace.m_Canvas);
    }
}

// Zoomed view on the right half of the material graph (sockets need a zoom above the detail threshold).
void ZoomViewOnFirstFrame(TestContext& context, i32 caseFrame)
{
    if (caseFrame == 0)
    {
        ui::CanvasState& canvas = context.m_Workspace.m_Canvas;
        canvas.m_View.m_Zoom = 0.8f;
        canvas.m_View = ui::CenterViewOn(canvas.m_View, canvas.m_ScreenSize, { 1560.0f, 200.0f });
        ui::ClearSelection(canvas);
    }
}

// ---- cases ---------------------------------------------------------------------------------------------------------

void PreWheel(TestContext& context, i32 caseFrame)
{
    FitViewOnFirstFrame(context, caseFrame);
    if (caseFrame == 1)
    {
        MoveMouse(context, CanvasCenter(context) + ui::Vec2{ 120.0f, 60.0f });
    }
    if (caseFrame == 2)
    {
        const ui::CanvasState& canvas = context.m_Workspace.m_Canvas;
        g_CaseMemory.m_WorldPoint = ui::ScreenToWorld(canvas.m_View, canvas.m_ScreenOrigin, MousePoint(context));
        g_CaseMemory.m_Zoom = canvas.m_View.m_Zoom;
        context.m_Io.AddMouseWheelEvent(0.0f, 3.0f);
    }
}

bool PostWheel(TestContext& context)
{
    const ui::CanvasState& canvas = context.m_Workspace.m_Canvas;
    const ui::Vec2 after = ui::ScreenToWorld(canvas.m_View, canvas.m_ScreenOrigin, MousePoint(context));
    return IsNear(after.x, g_CaseMemory.m_WorldPoint.x, 0.05f) && IsNear(after.y, g_CaseMemory.m_WorldPoint.y, 0.05f) &&
           canvas.m_View.m_Zoom > g_CaseMemory.m_Zoom * 1.2f;
}

void PrePan(TestContext& context, i32 caseFrame)
{
    FitViewOnFirstFrame(context, caseFrame);
    if (caseFrame == 1)
    {
        g_CaseMemory.m_Pan = context.m_Workspace.m_Canvas.m_View.m_Pan;
    }
    if (caseFrame == 1)
    {
        g_CaseMemory.m_From = FindEmptyPoint(context);
        g_CaseMemory.m_To = g_CaseMemory.m_From + ui::Vec2{ 90.0f, 45.0f };
    }
    if (caseFrame >= 1)
    {
        Drag(context, caseFrame - 1, ImGuiMouseButton_Middle, g_CaseMemory.m_From, g_CaseMemory.m_To);
    }
}

bool PostPan(TestContext& context)
{
    const ui::CanvasState& canvas = context.m_Workspace.m_Canvas;
    const f32 zoom = canvas.m_View.m_Zoom;
    return IsNear(canvas.m_View.m_Pan.x, g_CaseMemory.m_Pan.x - 90.0f / zoom, 1.0f / zoom + 0.5f) &&
           IsNear(canvas.m_View.m_Pan.y, g_CaseMemory.m_Pan.y - 45.0f / zoom, 1.0f / zoom + 0.5f);
}

void PreMoveNode(TestContext& context, i32 caseFrame)
{
    ZoomViewOnFirstFrame(context, caseFrame);
    if (caseFrame == 1)
    {
        g_CaseMemory.m_NodePosition = context.m_Workspace.m_Document->View().m_Nodes[SCENE_MIX_NODE].m_Position;
        g_CaseMemory.m_Zoom = context.m_Workspace.m_Canvas.m_View.m_Zoom;
        g_CaseMemory.m_From = NodeHeaderPoint(context, SCENE_MIX_NODE);
        g_CaseMemory.m_To = g_CaseMemory.m_From + ui::Vec2{ 60.0f, 36.0f };
    }
    if (caseFrame >= 1)
    {
        Drag(context, caseFrame - 1, ImGuiMouseButton_Left, g_CaseMemory.m_From, g_CaseMemory.m_To);
    }
}

bool PostMoveNode(TestContext& context)
{
    const ui::Vec2 nodePosition = context.m_Workspace.m_Document->View().m_Nodes[SCENE_MIX_NODE].m_Position;
    const f32 z = g_CaseMemory.m_Zoom;
    const bool moved = IsNear(nodePosition.x - g_CaseMemory.m_NodePosition.x, 60.0f / z, TOLERANCE_PIXELS / z) &&
                       IsNear(nodePosition.y - g_CaseMemory.m_NodePosition.y, 36.0f / z, TOLERANCE_PIXELS / z);
    const bool oneUndoStep =
        context.m_Workspace.m_Document->CanUndo() && std::string(context.m_Workspace.m_Document->UndoLabel()) == "Move";
    context.m_Workspace.m_Document->Undo();
    const ui::Vec2 undone = context.m_Workspace.m_Document->View().m_Nodes[SCENE_MIX_NODE].m_Position;
    return moved && oneUndoStep && undone == g_CaseMemory.m_NodePosition;
}

void PreConnect(TestContext& context, i32 caseFrame)
{
    ZoomViewOnFirstFrame(context, caseFrame);
    if (caseFrame == 1)
    {
        g_CaseMemory.m_LinkCount = LinkCount(context);
        const ui::GraphView view = context.m_Workspace.m_Document->View();
        const u32 from = view.m_Nodes[SCENE_VALUE_NODE].m_FirstSocket;  // Value output (float)
        const ui::NodeRow& principled = view.m_Nodes[SCENE_PRINCIPLED_NODE];
        const u32 to = principled.m_FirstSocket + principled.m_OutputCount + 1;  // Metallic input (float)
        g_CaseMemory.m_From = SocketPoint(context, from);
        g_CaseMemory.m_To = SocketPoint(context, to);
    }
    if (caseFrame >= 1)
    {
        Drag(context, caseFrame - 1, ImGuiMouseButton_Left, g_CaseMemory.m_From, g_CaseMemory.m_To);
    }
}

bool PostConnect(TestContext& context)
{
    const ui::GraphView view = context.m_Workspace.m_Document->View();
    const ui::NodeRow& p = view.m_Nodes[SCENE_PRINCIPLED_NODE];
    const u32 metallic = p.m_FirstSocket + p.m_OutputCount + 1;
    bool found = false;
    for (const ui::LinkRow& l : view.m_Links)
    {
        found = found || (l.m_ToSocket == metallic && l.m_FromSocket == view.m_Nodes[SCENE_VALUE_NODE].m_FirstSocket);
    }
    return found && view.m_Links.size() == g_CaseMemory.m_LinkCount + 1;
}

void PreRejectIncompatible(TestContext& context, i32 caseFrame)
{
    ZoomViewOnFirstFrame(context, caseFrame);
    if (caseFrame == 1)
    {
        g_CaseMemory.m_LinkCount = LinkCount(context);
        const ui::GraphView view = context.m_Workspace.m_Document->View();
        const u32 from = view.m_Nodes[SCENE_VALUE_NODE].m_FirstSocket;  // Value output (float)
        const u32 shaderInput = view.m_Nodes[10].m_FirstSocket;  // Material Output: Surface (shader)
        g_CaseMemory.m_From = SocketPoint(context, from);
        g_CaseMemory.m_To = SocketPoint(context, shaderInput);
    }
    if (caseFrame >= 1)
    {
        Drag(context, caseFrame - 1, ImGuiMouseButton_Left, g_CaseMemory.m_From, g_CaseMemory.m_To);
    }
}

bool PostRejectIncompatible(TestContext& context)
{
    return LinkCount(context) == g_CaseMemory.m_LinkCount && !context.m_Workspace.m_IsSearchOpen;
}

void PreDropOnEmpty(TestContext& context, i32 caseFrame)
{
    ZoomViewOnFirstFrame(context, caseFrame);
    if (caseFrame == 1)
    {
        g_CaseMemory.m_LinkCount = LinkCount(context);
        const ui::GraphView view = context.m_Workspace.m_Document->View();
        const ui::NodeRow& p = view.m_Nodes[SCENE_PRINCIPLED_NODE];
        const u32 baseColor = p.m_FirstSocket + p.m_OutputCount;  // linked from Mix Color: dragging picks the link up
        g_CaseMemory.m_From = SocketPoint(context, baseColor);
        g_CaseMemory.m_To = FindEmptyPoint(context);
    }
    if (caseFrame >= 1)
    {
        Drag(context, caseFrame - 1, ImGuiMouseButton_Left, g_CaseMemory.m_From, g_CaseMemory.m_To);
    }
}

bool PostDropOnEmpty(TestContext& context)
{
    // The picked-up link is removed and the add-node search opens, filtered by the dragged colour link.
    return LinkCount(context) == g_CaseMemory.m_LinkCount - 1 && context.m_Workspace.m_IsSearchOpen &&
           context.m_Workspace.m_SearchFromSocket != ui::INVALID_INDEX;
}

void PreEscape(TestContext& context, i32 caseFrame)
{
    if (caseFrame == 1)
    {
        context.m_Io.AddKeyEvent(ImGuiKey_Escape, true);
    }
    if (caseFrame == 2)
    {
        context.m_Io.AddKeyEvent(ImGuiKey_Escape, false);
    }
}

bool PostEscape(TestContext& context)
{
    return !context.m_Workspace.m_IsSearchOpen;
}

void PreBoxSelect(TestContext& context, i32 caseFrame)
{
    FitViewOnFirstFrame(context, caseFrame);
    if (caseFrame == 1)
    {
        const ui::CanvasState& canvas = context.m_Workspace.m_Canvas;
        const ui::Rect both = ui::RectUnion(canvas.m_NodeLayouts[0].m_Rect, canvas.m_NodeLayouts[1].m_Rect);
        g_CaseMemory.m_From = ToScreen(context, { both.min.x - 14.0f, both.min.y - 14.0f });
        g_CaseMemory.m_To = ToScreen(context, { both.max.x + 6.0f, both.max.y + 6.0f });
    }
    if (caseFrame >= 1)
    {
        Drag(context, caseFrame - 1, ImGuiMouseButton_Left, g_CaseMemory.m_From, g_CaseMemory.m_To);
    }
}

bool PostBoxSelect(TestContext& context)
{
    const ui::CanvasState& canvas = context.m_Workspace.m_Canvas;
    g_CaseMemory.m_SelectedCount = ui::SelectedNodeCount(canvas);
    g_CaseMemory.m_NodeCount = NodeCount(context);
    return canvas.m_IsNodeSelected[0] && canvas.m_IsNodeSelected[1] && g_CaseMemory.m_SelectedCount >= 2 &&
           g_CaseMemory.m_SelectedCount < g_CaseMemory.m_NodeCount;
}

void PreDelete(TestContext& context, i32 caseFrame)
{
    if (caseFrame == 1)
    {
        context.m_Io.AddKeyEvent(ImGuiKey_X, true);
    }
    if (caseFrame == 2)
    {
        context.m_Io.AddKeyEvent(ImGuiKey_X, false);
    }
}

bool PostDelete(TestContext& context)
{
    return NodeCount(context) == g_CaseMemory.m_NodeCount - g_CaseMemory.m_SelectedCount &&
           context.m_Workspace.m_Document->CanUndo();
}

void PreUndoKey(TestContext& context, i32 caseFrame)
{
    if (caseFrame == 1)
    {
        context.m_Io.AddKeyEvent(ImGuiMod_Ctrl, true);
        context.m_Io.AddKeyEvent(ImGuiKey_Z, true);
    }
    if (caseFrame == 2)
    {
        context.m_Io.AddKeyEvent(ImGuiKey_Z, false);
        context.m_Io.AddKeyEvent(ImGuiMod_Ctrl, false);
    }
}

bool PostUndoKey(TestContext& context)
{
    return NodeCount(context) == g_CaseMemory.m_NodeCount && context.m_Workspace.m_Document->CanRedo();
}

void PreShiftA(TestContext& context, i32 caseFrame)
{
    if (caseFrame == 0)
    {
        MoveMouse(context, CanvasCenter(context));
    }
    if (caseFrame == 1)
    {
        context.m_Io.AddKeyEvent(ImGuiMod_Shift, true);
        context.m_Io.AddKeyEvent(ImGuiKey_A, true);
    }
    if (caseFrame == 2)
    {
        context.m_Io.AddKeyEvent(ImGuiKey_A, false);
        context.m_Io.AddKeyEvent(ImGuiMod_Shift, false);
    }
}

bool PostShiftA(TestContext& context)
{
    return context.m_Workspace.m_IsSearchOpen && context.m_Workspace.m_SearchFromSocket == ui::INVALID_INDEX;
}

void PreViewportHover(TestContext& context, i32 caseFrame)
{
    if (caseFrame == 1)
    {
        const ViewportSlot& slot = context.m_Workspace.m_Viewport;
        MoveMouse(context, slot.m_PanelOrigin + ui::Vec2{ 120.0f, 80.0f });
    }
    if (caseFrame == 3)
    {
        context.m_Io.AddMouseWheelEvent(0.0f, 2.0f);
    }
}

bool PostViewportHover(TestContext& context)
{
    const ViewportSlot& slot = context.m_Workspace.m_Viewport;
    return slot.m_PanelWidth > 100 && slot.m_PanelHeight > 50 && slot.m_Input.m_IsHovered &&
           IsNear(slot.m_Input.m_MousePosition.x, 120.0f, 1.0f) && IsNear(slot.m_Input.m_MousePosition.y, 80.0f, 1.0f);
}

// ------------------------------------------------------------------------------------------------ outliner
// A known scene: Rig(Arm(Hand), Leg) and Prop. The handles are kept so the checks name nodes, not rows.
struct OutlinerFixture
{
    scene::NodeHandle m_Rig;
    scene::NodeHandle m_Arm;
    scene::NodeHandle m_Hand;
    scene::NodeHandle m_Leg;
    scene::NodeHandle m_Prop;
    ui::Vec2 m_DragFrom;
    ui::Vec2 m_DragTo;
};
OutlinerFixture g_Outliner;

const OutlinerRowRect* FindOutlinerRow(const TestContext& context, scene::NodeHandle node)
{
    for (const OutlinerRowRect& rect : context.m_Workspace.m_OutlinerPanel.m_RowRects)
    {
        if (rect.m_Node == node)
        {
            return &rect;
        }
    }
    return nullptr;
}

// The point on a row that is safe to press: the label area, left of the visibility checkbox.
bool OutlinerRowPoint(const TestContext& context, scene::NodeHandle node, ui::Vec2& point)
{
    const OutlinerRowRect* rect = FindOutlinerRow(context, node);
    if (rect == nullptr)
    {
        return false;
    }
    point = { rect->m_MinX + 60.0f, (rect->m_MinY + rect->m_MaxY) * 0.5f };
    return true;
}

std::string OutlinerNameOf(OutlinerPanel& panel, scene::NodeHandle node)
{
    scene::NodeRecord record;
    return scene::GetNodeRecord(panel.m_Scene, node, record) ? record.m_Name : std::string("<dead>");
}

void PreOutlinerSetup(TestContext& context, i32 caseFrame)
{
    if (caseFrame != 0)
    {
        return;
    }
    OutlinerPanel& panel = context.m_Workspace.m_OutlinerPanel;
    scene::ClearScene(panel.m_Scene);
    scene::ClearHistory(panel.m_History);
    panel.m_ModelKey = "selftest";
    panel.m_ModelInstanceCount = 0;
    panel.m_Active = {};
    g_Outliner.m_Rig = scene::CreateNode(panel.m_Scene, { .m_Name = "Rig" });
    g_Outliner.m_Arm = scene::CreateNode(panel.m_Scene, { .m_Parent = g_Outliner.m_Rig, .m_Name = "Arm" });
    g_Outliner.m_Hand = scene::CreateNode(panel.m_Scene, { .m_Parent = g_Outliner.m_Arm, .m_Name = "Hand" });
    g_Outliner.m_Leg = scene::CreateNode(panel.m_Scene, { .m_Parent = g_Outliner.m_Rig, .m_Name = "Leg" });
    g_Outliner.m_Prop = scene::CreateNode(panel.m_Scene, { .m_Name = "Prop" });
}

bool PostOutlinerSetup(TestContext& context)
{
    const OutlinerPanel& panel = context.m_Workspace.m_OutlinerPanel;
    return panel.m_DrawnRowCount == 5 && panel.m_RowRects.size() == 5;
}

void PreOutlinerClick(TestContext& context, i32 caseFrame)
{
    ui::Vec2 point;
    if (caseFrame == 0 && OutlinerRowPoint(context, g_Outliner.m_Arm, point))
    {
        MoveMouse(context, point);
    }
    if (caseFrame == 1)
    {
        context.m_Io.AddMouseButtonEvent(0, true);
    }
    if (caseFrame == 2)
    {
        context.m_Io.AddMouseButtonEvent(0, false);
    }
}

bool PostOutlinerClick(TestContext& context)
{
    OutlinerPanel& panel = context.m_Workspace.m_OutlinerPanel;
    return scene::SelectionCount(panel.m_Scene) == 1 && scene::IsSelected(panel.m_Scene, g_Outliner.m_Arm) &&
           panel.m_Active == g_Outliner.m_Arm;
}

void PreOutlinerCtrlClick(TestContext& context, i32 caseFrame)
{
    ui::Vec2 point;
    if (caseFrame == 0 && OutlinerRowPoint(context, g_Outliner.m_Leg, point))
    {
        MoveMouse(context, point);
    }
    if (caseFrame == 1)
    {
        context.m_Io.AddKeyEvent(ImGuiMod_Ctrl, true);
        context.m_Io.AddMouseButtonEvent(0, true);
    }
    if (caseFrame == 2)
    {
        context.m_Io.AddMouseButtonEvent(0, false);
        context.m_Io.AddKeyEvent(ImGuiMod_Ctrl, false);
    }
}

bool PostOutlinerCtrlClick(TestContext& context)
{
    OutlinerPanel& panel = context.m_Workspace.m_OutlinerPanel;
    return scene::SelectionCount(panel.m_Scene) == 2 && scene::IsSelected(panel.m_Scene, g_Outliner.m_Arm) &&
           scene::IsSelected(panel.m_Scene, g_Outliner.m_Leg);
}

// F2 renames the active node (the leg, clicked last): the text box opens, the typed name replaces the old one, Enter commits.
void PreOutlinerRename(TestContext& context, i32 caseFrame)
{
    if (caseFrame == 1)
    {
        context.m_Io.AddKeyEvent(ImGuiKey_F2, true);
    }
    if (caseFrame == 2)
    {
        context.m_Io.AddKeyEvent(ImGuiKey_F2, false);
    }
    if (caseFrame == 4)
    {
        context.m_Io.AddInputCharactersUTF8("Foot");
    }
    if (caseFrame == 6)
    {
        context.m_Io.AddKeyEvent(ImGuiKey_Enter, true);
    }
    if (caseFrame == 7)
    {
        context.m_Io.AddKeyEvent(ImGuiKey_Enter, false);
    }
}

bool PostOutlinerRename(TestContext& context)
{
    OutlinerPanel& panel = context.m_Workspace.m_OutlinerPanel;
    return OutlinerNameOf(panel, g_Outliner.m_Leg) == "Foot" && panel.m_History.m_UndoCount == 1 &&
           panel.m_Renaming.m_Generation == 0;
}

void PreOutlinerDrag(TestContext& context, i32 caseFrame)
{
    if (caseFrame == 0)
    {
        OutlinerRowPoint(context, g_Outliner.m_Hand, g_Outliner.m_DragFrom);
        OutlinerRowPoint(context, g_Outliner.m_Prop, g_Outliner.m_DragTo);
    }
    Drag(context, caseFrame, 0, g_Outliner.m_DragFrom, g_Outliner.m_DragTo);
}

bool PostOutlinerDrag(TestContext& context)
{
    OutlinerPanel& panel = context.m_Workspace.m_OutlinerPanel;
    return scene::ParentOf(panel.m_Scene, g_Outliner.m_Hand) == g_Outliner.m_Prop && panel.m_History.m_UndoCount == 2 &&
           scene::CheckInvariants(panel.m_Scene).m_IsValid;
}

void PreOutlinerUndo(TestContext& context, i32 caseFrame)
{
    if (caseFrame == 1)
    {
        OutlinerUndo(context.m_Workspace.m_OutlinerPanel);
    }
}

bool PostOutlinerUndo(TestContext& context)
{
    OutlinerPanel& panel = context.m_Workspace.m_OutlinerPanel;
    return scene::ParentOf(panel.m_Scene, g_Outliner.m_Hand) == g_Outliner.m_Arm && scene::CanRedo(panel.m_History) &&
           OutlinerNameOf(panel, g_Outliner.m_Leg) == "Foot";
}

// Ctrl+Z with the Outliner focused undoes the scene edit and nothing in the material graph (one key press, one document).
struct HistoryRoutingMemory
{
    std::string m_UndoLabel;
    bool m_CanRedo = false;
    u32 m_SceneUndoCount = 0;
};
HistoryRoutingMemory g_HistoryRouting;

void PreOutlinerUndoKey(TestContext& context, i32 caseFrame)
{
    ui::Vec2 point;
    if (caseFrame == 0 && OutlinerRowPoint(context, g_Outliner.m_Prop, point))
    {
        MoveMouse(context, point);
    }
    if (caseFrame == 1)
    {
        context.m_Io.AddMouseButtonEvent(0, true);  // click a row: the Outliner window takes the focus
    }
    if (caseFrame == 2)
    {
        context.m_Io.AddMouseButtonEvent(0, false);
    }
    if (caseFrame == 4)
    {
        const IDocument& document = *context.m_Workspace.m_Document;
        g_HistoryRouting.m_UndoLabel = document.UndoLabel();
        g_HistoryRouting.m_CanRedo = document.CanRedo();
        g_HistoryRouting.m_SceneUndoCount = context.m_Workspace.m_OutlinerPanel.m_History.m_UndoCount;
        context.m_Io.AddKeyEvent(ImGuiMod_Ctrl, true);
        context.m_Io.AddKeyEvent(ImGuiKey_Z, true);
    }
    if (caseFrame == 5)
    {
        context.m_Io.AddKeyEvent(ImGuiKey_Z, false);
        context.m_Io.AddKeyEvent(ImGuiMod_Ctrl, false);
    }
}

bool PostOutlinerUndoKey(TestContext& context)
{
    const IDocument& document = *context.m_Workspace.m_Document;
    return g_HistoryRouting.m_SceneUndoCount > 0 &&
           context.m_Workspace.m_OutlinerPanel.m_History.m_UndoCount == g_HistoryRouting.m_SceneUndoCount - 1 &&
           g_HistoryRouting.m_UndoLabel == document.UndoLabel() && g_HistoryRouting.m_CanRedo == document.CanRedo();
}

// Move the arm and the hand, let the frame loop propagate (the job path), and check the hand's world matrix follows the arm.
void PreOutlinerPropagate(TestContext& context, i32 caseFrame)
{
    if (caseFrame == 1)
    {
        OutlinerPanel& panel = context.m_Workspace.m_OutlinerPanel;
        scene::LocalTransform local;
        local.m_Position[0] = 5.0f;
        scene::EditSetLocal(panel.m_Scene, panel.m_History, g_Outliner.m_Arm, local);
        local.m_Position[1] = 2.0f;
        scene::EditSetLocal(panel.m_Scene, panel.m_History, g_Outliner.m_Hand, local);
    }
}

bool PostOutlinerPropagate(TestContext& context)
{
    OutlinerPanel& panel = context.m_Workspace.m_OutlinerPanel;
    const core::Affine& world = scene::WorldOf(panel.m_Scene, g_Outliner.m_Hand);
    return IsNear(world.m_Values[3], 10.0f, 1e-4f) && IsNear(world.m_Values[7], 2.0f, 1e-4f);
}

#if defined(PRISMLAB_HAS_REFLECT)
// The scene saved through reflection and loaded back gives the same names, parents and world matrices.
void PreOutlinerJson(TestContext& context, i32 caseFrame)
{
    if (caseFrame != 1)
    {
        return;
    }
    OutlinerPanel& panel = context.m_Workspace.m_OutlinerPanel;
    scene::UpdateTransformsSerial(panel.m_Scene);
    const u32 nodeCount = scene::NodeCount(panel.m_Scene);
    const u64 checksum = scene::SceneChecksum(panel.m_Scene);
    if (panel.m_Registry == nullptr)
    {
        g_CaseMemory.m_LinkCount = 0;
        return;
    }
    const std::string text = scene::SceneToJson(panel.m_Scene, *panel.m_Registry);
    scene::SceneTables loaded;
    const scene::SceneCheck result = scene::SceneFromJson(loaded, text, *panel.m_Registry);
    scene::UpdateTransformsSerial(loaded);
    g_CaseMemory.m_LinkCount = !text.empty() && result.m_IsValid && scene::NodeCount(loaded) == nodeCount &&
                                       scene::SceneChecksum(loaded) == checksum
                                   ? 1
                                   : 0;
}

bool PostOutlinerJson(TestContext&)
{
    return g_CaseMemory.m_LinkCount == 1;
}
#endif

const SelfTestCase CASES[] = {
    { "wheel zooms at the cursor (the world point under it stays put)", 6, PreWheel, PostWheel },
    { "middle-drag pans by the mouse delta", 4 + DRAG_FRAMES, PrePan, PostPan },
    { "dragging a node moves it by the mouse delta, one undo step, undo restores",
      4 + DRAG_FRAMES,
      PreMoveNode,
      PostMoveNode },
    { "dragging output to input connects compatible sockets", 4 + DRAG_FRAMES, PreConnect, PostConnect },
    { "dragging to an incompatible socket makes no link",
      4 + DRAG_FRAMES,
      PreRejectIncompatible,
      PostRejectIncompatible },
    { "dragging a linked input to empty canvas picks the link up and opens the filtered search",
      4 + DRAG_FRAMES,
      PreDropOnEmpty,
      PostDropOnEmpty },
    { "escape closes the search popup", 6, PreEscape, PostEscape },
    { "box select selects the nodes it touches", 4 + DRAG_FRAMES, PreBoxSelect, PostBoxSelect },
    { "X deletes the selection", 6, PreDelete, PostDelete },
    { "Ctrl+Z restores the deleted nodes", 6, PreUndoKey, PostUndoKey },
    { "Shift+A opens the add-node search", 6, PreShiftA, PostShiftA },
    { "escape closes it again", 6, PreEscape, PostEscape },
    { "the viewport panel reports its size and the cursor position for the renderer",
      6,
      PreViewportHover,
      PostViewportHover },
    { "outliner: the scene is drawn as a tree", 4, PreOutlinerSetup, PostOutlinerSetup },
    { "outliner: clicking a row selects it", 6, PreOutlinerClick, PostOutlinerClick },
    { "outliner: ctrl-click adds a row to the selection", 6, PreOutlinerCtrlClick, PostOutlinerCtrlClick },
    { "outliner: F2, typing and Enter rename the active node (one undo step)", 12, PreOutlinerRename, PostOutlinerRename },
    { "outliner: dragging a row onto another reparents it (second undo step)",
      4 + DRAG_FRAMES,
      PreOutlinerDrag,
      PostOutlinerDrag },
    { "outliner: undo puts the dragged row back under its old parent", 5, PreOutlinerUndo, PostOutlinerUndo },
    { "outliner: Ctrl+Z with the outliner focused undoes the scene only, not the material graph",
      8,
      PreOutlinerUndoKey,
      PostOutlinerUndoKey },
    { "outliner: moving a node moves its children's world matrices", 5, PreOutlinerPropagate, PostOutlinerPropagate },
#if defined(PRISMLAB_HAS_REFLECT)
    { "outliner: the scene round-trips through reflected JSON", 4, PreOutlinerJson, PostOutlinerJson },
#endif
};
constexpr u32 CASE_COUNT = static_cast<u32>(sizeof(CASES) / sizeof(CASES[0]));
}  // namespace

namespace editor
{
void DemoBeforeFrame(const char* demo, i32 frame, Workspace& workspace)
{
    ImGuiIO& io = ImGui::GetIO();
    io.ConfigInputTrickleEventQueue = false;
    TestContext context{ workspace, io };
    constexpr i32 DEMO_START_FRAME = 6;
    if (frame < DEMO_START_FRAME)
    {
        return;
    }
    const i32 caseFrame = frame - DEMO_START_FRAME;
    if (caseFrame == 0)
    {
        ZoomViewOnFirstFrame(context, 0);
    }
    const ui::GraphView view = workspace.m_Document->View();
    if (std::string(demo) == "link")  // drag a float link from Value toward Metallic, stopped half way
    {
        const ui::NodeRow& p = view.m_Nodes[SCENE_PRINCIPLED_NODE];
        const ui::Vec2 from = SocketPoint(context, view.m_Nodes[SCENE_VALUE_NODE].m_FirstSocket);
        const ui::Vec2 to = SocketPoint(context, p.m_FirstSocket + p.m_OutputCount + 2) + ui::Vec2{ -40.0f, 14.0f };
        if (caseFrame == 1)
        {
            MoveMouse(context, from);
        }
        if (caseFrame == 2)
        {
            context.m_Io.AddMouseButtonEvent(ImGuiMouseButton_Left, true);
        }
        if (caseFrame >= 3)
        {
            MoveMouse(context, from + (to - from) * std::min(static_cast<f32>(caseFrame - 2) / 4.0f, 1.0f));
        }
    }
    else if (std::string(demo) == "box")  // box select held over the middle nodes
    {
        const ui::Vec2 from = ToScreen(context, { 1280.0f, -60.0f });
        const ui::Vec2 to = ToScreen(context, { 1900.0f, 330.0f });
        if (caseFrame == 1)
        {
            MoveMouse(context, from);
        }
        if (caseFrame == 2)
        {
            context.m_Io.AddMouseButtonEvent(ImGuiMouseButton_Left, true);
        }
        if (caseFrame >= 3)
        {
            MoveMouse(context, from + (to - from) * std::min(static_cast<f32>(caseFrame - 2) / 4.0f, 1.0f));
        }
    }
    else if (std::string(demo) == "hover")  // the cursor rests on a socket: tooltip and enlarged socket
    {
        const ui::NodeRow& p = view.m_Nodes[SCENE_PRINCIPLED_NODE];
        MoveMouse(context, SocketPoint(context, p.m_FirstSocket + p.m_OutputCount + 4));
    }
    else if (std::string(demo) == "menu")  // right click on a node: context menu
    {
        if (caseFrame == 1)
        {
            MoveMouse(context, NodeHeaderPoint(context, SCENE_MIX_NODE));
        }
        if (caseFrame == 2)
        {
            context.m_Io.AddMouseButtonEvent(ImGuiMouseButton_Right, true);
        }
        if (caseFrame == 3)
        {
            context.m_Io.AddMouseButtonEvent(ImGuiMouseButton_Right, false);
        }
    }
}

void SelfTestBeforeFrame(SelfTest& test, Workspace& workspace)
{
    ImGuiIO& io = ImGui::GetIO();
    io.ConfigInputTrickleEventQueue = false;  // apply a frame's events together, not one per frame
    if (test.m_IsDone)
    {
        return;
    }
    if (test.m_WarmupFrames < WARMUP_FRAMES)
    {
        return;
    }
    TestContext context{ workspace, io };
    CASES[test.m_CaseIndex].m_Pre(context, test.m_FrameInTest);
}

void SelfTestAfterFrame(SelfTest& test, Workspace& workspace)
{
    if (test.m_IsDone)
    {
        return;
    }
    if (test.m_WarmupFrames < WARMUP_FRAMES)
    {
        ++test.m_WarmupFrames;
        return;
    }
    ++test.m_FrameInTest;
    const SelfTestCase& current = CASES[test.m_CaseIndex];
    if (test.m_FrameInTest < current.m_FrameCount)
    {
        return;
    }
    TestContext context{ workspace, ImGui::GetIO() };
    const bool isPassed = current.m_Post(context);
    std::printf("  [%s] %s\n", isPassed ? "PASS" : "FAIL", current.m_Name);
    (isPassed ? test.m_PassedCount : test.m_FailedCount) += 1;
    ++test.m_CaseIndex;
    test.m_FrameInTest = 0;
    if (test.m_CaseIndex >= CASE_COUNT)
    {
        test.m_IsDone = true;
        std::printf("selftest: %u passed, %u failed\n", test.m_PassedCount, test.m_FailedCount);
    }
}
}  // namespace editor
