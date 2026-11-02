// engine/ui/src/canvas.cpp
// Canvas logic without drawing: layout of the cards, socket positions, hit tests, selection helpers, socket compatibility.
#include <algorithm>

#include <ui/canvas.h>

namespace
{
using namespace ui;

bool IsNumeric(SocketType t)
{
    return t == SocketType::FLOAT || t == SocketType::INT || t == SocketType::BOOL || t == SocketType::MASK;
}

bool IsVectorLike(SocketType t)
{
    return t == SocketType::VECTOR || t == SocketType::COLOR;
}

NodeLayout LayoutNode(const NodeRow& node)
{
    NodeLayout out;
    if (node.m_Flags & NODE_REROUTE)
    {
        out.m_Rect = MakeRect(node.m_Pos, { REROUTE_SIZE, REROUTE_SIZE });
        return out;
    }
    const f32 width = node.m_Width > 0.0f ? node.m_Width : NODE_WIDTH;
    out.m_HeaderHeight = NODE_HEADER_HEIGHT;
    f32 height = NODE_HEADER_HEIGHT;
    if (!(node.m_Flags & NODE_COLLAPSED))
    {
        const f32 rows = static_cast<f32>(node.m_OutputCount + node.m_InputCount);
        height += NODE_PADDING + rows * NODE_ROW_HEIGHT + NODE_PADDING * 0.5f;
        if (node.m_Flags & NODE_PREVIEW)
        {
            height += NODE_PREVIEW_HEIGHT + NODE_PADDING * 0.5f;
        }
    }
    out.m_Rect = MakeRect(node.m_Pos, { width, height });
    return out;
}
}  // namespace

