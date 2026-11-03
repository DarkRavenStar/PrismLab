// source/editor/selftest.cpp
// Scripted interaction test: injects mouse and key events into ImGui's input queue and checks the editor state afterwards.
#include <cmath>
#include <cstdio>
#include <string>

#include <editor/selftest.h>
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

struct Env
{
    Workspace& m_Ws;
    ImGuiIO& m_Io;
};

// Memory shared between the input phase and the check of one test.
struct Memo
{
    ui::Vec2 m_From;  // drag endpoints, fixed when the drag starts (a dragged node moves its own header)
    ui::Vec2 m_To;
    ui::Vec2 m_World;
    ui::Vec2 m_Pan;
    ui::Vec2 m_NodePos;
    f32 m_Zoom = 1.0f;
    size_t m_Links = 0;
    size_t m_Nodes = 0;
    u32 m_Selected = 0;
};
Memo g_memo;

ui::Vec2 ToScreen(const Env& env, ui::Vec2 world)
{
    return ui::WorldToScreen(env.m_Ws.m_Canvas.m_View, env.m_Ws.m_Canvas.m_ScreenOrigin, world);
}

ui::Vec2 NodeHeader(const Env& env, u32 node)
{
    const ui::Rect& r = env.m_Ws.m_Canvas.m_NodeLayouts[node].m_Rect;
    return ToScreen(env, { r.min.x + 70.0f, r.min.y + ui::NODE_HEADER_HEIGHT * 0.5f });
}

ui::Vec2 SocketPoint(const Env& env, u32 socket)
{
    return ToScreen(env, env.m_Ws.m_Canvas.m_SocketPositions[socket]);
}

ui::Vec2 MousePoint(const Env& env)
{
    return { env.m_Io.MousePos.x, env.m_Io.MousePos.y };
}

ui::Vec2 CanvasCentre(const Env& env)
{
    return env.m_Ws.m_Canvas.m_ScreenOrigin + env.m_Ws.m_Canvas.m_ScreenSize * 0.5f;
}

void MoveMouse(Env& env, ui::Vec2 p)
{
    env.m_Io.AddMousePosEvent(p.x, p.y);
}

// A scripted drag over DRAG_FRAMES frames: t0 move there, t1 press, t2.. move in steps, then release.
void Drag(Env& env, i32 t, int button, ui::Vec2 from, ui::Vec2 to)
{
    if (t == 0)
    {
        MoveMouse(env, from);
    }
    else if (t == 1)
    {
        env.m_Io.AddMouseButtonEvent(button, true);
    }
    else if (t >= 2 && t < 2 + DRAG_STEPS)
    {
        const f32 k = static_cast<f32>(t - 1) / static_cast<f32>(DRAG_STEPS);
        MoveMouse(env, from + (to - from) * k);
    }
    else if (t == 2 + DRAG_STEPS)
    {
        env.m_Io.AddMouseButtonEvent(button, false);
    }
}

// A screen point inside the canvas that hits no node, frame or overlay.
ui::Vec2 FindEmptyPoint(const Env& env)
{
    const ui::CanvasState& c = env.m_Ws.m_Canvas;
    const ui::GraphView view = env.m_Ws.m_Doc->View();
    for (f32 fy = 0.1f; fy < 0.9f; fy += 0.05f)
    {
        for (f32 fx = 0.1f; fx < 0.7f; fx += 0.05f)
        {
            const ui::Vec2 p = c.m_ScreenOrigin + ui::Vec2{ c.m_ScreenSize.x * fx, c.m_ScreenSize.y * fy };
            const ui::Vec2 w = ui::ScreenToWorld(c.m_View, c.m_ScreenOrigin, p);
            if (ui::HitTestNode(c, view, w) == ui::INVALID_INDEX && ui::HitTestFrameHeader(view, w) == ui::INVALID_INDEX &&
                ui::HitTestSocket(c, view, w, 40.0f) == ui::INVALID_INDEX)
            {
                bool insideFrame = false;
                for (const ui::FrameRow& f : view.m_Frames)
                {
                    insideFrame = insideFrame || ui::ContainsPoint(ui::MakeRect(f.m_Position, f.m_Size), w);
                }
                if (!insideFrame)
                {
                    return p;
                }
            }
        }
    }
    return CanvasCentre(env);
}

