// source/editor/MockDocument.cpp
// MockDocument: edits on plain arrays with whole-state snapshots for undo (cheap at demo sizes).
#include <algorithm>

#include <editor/MockDocument.h>
#include <ui/Canvas.h>

namespace
{
using namespace editor;

constexpr std::size_t UNDO_LIMIT = 64;
constexpr f32 FRAME_PADDING = 28.0f;
}  // namespace

namespace editor
{
ui::GraphView MockDocument::View() const
{
    return { std::span<const ui::NodeRow>(m_Rows.m_Nodes),
             std::span<const ui::SocketRow>(m_Rows.m_Sockets),
             std::span<const ui::LinkRow>(m_Rows.m_Links),
             std::span<const ui::FrameRow>(m_Rows.m_Frames) };
}

void MockDocument::RebindFrameTitles()
{
    for (std::size_t i = 0; i < m_Rows.m_Frames.size() && i < m_Rows.m_FrameTitles.size(); ++i)
    {
        m_Rows.m_Frames[i].m_Title = m_Rows.m_FrameTitles[i].c_str();
    }
}

void MockDocument::PushUndo(const char* label)
{
    if (m_Undo.size() >= UNDO_LIMIT)
    {
        m_Undo.erase(m_Undo.begin());
    }
    m_Undo.push_back({ m_Rows, label });
    m_Redo.clear();
    m_CoalesceKey = ui::INVALID_INDEX;
    ++m_Revision;
}

void MockDocument::ResetHistory()
{
    m_Undo.clear();
    m_Redo.clear();
    RebindFrameTitles();
    ++m_Revision;
}

bool MockDocument::Undo()
{
    if (m_Undo.empty())
    {
        return false;
    }
    Snapshot snapshot = std::move(m_Undo.back());
    m_Undo.pop_back();
    m_Redo.push_back({ std::move(m_Rows), snapshot.m_Label });
    m_Rows = std::move(snapshot.m_Data);
    RebindFrameTitles();
    ++m_Revision;
    return true;
}

bool MockDocument::Redo()
{
    if (m_Redo.empty())
    {
        return false;
    }
    Snapshot snapshot = std::move(m_Redo.back());
    m_Redo.pop_back();
    m_Undo.push_back({ std::move(m_Rows), snapshot.m_Label });
    m_Rows = std::move(snapshot.m_Data);
    RebindFrameTitles();
    ++m_Revision;
    return true;
}

u32 MockDocument::AddNode(u32 kindIndex, ui::Vec2 pos)
{
    const NodeKind& kind = MockNodeKinds()[kindIndex];
    PushUndo("Add node");
    ui::NodeRow node;
    node.m_Title = kind.m_Name;
    node.m_Category = kind.m_Category;
    node.m_Flags = kind.m_Flags;
    node.m_Position = pos;
    node.m_FirstSocket = static_cast<u32>(m_Rows.m_Sockets.size());
    node.m_OutputCount = static_cast<u16>(kind.m_Outputs.size());
    node.m_InputCount = static_cast<u16>(kind.m_Inputs.size());
    node.m_PreviewColor = kind.m_PreviewColor;
    node.m_Badge = kind.m_Badge;
    for (const std::vector<SocketDeclaration>* side : { &kind.m_Outputs, &kind.m_Inputs })
    {
        for (const SocketDeclaration& declaration : *side)
        {
            m_Rows.m_Sockets.push_back({ declaration.m_Name,
                                         declaration.m_Type,
                                         declaration.m_Shape,
                                         declaration.m_HasValue,
                                         declaration.m_Value,
                                         declaration.m_Color });
        }
    }
    m_Rows.m_Nodes.push_back(node);
    m_Rows.m_NodeKinds.push_back(kindIndex);
    return static_cast<u32>(m_Rows.m_Nodes.size() - 1);
}

u32 MockDocument::AddReroute(ui::Vec2 pos, ui::SocketType type)
{
    PushUndo("Add reroute");
    ui::NodeRow node;
    node.m_Title = "Reroute";
    node.m_Category = ui::NodeCategory::LAYOUT;
    node.m_Flags = ui::NODE_REROUTE;
    node.m_Position = pos;
    node.m_FirstSocket = static_cast<u32>(m_Rows.m_Sockets.size());
    node.m_OutputCount = 1;
    node.m_InputCount = 1;
    m_Rows.m_Sockets.push_back({ "", type, ui::SocketShape::CIRCLE, false, 0.0f, {} });
    m_Rows.m_Sockets.push_back({ "", type, ui::SocketShape::CIRCLE, false, 0.0f, {} });
    m_Rows.m_Nodes.push_back(node);
    m_Rows.m_NodeKinds.push_back(ui::INVALID_INDEX);
    return static_cast<u32>(m_Rows.m_Nodes.size() - 1);
}

u32 MockDocument::AddFrame(const char* title, ui::Vec2 pos, ui::Vec2 size, u8 level)
{
    m_Rows.m_FrameTitles.emplace_back(title);
    ui::FrameRow frame;
    frame.m_Position = pos;
    frame.m_Size = size;
    frame.m_NestingDepth = level;
    m_Rows.m_Frames.push_back(frame);
    RebindFrameTitles();
    return static_cast<u32>(m_Rows.m_Frames.size() - 1);
}

void MockDocument::MoveSelection(std::span<const u32> nodes, std::span<const u32> frames, ui::Vec2 delta)
{
    if (nodes.empty() && frames.empty())
    {
        return;
    }
    PushUndo("Move");
    for (u32 node : nodes)
    {
        m_Rows.m_Nodes[node].m_Position = m_Rows.m_Nodes[node].m_Position + delta;
    }
    for (u32 f : frames)
    {
        m_Rows.m_Frames[f].m_Position = m_Rows.m_Frames[f].m_Position + delta;
    }
}

bool MockDocument::Connect(u32 outputSocket, u32 inputSocket)
{
    if (outputSocket >= m_Rows.m_Sockets.size() || inputSocket >= m_Rows.m_Sockets.size())
    {
        return false;
    }
    if (!ui::AreSocketsCompatible(m_Rows.m_Sockets[outputSocket].m_Type, m_Rows.m_Sockets[inputSocket].m_Type))
    {
        return false;
    }
    PushUndo("Connect");
    std::erase_if
    (
        m_Rows.m_Links,
        [&](const ui::LinkRow& l)
        {
            return l.m_ToSocket == inputSocket;
        }
    );
    m_Rows.m_Links.push_back({ outputSocket, inputSocket });
    return true;
}

void MockDocument::Disconnect(u32 link)
{
    if (link >= m_Rows.m_Links.size())
    {
        return;
    }
    PushUndo("Disconnect");
    m_Rows.m_Links.erase(m_Rows.m_Links.begin() + link);
}

void MockDocument::DeleteSelection(std::span<const u8> nodes, std::span<const u8> frames)
{
    const bool hasSelectedNode = std::any_of
    (
        nodes.begin(),
        nodes.end(),
        [](u8 v)
        {
            return v != 0;
        }
    );
    const bool hasSelectedFrame = std::any_of
    (
        frames.begin(),
        frames.end(),
        [](u8 v)
        {
            return v != 0;
        }
    );
    if (!hasSelectedNode && !hasSelectedFrame)
    {
        return;
    }
    PushUndo("Delete");
    MockGraphRows remaining;
    std::vector<u32> socketMap(m_Rows.m_Sockets.size(), ui::INVALID_INDEX);
    for (u32 i = 0; i < m_Rows.m_Nodes.size(); ++i)
    {
        if (i < nodes.size() && nodes[i])
        {
            continue;
        }
        ui::NodeRow node = m_Rows.m_Nodes[i];
        const u32 socketCount = static_cast<u32>(node.m_OutputCount) + node.m_InputCount;
        const u32 firstSocket = static_cast<u32>(remaining.m_Sockets.size());
        for (u32 s = 0; s < socketCount; ++s)
        {
            socketMap[node.m_FirstSocket + s] = firstSocket + s;
            remaining.m_Sockets.push_back(m_Rows.m_Sockets[node.m_FirstSocket + s]);
        }
        node.m_FirstSocket = firstSocket;
        remaining.m_Nodes.push_back(node);
        remaining.m_NodeKinds.push_back(m_Rows.m_NodeKinds[i]);
    }
    for (const ui::LinkRow& link : m_Rows.m_Links)
    {
        const u32 from = socketMap[link.m_FromSocket];
        const u32 to = socketMap[link.m_ToSocket];
        if (from != ui::INVALID_INDEX && to != ui::INVALID_INDEX)
        {
            remaining.m_Links.push_back({ from, to });
        }
    }
    for (u32 f = 0; f < m_Rows.m_Frames.size(); ++f)
    {
        if (f < frames.size() && frames[f])
        {
            continue;
        }
        remaining.m_Frames.push_back(m_Rows.m_Frames[f]);
        remaining.m_FrameTitles.push_back(m_Rows.m_FrameTitles[f]);
    }
    m_Rows = std::move(remaining);
    RebindFrameTitles();
}

void MockDocument::ToggleFlag(std::span<const u8> nodes, u32 flag)
{
    PushUndo(flag == ui::NODE_BYPASSED ? "Bypass" : "Toggle");
    for (u32 i = 0; i < m_Rows.m_Nodes.size() && i < nodes.size(); ++i)
    {
        if (nodes[i])
        {
            m_Rows.m_Nodes[i].m_Flags ^= flag;
        }
    }
}

void MockDocument::SetActiveNode(u32 node)
{
    PushUndo("Set active");
    for (ui::NodeRow& row : m_Rows.m_Nodes)
    {
        row.m_Flags &= ~ui::NODE_ACTIVE;
    }
    if (node < m_Rows.m_Nodes.size())
    {
        m_Rows.m_Nodes[node].m_Flags |= ui::NODE_ACTIVE;
    }
}

void MockDocument::SetNodeWidth(u32 node, f32 width)
{
    if (node >= m_Rows.m_Nodes.size() || m_Rows.m_Nodes[node].m_Width == width)
    {
        return;
    }
    const u32 key = 0x80000000u | node;
    if (key != m_CoalesceKey || m_Undo.empty())
    {
        PushUndo("Resize");
        m_CoalesceKey = key;
    }
    m_Rows.m_Nodes[node].m_Width = width;
}

void MockDocument::EditNodeFields(u32 node, std::span<const u8> selection, std::span<const ui::FieldEdit> edits)
{
    if (node >= m_Rows.m_Nodes.size())
    {
        return;
    }
    std::vector<u32> liveNodes(m_Rows.m_Nodes.size());
    std::vector<u32> selectedNodes;
    for (u32 i = 0; i < liveNodes.size(); ++i)
    {
        liveNodes[i] = i;
        if (i < selection.size() && selection[i])
        {
            selectedNodes.push_back(i);
        }
    }
    const NodeFieldChanges changes = PlanNodeFieldChanges(m_Rows.m_Nodes, liveNodes, node, selectedNodes, edits);
    if (!changes.m_Changes.empty())
    {
        PushUndo("Edit node");  // the mock keeps whole-snapshot undo; GraphDocument keeps the changed bytes only
        ApplyNodeFieldChanges(m_Rows.m_Nodes, changes, true);
    }
}

void MockDocument::SetSocketValue(u32 socket, f32 value)
{
    if (socket < m_Rows.m_Sockets.size() && m_Rows.m_Sockets[socket].m_Value != value)
    {
        if (socket != m_CoalesceKey || m_Undo.empty())  // one undo step per drag of a value
        {
            PushUndo("Edit value");
            m_CoalesceKey = socket;
        }
        m_Rows.m_Sockets[socket].m_Value = value;
    }
}

void MockDocument::SetSocketColor(u32 socket, const ui::ColorRgba& color)
{
    if (socket < m_Rows.m_Sockets.size() && m_Rows.m_Sockets[socket].m_Color != color)
    {
        PushUndo("Edit colour");
        m_Rows.m_Sockets[socket].m_Color = color;
    }
}

void MockDocument::WrapInFrame(std::span<const u8> nodes, const char* title)
{
    bool hasBounds = false;
    ui::Rect bounds{};
    for (u32 i = 0; i < m_Rows.m_Nodes.size() && i < nodes.size(); ++i)
    {
        if (!nodes[i])
        {
            continue;
        }
        const ui::NodeRow& node = m_Rows.m_Nodes[i];
        const f32 w = node.m_Width > 0.0f ? node.m_Width : ui::NODE_WIDTH;
        const f32 rowCount = static_cast<f32>(node.m_OutputCount + node.m_InputCount);
        const f32 h =
            ui::NODE_HEADER_HEIGHT + ui::NODE_PADDING * 1.5f + rowCount * ui::NODE_ROW_HEIGHT +
            ((node.m_Flags & ui::NODE_SHOW_PREVIEW) ? ui::NODE_PREVIEW_HEIGHT + ui::NODE_PADDING * 0.5f : 0.0f);
        const ui::Rect nodeRect = ui::MakeRect(node.m_Position, { w, h });
        bounds = hasBounds ? ui::RectUnion(bounds, nodeRect) : nodeRect;
        hasBounds = true;
    }
    if (!hasBounds)
    {
        return;
    }
    PushUndo("Frame");
    bounds = ui::ExpandRect(bounds, FRAME_PADDING);
    bounds.min.y -= ui::FRAME_HEADER_HEIGHT;
    AddFrame(title, bounds.min, ui::RectSize(bounds), static_cast<u8>(m_Rows.m_Frames.size() % 3));
}
}  // namespace editor