namespace ui
{
void ClearEvents(CanvasEvents& events)
{
    events.m_MovedNodes.clear();
    events.m_MovedFrames.clear();
    events.m_MoveDelta = {};
    events.m_Connects.clear();
    events.m_Disconnects.clear();
    events.m_DropOnEmpty = false;
    events.m_DropSocket = NONE;
    events.m_DoubleClickEmpty = false;
    events.m_ContextMenu = false;
    events.m_ContextNode = NONE;
    events.m_DeleteRequested = false;
    events.m_SelectionChanged = false;
    events.m_SetActiveNode = NONE;
    events.m_AddRequested = false;
    events.m_BypassRequested = false;
    events.m_FrameSelectionRequested = false;
}

bool SocketsCompatible(SocketType from, SocketType to)
{
    if (from == SocketType::UNKNOWN || to == SocketType::UNKNOWN)
    {
        return false;
    }
    if (from == to)
    {
        return true;
    }
    if (IsNumeric(from) && IsNumeric(to))
    {
        return true;
    }
    if (IsVectorLike(from) && IsVectorLike(to))
    {
        return true;
    }
    // A scalar broadcasts to a vector or colour; a texture sampler yields a colour.
    return (IsNumeric(from) && IsVectorLike(to)) || (from == SocketType::TEXTURE && IsVectorLike(to));
}

void ComputeLayout(CanvasState& state, const GraphView& graph)
{
    const u32 nodeCount = static_cast<u32>(graph.m_Nodes.size());
    const u32 socketCount = static_cast<u32>(graph.m_Sockets.size());
    state.m_NodeLayout.resize(nodeCount);
    state.m_SocketPos.assign(socketCount, {});
    state.m_SocketNode.assign(socketCount, NONE);
    state.m_SocketLink.assign(socketCount, NONE);
    state.m_SocketLinked.assign(socketCount, 0);
    state.m_NodeSelected.resize(nodeCount, 0);
    state.m_FrameSelected.resize(graph.m_Frames.size(), 0);

    const bool moving = state.m_Mode == DragMode::MOVE;
    bool haveBounds = false;
    Rect bounds{};
    for (u32 i = 0; i < nodeCount; ++i)
    {
        const NodeRow& node = graph.m_Nodes[i];
        NodeLayout layout = LayoutNode(node);
        if (moving && state.m_NodeSelected[i])
        {
            layout.m_Rect.min = layout.m_Rect.min + state.m_DragDelta;
            layout.m_Rect.max = layout.m_Rect.max + state.m_DragDelta;
        }
        state.m_NodeLayout[i] = layout;
        bounds = haveBounds ? RectUnion(bounds, layout.m_Rect) : layout.m_Rect;
        haveBounds = true;

        const Rect& r = layout.m_Rect;
        const u32 total = static_cast<u32>(node.m_OutputCount) + node.m_InputCount;
        for (u32 s = 0; s < total; ++s)
        {
            const u32 socket = node.m_FirstSocket + s;
            if (socket >= socketCount)
            {
                break;
            }
            state.m_SocketNode[socket] = i;
            Vec2 pos;
            if (node.m_Flags & NODE_REROUTE)
            {
                pos = RectCenter(r);
            }
            else if (node.m_Flags & NODE_COLLAPSED)
            {
                const bool isOutput = s < node.m_OutputCount;
                pos = { isOutput ? r.max.x : r.min.x, r.min.y + NODE_HEADER_HEIGHT * 0.5f };
            }
            else
            {
                const bool isOutput = s < node.m_OutputCount;
                const f32 y =
                    r.min.y + NODE_HEADER_HEIGHT + NODE_PADDING + (static_cast<f32>(s) + 0.5f) * NODE_ROW_HEIGHT;
                pos = { isOutput ? r.max.x : r.min.x, y };
            }
            state.m_SocketPos[socket] = pos;
        }
    }
    for (u32 f = 0; f < graph.m_Frames.size(); ++f)
    {
        Rect r = MakeRect(graph.m_Frames[f].m_Pos, graph.m_Frames[f].m_Size);
        if (moving && state.m_FrameSelected[f])
        {
            r.min = r.min + state.m_DragDelta;
            r.max = r.max + state.m_DragDelta;
        }
        bounds = haveBounds ? RectUnion(bounds, r) : r;
        haveBounds = true;
    }
    state.m_Bounds = bounds;

    const u32 linkCount = static_cast<u32>(graph.m_Links.size());
    for (u32 l = 0; l < linkCount; ++l)
    {
        const LinkRow& link = graph.m_Links[l];
        if (link.m_FromSocket < socketCount && link.m_ToSocket < socketCount)
        {
            state.m_SocketLinked[link.m_FromSocket] = 1;
            state.m_SocketLinked[link.m_ToSocket] = 1;
            state.m_SocketLink[link.m_ToSocket] = l;
        }
    }
}

u32 HitTestNode(const CanvasState& state, const GraphView& graph, Vec2 world)
{
    for (u32 i = static_cast<u32>(graph.m_Nodes.size()); i-- > 0;)
    {
        if (RectContains(state.m_NodeLayout[i].m_Rect, world))
        {
            return i;
        }
    }
    return NONE;
}

u32 HitTestSocket(const CanvasState& state, const GraphView& graph, Vec2 world, f32 radius)
{
    u32 best = NONE;
    f32 bestDist2 = radius * radius;
    for (u32 i = static_cast<u32>(graph.m_Nodes.size()); i-- > 0;)
    {
        if (!RectContains(RectExpand(state.m_NodeLayout[i].m_Rect, radius), world))
        {
            continue;
        }
        const NodeRow& node = graph.m_Nodes[i];
        const u32 total = static_cast<u32>(node.m_OutputCount) + node.m_InputCount;
        for (u32 s = 0; s < total; ++s)
        {
            const u32 socket = node.m_FirstSocket + s;
            if (socket >= state.m_SocketPos.size())
            {
                break;
            }
            const Vec2 d = world - state.m_SocketPos[socket];
            const f32 dist2 = d.x * d.x + d.y * d.y;
            if (dist2 <= bestDist2)
            {
                bestDist2 = dist2;
                best = socket;
            }
        }
    }
    return best;
}

u32 HitTestFrameHeader(const GraphView& graph, Vec2 world)
{
    for (u32 f = static_cast<u32>(graph.m_Frames.size()); f-- > 0;)
    {
        const FrameRow& frame = graph.m_Frames[f];
        if (RectContains(MakeRect(frame.m_Pos, { frame.m_Size.x, FRAME_HEADER_HEIGHT }), world))
        {
            return f;
        }
    }
    return NONE;
}

void ClearSelection(CanvasState& state)
{
    std::fill(state.m_NodeSelected.begin(), state.m_NodeSelected.end(), u8(0));
    std::fill(state.m_FrameSelected.begin(), state.m_FrameSelected.end(), u8(0));
}

void SelectAll(CanvasState& state, const GraphView& graph)
{
    state.m_NodeSelected.assign(graph.m_Nodes.size(), 1);
    state.m_FrameSelected.assign(graph.m_Frames.size(), 1);
}

u32 SelectedNodeCount(const CanvasState& state)
{
    return static_cast<u32>(std::count(state.m_NodeSelected.begin(), state.m_NodeSelected.end(), u8(1)));
}

void FitView(CanvasState& state, const GraphView& graph, bool selectionOnly)
{
    ComputeLayout(state, graph);
    bool have = false;
    Rect box{};
    if (selectionOnly)
    {
        for (u32 i = 0; i < state.m_NodeLayout.size(); ++i)
        {
            if (state.m_NodeSelected[i])
            {
                box = have ? RectUnion(box, state.m_NodeLayout[i].m_Rect) : state.m_NodeLayout[i].m_Rect;
                have = true;
            }
        }
    }
    if (!have)
    {
        box = state.m_Bounds;
        have = !graph.m_Nodes.empty() || !graph.m_Frames.empty();
    }
    if (have && state.m_Size.x > 1.0f)
    {
        state.m_View = FitRect(box, state.m_Size, FIT_MARGIN, 1.0f);
    }
}
}  // namespace ui