size_t NodeCount(const Env& env)
{
    return env.m_Ws.m_Doc->View().m_Nodes.size();
}
size_t LinkCount(const Env& env)
{
    return env.m_Ws.m_Doc->View().m_Links.size();
}

bool Near(f32 a, f32 b, f32 tolerance)
{
    return std::fabs(a - b) <= tolerance;
}

struct Case
{
    const char* m_Name;
    i32 m_Frames;
    void (*m_Pre)(Env&, i32);
    bool (*m_Post)(Env&);
};

void FitFirst(Env& env, i32 t)
{
    if (t == 0)
    {
        ui::FitView(env.m_Ws.m_Canvas, env.m_Ws.m_Doc->View(), false);
        ui::ClearSelection(env.m_Ws.m_Canvas);
    }
}

// Zoomed view on the right half of the material graph (sockets need a zoom above the detail threshold).
void ZoomedFirst(Env& env, i32 t)
{
    if (t == 0)
    {
        ui::CanvasState& c = env.m_Ws.m_Canvas;
        c.m_View.m_Zoom = 0.8f;
        c.m_View = ui::CenterViewOn(c.m_View, c.m_ScreenSize, { 1560.0f, 200.0f });
        ui::ClearSelection(c);
    }
}

// ---- cases ---------------------------------------------------------------------------------------------------------

void PreWheel(Env& env, i32 t)
{
    FitFirst(env, t);
    if (t == 1)
    {
        MoveMouse(env, CanvasCentre(env) + ui::Vec2{ 120.0f, 60.0f });
    }
    if (t == 2)
    {
        const ui::CanvasState& c = env.m_Ws.m_Canvas;
        g_memo.m_World = ui::ScreenToWorld(c.m_View, c.m_ScreenOrigin, MousePoint(env));
        g_memo.m_Zoom = c.m_View.m_Zoom;
        env.m_Io.AddMouseWheelEvent(0.0f, 3.0f);
    }
}

bool PostWheel(Env& env)
{
    const ui::CanvasState& c = env.m_Ws.m_Canvas;
    const ui::Vec2 after = ui::ScreenToWorld(c.m_View, c.m_ScreenOrigin, MousePoint(env));
    return Near(after.x, g_memo.m_World.x, 0.05f) && Near(after.y, g_memo.m_World.y, 0.05f) &&
           c.m_View.m_Zoom > g_memo.m_Zoom * 1.2f;
}

void PrePan(Env& env, i32 t)
{
    FitFirst(env, t);
    if (t == 1)
    {
        g_memo.m_Pan = env.m_Ws.m_Canvas.m_View.m_Pan;
    }
    if (t == 1)
    {
        g_memo.m_From = FindEmptyPoint(env);
        g_memo.m_To = g_memo.m_From + ui::Vec2{ 90.0f, 45.0f };
    }
    if (t >= 1)
    {
        Drag(env, t - 1, ImGuiMouseButton_Middle, g_memo.m_From, g_memo.m_To);
    }
}

bool PostPan(Env& env)
{
    const ui::CanvasState& c = env.m_Ws.m_Canvas;
    const f32 z = c.m_View.m_Zoom;
    return Near(c.m_View.m_Pan.x, g_memo.m_Pan.x - 90.0f / z, 1.0f / z + 0.5f) &&
           Near(c.m_View.m_Pan.y, g_memo.m_Pan.y - 45.0f / z, 1.0f / z + 0.5f);
}

void PreMoveNode(Env& env, i32 t)
{
    ZoomedFirst(env, t);
    if (t == 1)
    {
        g_memo.m_NodePos = env.m_Ws.m_Doc->View().m_Nodes[SCENE_MIX_NODE].m_Position;
        g_memo.m_Zoom = env.m_Ws.m_Canvas.m_View.m_Zoom;
        g_memo.m_From = NodeHeader(env, SCENE_MIX_NODE);
        g_memo.m_To = g_memo.m_From + ui::Vec2{ 60.0f, 36.0f };
    }
    if (t >= 1)
    {
        Drag(env, t - 1, ImGuiMouseButton_Left, g_memo.m_From, g_memo.m_To);
    }
}

