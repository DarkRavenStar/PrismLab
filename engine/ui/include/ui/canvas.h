// engine/ui/include/ui/canvas.h
// Node canvas widget on ImDrawList: dotted grid with level of detail, pan and zoom at the cursor, node cards, bezier links,
// frames, reroutes, box select, link dragging, minimap, fit view. It reads a GraphView (plain rows), keeps only view and
// interaction state in CanvasState, and reports edits as CanvasEvents; it never mutates the document.
#pragma once

#include <vector>

#include <core/types.h>
#include <ui/canvas_math.h>
#include <ui/graph_view.h>

namespace ui
{
constexpr u32 NONE = 0xffffffffu;

// Card geometry in world units (zoom 1). Header colour, rows and sockets follow the theme (ui/theme.h).
constexpr f32 NODE_WIDTH = 240.0f;
constexpr f32 NODE_HEADER_HEIGHT = 30.0f;
constexpr f32 NODE_ROW_HEIGHT = 24.0f;
constexpr f32 NODE_PADDING = 8.0f;
constexpr f32 NODE_PREVIEW_HEIGHT = 92.0f;
constexpr f32 NODE_ROUNDING = 8.0f;
constexpr f32 REROUTE_SIZE = 14.0f;
constexpr f32 SOCKET_RADIUS = 5.5f;
constexpr f32 SOCKET_HIT_RADIUS = 11.0f;
constexpr f32 FRAME_HEADER_HEIGHT = 28.0f;
constexpr f32 GRID_SPACING = 24.0f;
constexpr f32 FIT_MARGIN = 48.0f;  // pixels kept free around the graph by FitView

// Level-of-detail thresholds on the zoom: below TEXT_ZOOM no text, below CURVE_ZOOM straight links and flat cards.
constexpr f32 TEXT_ZOOM = 0.55f;
constexpr f32 CURVE_ZOOM = 0.32f;

struct CanvasOptions
{
    bool m_ShowGrid = true;
    bool m_ShowMinimap = true;
    bool m_ShowOverlays = true;  // zoom buttons and the status line
    const char* m_EmptyHint = "Double-click or press Shift+A to add a node";
};

enum class DragMode : u8
{
    NONE,
    PAN,
    MOVE,
    BOX,
    LINK,
    MINIMAP,
};

struct CanvasStats
{
    u32 m_Nodes = 0;
    u32 m_Links = 0;
    u32 m_VisibleNodes = 0;
    u32 m_VisibleLinks = 0;
    f32 m_CpuMillis = 0.0f;  // CPU time of the last DrawCanvas call
};

struct NodeLayout
{
    Rect m_Rect;  // world rectangle, drag offset included
    f32 m_HeaderHeight = 0.0f;
};

struct CanvasState
{
    View m_View;
    bool m_FitPending = true;  // fit the whole graph on the next frame (first frame, or after a scene change)
    f32 m_InitialMinZoom =
        0.0f;  // the automatic fit never goes below this zoom (the graph is cropped, text stays readable)
    Vec2 m_Origin;  // screen rectangle of the canvas in the last frame
    Vec2 m_Size;

    std::vector<u8> m_NodeSelected;
    std::vector<u8> m_FrameSelected;
    u32 m_ActiveNode = NONE;

    DragMode m_Mode = DragMode::NONE;
    Vec2 m_DragStart;  // screen position where the drag began
    Vec2 m_DragDelta;  // world offset applied to the selection while moving
    u32 m_LinkFromSocket = NONE;  // socket the live link comes from
    u32 m_DetachedLink = NONE;  // link picked up from an input, removed when the drag ends

    u32 m_PressNode = NONE;  // node under the cursor when the left button went down
    bool m_Dragged = false;  // the press turned into a drag (moved past the click threshold)
    std::vector<u8> m_BoxBaseNodes;  // selection before a box select started (kept when Shift is held)
    std::vector<u8> m_BoxBaseFrames;

    u32 m_HoverNode = NONE;
    u32 m_HoverSocket = NONE;
    u32 m_HoverLink = NONE;
    u32 m_HoverFrame = NONE;

    // Per-frame caches (rebuilt by ComputeLayout).
    std::vector<NodeLayout> m_NodeLayout;
    std::vector<Vec2> m_SocketPos;  // world position of every socket
    std::vector<u32> m_SocketNode;  // owning node of every socket
    std::vector<u32> m_SocketLink;  // for inputs: index of the link feeding it, else NONE
    std::vector<u8> m_SocketLinked;  // 1 when any link touches the socket
    Rect m_Bounds;  // union of all nodes and frames
    CanvasStats m_Stats;
};

// What the user did this frame; the document applies it. Cleared by the canvas at the start of each DrawCanvas.
struct CanvasEvents
{
    std::vector<u32> m_MovedNodes;  // a finished move of the selection by m_MoveDelta
    std::vector<u32> m_MovedFrames;
    Vec2 m_MoveDelta;
    std::vector<LinkRow> m_Connects;
    std::vector<u32> m_Disconnects;  // link indices
    bool m_DropOnEmpty = false;  // a dragged link was released on empty canvas: open the add-node search
    u32 m_DropSocket = NONE;
    Vec2 m_DropWorld;
    bool m_DoubleClickEmpty = false;
    Vec2 m_ClickWorld;
    bool m_ContextMenu = false;
    u32 m_ContextNode = NONE;
    bool m_DeleteRequested = false;
    bool m_SelectionChanged = false;
    u32 m_SetActiveNode = NONE;  // Ctrl+Shift+click
    bool m_AddRequested = false;  // Shift+A / Space
    bool m_BypassRequested = false;
    bool m_FrameSelectionRequested = false;
};

void ClearEvents(CanvasEvents& events);

// True when a link from an output of type `from` may end on an input of type `to` (same type or an implicit conversion).
bool SocketsCompatible(SocketType from, SocketType to);

// Rebuilds the per-frame caches in `state` (layout, socket positions, link lookup, bounds).
void ComputeLayout(CanvasState& state, const GraphView& graph);

// Hit tests in world space; return NONE when nothing is hit. Valid after ComputeLayout.
u32 HitTestNode(const CanvasState& state, const GraphView& graph, Vec2 world);
u32 HitTestSocket(const CanvasState& state, const GraphView& graph, Vec2 world, f32 radius);
u32 HitTestFrameHeader(const GraphView& graph, Vec2 world);

void ClearSelection(CanvasState& state);
void SelectAll(CanvasState& state, const GraphView& graph);
u32 SelectedNodeCount(const CanvasState& state);
void FitView(CanvasState& state, const GraphView& graph, bool selectionOnly);

// Draws the canvas into the current ImGui window (fills the available content region) and handles input.
void DrawCanvas(CanvasState& state, const GraphView& graph, const CanvasOptions& options, CanvasEvents& events);
}  // namespace ui