bool PostMoveNode(Env& env)
{
    const ui::Vec2 now = env.m_Ws.m_Doc->View().m_Nodes[SCENE_MIX_NODE].m_Position;
    const f32 z = g_memo.m_Zoom;
    const bool moved = Near(now.x - g_memo.m_NodePos.x, 60.0f / z, TOLERANCE_PIXELS / z) &&
                       Near(now.y - g_memo.m_NodePos.y, 36.0f / z, TOLERANCE_PIXELS / z);
    const bool oneUndoStep = env.m_Ws.m_Doc->CanUndo() && std::string(env.m_Ws.m_Doc->UndoLabel()) == "Move";
    env.m_Ws.m_Doc->Undo();
    const ui::Vec2 undone = env.m_Ws.m_Doc->View().m_Nodes[SCENE_MIX_NODE].m_Position;
    return moved && oneUndoStep && undone == g_memo.m_NodePos;
}

void PreConnect(Env& env, i32 t)
{
    ZoomedFirst(env, t);
    if (t == 1)
    {
        g_memo.m_Links = LinkCount(env);
        const ui::GraphView view = env.m_Ws.m_Doc->View();
        const u32 from = view.m_Nodes[SCENE_VALUE_NODE].m_FirstSocket;  // Value output (float)
        const ui::NodeRow& p = view.m_Nodes[SCENE_PRINCIPLED_NODE];
        const u32 to = p.m_FirstSocket + p.m_OutputCount + 1;  // Metallic input (float)
        g_memo.m_From = SocketPoint(env, from);
        g_memo.m_To = SocketPoint(env, to);
    }
    if (t >= 1)
    {
        Drag(env, t - 1, ImGuiMouseButton_Left, g_memo.m_From, g_memo.m_To);
    }
}

bool PostConnect(Env& env)
{
    const ui::GraphView view = env.m_Ws.m_Doc->View();
    const ui::NodeRow& p = view.m_Nodes[SCENE_PRINCIPLED_NODE];
    const u32 metallic = p.m_FirstSocket + p.m_OutputCount + 1;
    bool found = false;
    for (const ui::LinkRow& l : view.m_Links)
    {
        found = found || (l.m_ToSocket == metallic && l.m_FromSocket == view.m_Nodes[SCENE_VALUE_NODE].m_FirstSocket);
    }
    return found && view.m_Links.size() == g_memo.m_Links + 1;
}

void PreRejectIncompatible(Env& env, i32 t)
{
    ZoomedFirst(env, t);
    if (t == 1)
    {
        g_memo.m_Links = LinkCount(env);
        const ui::GraphView view = env.m_Ws.m_Doc->View();
        const u32 from = view.m_Nodes[SCENE_VALUE_NODE].m_FirstSocket;  // Value output (float)
        const u32 shaderIn = view.m_Nodes[10].m_FirstSocket;  // Material Output: Surface (shader)
        g_memo.m_From = SocketPoint(env, from);
        g_memo.m_To = SocketPoint(env, shaderIn);
    }
    if (t >= 1)
    {
        Drag(env, t - 1, ImGuiMouseButton_Left, g_memo.m_From, g_memo.m_To);
    }
}

bool PostRejectIncompatible(Env& env)
{
    return LinkCount(env) == g_memo.m_Links && !env.m_Ws.m_SearchOpen;
}

void PreDropOnEmpty(Env& env, i32 t)
{
    ZoomedFirst(env, t);
    if (t == 1)
    {
        g_memo.m_Links = LinkCount(env);
        const ui::GraphView view = env.m_Ws.m_Doc->View();
        const ui::NodeRow& p = view.m_Nodes[SCENE_PRINCIPLED_NODE];
        const u32 baseColor = p.m_FirstSocket + p.m_OutputCount;  // linked from Mix Color: dragging picks the link up
        g_memo.m_From = SocketPoint(env, baseColor);
        g_memo.m_To = FindEmptyPoint(env);
    }
    if (t >= 1)
    {
        Drag(env, t - 1, ImGuiMouseButton_Left, g_memo.m_From, g_memo.m_To);
    }
}

bool PostDropOnEmpty(Env& env)
{
    // The picked-up link is removed and the add-node search opens, filtered by the dragged colour link.
    return LinkCount(env) == g_memo.m_Links - 1 && env.m_Ws.m_SearchOpen && env.m_Ws.m_SearchFromSocket != ui::INVALID_INDEX;
}

void PreEscape(Env& env, i32 t)
{
    if (t == 1)
    {
        env.m_Io.AddKeyEvent(ImGuiKey_Escape, true);
    }
    if (t == 2)
    {
        env.m_Io.AddKeyEvent(ImGuiKey_Escape, false);
    }
}

bool PostEscape(Env& env)
{
    return !env.m_Ws.m_SearchOpen;
}

void PreBoxSelect(Env& env, i32 t)
{
    FitFirst(env, t);
    if (t == 1)
    {
        const ui::CanvasState& c = env.m_Ws.m_Canvas;
        const ui::Rect both = ui::RectUnion(c.m_NodeLayouts[0].m_Rect, c.m_NodeLayouts[1].m_Rect);
        g_memo.m_From = ToScreen(env, { both.min.x - 14.0f, both.min.y - 14.0f });
        g_memo.m_To = ToScreen(env, { both.max.x + 6.0f, both.max.y + 6.0f });
    }
    if (t >= 1)
    {
        Drag(env, t - 1, ImGuiMouseButton_Left, g_memo.m_From, g_memo.m_To);
    }
}

bool PostBoxSelect(Env& env)
{
    const ui::CanvasState& c = env.m_Ws.m_Canvas;
    g_memo.m_Selected = ui::SelectedNodeCount(c);
    g_memo.m_Nodes = NodeCount(env);
    return c.m_IsNodeSelected[0] && c.m_IsNodeSelected[1] && g_memo.m_Selected >= 2 && g_memo.m_Selected < g_memo.m_Nodes;
}

void PreDelete(Env& env, i32 t)
{
    if (t == 1)
    {
        env.m_Io.AddKeyEvent(ImGuiKey_X, true);
    }
    if (t == 2)
    {
        env.m_Io.AddKeyEvent(ImGuiKey_X, false);
    }
}

bool PostDelete(Env& env)
{
    return NodeCount(env) == g_memo.m_Nodes - g_memo.m_Selected && env.m_Ws.m_Doc->CanUndo();
}

void PreUndoKey(Env& env, i32 t)
{
    if (t == 1)
    {
        env.m_Io.AddKeyEvent(ImGuiMod_Ctrl, true);
        env.m_Io.AddKeyEvent(ImGuiKey_Z, true);
    }
    if (t == 2)
    {
        env.m_Io.AddKeyEvent(ImGuiKey_Z, false);
        env.m_Io.AddKeyEvent(ImGuiMod_Ctrl, false);
    }
}

bool PostUndoKey(Env& env)
{
    return NodeCount(env) == g_memo.m_Nodes && env.m_Ws.m_Doc->CanRedo();
}

void PreShiftA(Env& env, i32 t)
{
    if (t == 0)
    {
        MoveMouse(env, CanvasCentre(env));
    }
    if (t == 1)
    {
        env.m_Io.AddKeyEvent(ImGuiMod_Shift, true);
        env.m_Io.AddKeyEvent(ImGuiKey_A, true);
    }
    if (t == 2)
    {
        env.m_Io.AddKeyEvent(ImGuiKey_A, false);
        env.m_Io.AddKeyEvent(ImGuiMod_Shift, false);
    }
}

bool PostShiftA(Env& env)
{
    return env.m_Ws.m_SearchOpen && env.m_Ws.m_SearchFromSocket == ui::INVALID_INDEX;
}

void PreViewportHover(Env& env, i32 t)
{
    if (t == 1)
    {
        const ViewportSlot& slot = env.m_Ws.m_Viewport;
        MoveMouse(env, slot.m_PanelOrigin + ui::Vec2{ 120.0f, 80.0f });
    }
    if (t == 3)
    {
        env.m_Io.AddMouseWheelEvent(0.0f, 2.0f);
    }
}

bool PostViewportHover(Env& env)
{
    const ViewportSlot& slot = env.m_Ws.m_Viewport;
    return slot.m_PanelWidth > 100 && slot.m_PanelHeight > 50 && slot.m_Input.m_Hovered &&
           Near(slot.m_Input.m_Mouse.x, 120.0f, 1.0f) && Near(slot.m_Input.m_Mouse.y, 80.0f, 1.0f);
}

const Case CASES[] = {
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
};
constexpr u32 CASE_COUNT = static_cast<u32>(sizeof(CASES) / sizeof(CASES[0]));
}  // namespace

namespace editor
{
void DemoBeforeFrame(const char* demo, i32 frame, Workspace& workspace)
{
    ImGuiIO& io = ImGui::GetIO();
    io.ConfigInputTrickleEventQueue = false;
    Env env{ workspace, io };
    constexpr i32 START = 6;
    if (frame < START)
    {
        return;
    }
    const i32 t = frame - START;
    if (t == 0)
    {
        ZoomedFirst(env, 0);
    }
    const ui::GraphView view = workspace.m_Doc->View();
    if (std::string(demo) == "link")  // drag a float link from Value toward Metallic, stopped half way
    {
        const ui::NodeRow& p = view.m_Nodes[SCENE_PRINCIPLED_NODE];
        const ui::Vec2 from = SocketPoint(env, view.m_Nodes[SCENE_VALUE_NODE].m_FirstSocket);
        const ui::Vec2 to = SocketPoint(env, p.m_FirstSocket + p.m_OutputCount + 2) + ui::Vec2{ -40.0f, 14.0f };
        if (t == 1)
        {
            MoveMouse(env, from);
        }
        if (t == 2)
        {
            env.m_Io.AddMouseButtonEvent(ImGuiMouseButton_Left, true);
        }
        if (t >= 3)
        {
            MoveMouse(env, from + (to - from) * std::min(static_cast<f32>(t - 2) / 4.0f, 1.0f));
        }
    }
    else if (std::string(demo) == "box")  // box select held over the middle nodes
    {
        const ui::Vec2 from = ToScreen(env, { 1280.0f, -60.0f });
        const ui::Vec2 to = ToScreen(env, { 1900.0f, 330.0f });
        if (t == 1)
        {
            MoveMouse(env, from);
        }
        if (t == 2)
        {
            env.m_Io.AddMouseButtonEvent(ImGuiMouseButton_Left, true);
        }
        if (t >= 3)
        {
            MoveMouse(env, from + (to - from) * std::min(static_cast<f32>(t - 2) / 4.0f, 1.0f));
        }
    }
    else if (std::string(demo) == "hover")  // the cursor rests on a socket: tooltip and enlarged socket
    {
        const ui::NodeRow& p = view.m_Nodes[SCENE_PRINCIPLED_NODE];
        MoveMouse(env, SocketPoint(env, p.m_FirstSocket + p.m_OutputCount + 4));
    }
    else if (std::string(demo) == "menu")  // right click on a node: context menu
    {
        if (t == 1)
        {
            MoveMouse(env, NodeHeader(env, SCENE_MIX_NODE));
        }
        if (t == 2)
        {
            env.m_Io.AddMouseButtonEvent(ImGuiMouseButton_Right, true);
        }
        if (t == 3)
        {
            env.m_Io.AddMouseButtonEvent(ImGuiMouseButton_Right, false);
        }
    }
}

void SelfTestBeforeFrame(SelfTest& test, Workspace& workspace)
{
    ImGuiIO& io = ImGui::GetIO();
    io.ConfigInputTrickleEventQueue = false;  // apply a frame's events together, not one per frame
    if (test.m_Done)
    {
        return;
    }
    if (test.m_Warmup < WARMUP_FRAMES)
    {
        return;
    }
    Env env{ workspace, io };
    CASES[test.m_TestIndex].m_Pre(env, test.m_Frame);
}

void SelfTestAfterFrame(SelfTest& test, Workspace& workspace)
{
    if (test.m_Done)
    {
        return;
    }
    if (test.m_Warmup < WARMUP_FRAMES)
    {
        ++test.m_Warmup;
        return;
    }
    ++test.m_Frame;
    const Case& current = CASES[test.m_TestIndex];
    if (test.m_Frame < current.m_Frames)
    {
        return;
    }
    Env env{ workspace, ImGui::GetIO() };
    const bool ok = current.m_Post(env);
    std::printf("  [%s] %s\n", ok ? "PASS" : "FAIL", current.m_Name);
    (ok ? test.m_Passed : test.m_Failed) += 1;
    ++test.m_TestIndex;
    test.m_Frame = 0;
    if (test.m_TestIndex >= CASE_COUNT)
    {
        test.m_Done = true;
        std::printf("selftest: %u passed, %u failed\n", test.m_Passed, test.m_Failed);
    }
}
}  // namespace editor
