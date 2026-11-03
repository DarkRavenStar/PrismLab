// source/editor/document_mock.cpp
// MockDocument: edits on plain arrays with whole-state snapshots for undo (cheap at demo sizes).
#include <algorithm>

#include <editor/document_mock.h>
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
    return { std::span<const ui::NodeRow>(m_Data.m_Nodes),
             std::span<const ui::SocketRow>(m_Data.m_Sockets),
             std::span<const ui::LinkRow>(m_Data.m_Links),
             std::span<const ui::FrameRow>(m_Data.m_Frames) };
}

void MockDocument::Rebind()
{
    for (std::size_t i = 0; i < m_Data.m_Frames.size() && i < m_Data.m_FrameTitles.size(); ++i)
    {
        m_Data.m_Frames[i].m_Title = m_Data.m_FrameTitles[i].c_str();
    }
}

void MockDocument::PushUndo(const char* label)
{
    if (m_Undo.size() >= UNDO_LIMIT)
    {
        m_Undo.erase(m_Undo.begin());
    }
    m_Undo.push_back({ m_Data, label });
    m_Redo.clear();
    m_CoalesceSocket = ui::INVALID_INDEX;
    ++m_Revision;
}

void MockDocument::Reset()
{
    m_Undo.clear();
    m_Redo.clear();
    Rebind();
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
    m_Redo.push_back({ std::move(m_Data), snapshot.m_Label });
    m_Data = std::move(snapshot.m_Data);
    Rebind();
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
    m_Undo.push_back({ std::move(m_Data), snapshot.m_Label });
    m_Data = std::move(snapshot.m_Data);
    Rebind();
    ++m_Revision;
    return true;
}

u32 MockDocument::AddNode(u32 kindIndex, ui::Vec2 pos)
{
    const NodeKind& kind = Catalogue()[kindIndex];
    PushUndo("Add node");
    ui::NodeRow node;
    node.m_Title = kind.m_Name;
    node.m_Category = kind.m_Category;
    node.m_Flags = kind.m_Flags;
    node.m_Position = pos;
    node.m_FirstSocket = static_cast<u32>(m_Data.m_Sockets.size());
    node.m_OutputCount = static_cast<u16>(kind.m_Outputs.size());
    node.m_InputCount = static_cast<u16>(kind.m_Inputs.size());
    node.m_PreviewColor = kind.m_PreviewColor;
    node.m_Badge = kind.m_Badge;
    for (const std::vector<SocketDecl>* side : { &kind.m_Outputs, &kind.m_Inputs })
    {
        for (const SocketDecl& d : *side)
        {
            m_Data.m_Sockets.push_back({ d.m_Name, d.m_Type, d.m_Shape, d.m_HasValue, d.m_Value, d.m_Color });
        }
    }
    m_Data.m_Nodes.push_back(node);
    m_Data.m_Kinds.push_back(kindIndex);
    return static_cast<u32>(m_Data.m_Nodes.size() - 1);
}

u32 MockDocument::AddReroute(ui::Vec2 pos, ui::SocketType type)
{
    PushUndo("Add reroute");
    ui::NodeRow node;
    node.m_Title = "Reroute";
    node.m_Category = ui::NodeCategory::LAYOUT;
    node.m_Flags = ui::NODE_REROUTE;
    node.m_Position = pos;
    node.m_FirstSocket = static_cast<u32>(m_Data.m_Sockets.size());
    node.m_OutputCount = 1;
    node.m_InputCount = 1;
    m_Data.m_Sockets.push_back({ "", type, ui::SocketShape::CIRCLE, false, 0.0f, {} });
    m_Data.m_Sockets.push_back({ "", type, ui::SocketShape::CIRCLE, false, 0.0f, {} });
    m_Data.m_Nodes.push_back(node);
    m_Data.m_Kinds.push_back(ui::INVALID_INDEX);
    return static_cast<u32>(m_Data.m_Nodes.size() - 1);
}

u32 MockDocument::AddFrame(const char* title, ui::Vec2 pos, ui::Vec2 size, u8 level)
{
    m_Data.m_FrameTitles.emplace_back(title);
    ui::FrameRow frame;
    frame.m_Position = pos;
    frame.m_Size = size;
    frame.m_NestingDepth = level;
    m_Data.m_Frames.push_back(frame);
    Rebind();
    return static_cast<u32>(m_Data.m_Frames.size() - 1);
}

void MockDocument::MoveSelection(std::span<const u32> nodes, std::span<const u32> frames, ui::Vec2 delta)
{
    if (nodes.empty() && frames.empty())
    {
        return;
    }
    PushUndo("Move");
    for (u32 n : nodes)
    {
        m_Data.m_Nodes[n].m_Position = m_Data.m_Nodes[n].m_Position + delta;
    }
    for (u32 f : frames)
    {
        m_Data.m_Frames[f].m_Position = m_Data.m_Frames[f].m_Position + delta;
    }
}

bool MockDocument::Connect(u32 outputSocket, u32 inputSocket)
{
    if (outputSocket >= m_Data.m_Sockets.size() || inputSocket >= m_Data.m_Sockets.size())
    {
        return false;
    }
    if (!ui::AreSocketsCompatible(m_Data.m_Sockets[outputSocket].m_Type, m_Data.m_Sockets[inputSocket].m_Type))
    {
        return false;
    }
    PushUndo("Connect");
    std::erase_if
    (
        m_Data.m_Links,
        [&](const ui::LinkRow& l)
        {
            return l.m_ToSocket == inputSocket;
        }
    );
    m_Data.m_Links.push_back({ outputSocket, inputSocket });
    return true;
}

void MockDocument::Disconnect(u32 link)
{
    if (link >= m_Data.m_Links.size())
    {
        return;
    }
    PushUndo("Disconnect");
    m_Data.m_Links.erase(m_Data.m_Links.begin() + link);
}

void MockDocument::DeleteSelection(std::span<const u8> nodes, std::span<const u8> frames)
{
    const bool anyNode = std::any_of
    (
        nodes.begin(),
        nodes.end(),
        [](u8 v)
        {
            return v != 0;
        }
    );
    const bool anyFrame = std::any_of
    (
        frames.begin(),
        frames.end(),
        [](u8 v)
        {
            return v != 0;
        }
    );
    if (!anyNode && !anyFrame)
    {
        return;
    }
    PushUndo("Delete");
    MockData out;
    std::vector<u32> socketMap(m_Data.m_Sockets.size(), ui::INVALID_INDEX);
    for (u32 i = 0; i < m_Data.m_Nodes.size(); ++i)
    {
        if (i < nodes.size() && nodes[i])
        {
            continue;
        }
        ui::NodeRow node = m_Data.m_Nodes[i];
        const u32 total = static_cast<u32>(node.m_OutputCount) + node.m_InputCount;
        const u32 first = static_cast<u32>(out.m_Sockets.size());
        for (u32 s = 0; s < total; ++s)
        {
            socketMap[node.m_FirstSocket + s] = first + s;
            out.m_Sockets.push_back(m_Data.m_Sockets[node.m_FirstSocket + s]);
        }
        node.m_FirstSocket = first;
        out.m_Nodes.push_back(node);
        out.m_Kinds.push_back(m_Data.m_Kinds[i]);
    }
    for (const ui::LinkRow& link : m_Data.m_Links)
    {
        const u32 from = socketMap[link.m_FromSocket];
        const u32 to = socketMap[link.m_ToSocket];
        if (from != ui::INVALID_INDEX && to != ui::INVALID_INDEX)
        {
            out.m_Links.push_back({ from, to });
        }
    }
    for (u32 f = 0; f < m_Data.m_Frames.size(); ++f)
    {
        if (f < frames.size() && frames[f])
        {
            continue;
        }
        out.m_Frames.push_back(m_Data.m_Frames[f]);
        out.m_FrameTitles.push_back(m_Data.m_FrameTitles[f]);
    }
    m_Data = std::move(out);
    Rebind();
}

void MockDocument::ToggleFlag(std::span<const u8> nodes, u32 flag)
{
    PushUndo(flag == ui::NODE_BYPASSED ? "Bypass" : "Toggle");
    for (u32 i = 0; i < m_Data.m_Nodes.size() && i < nodes.size(); ++i)
    {
        if (nodes[i])
        {
            m_Data.m_Nodes[i].m_Flags ^= flag;
        }
    }
}

void MockDocument::SetActive(u32 node)
{
    PushUndo("Set active");
    for (ui::NodeRow& n : m_Data.m_Nodes)
    {
        n.m_Flags &= ~ui::NODE_ACTIVE;
    }
    if (node < m_Data.m_Nodes.size())
    {
        m_Data.m_Nodes[node].m_Flags |= ui::NODE_ACTIVE;
    }
}

void MockDocument::SetNodeWidth(u32 node, f32 width)
{
    if (node >= m_Data.m_Nodes.size() || m_Data.m_Nodes[node].m_Width == width)
    {
        return;
    }
    const u32 key = 0x80000000u | node;
    if (key != m_CoalesceSocket || m_Undo.empty())
    {
        PushUndo("Resize");
        m_CoalesceSocket = key;
    }
    m_Data.m_Nodes[node].m_Width = width;
}

void MockDocument::SetSocketValue(u32 socket, f32 value)
{
    if (socket < m_Data.m_Sockets.size() && m_Data.m_Sockets[socket].m_Value != value)
    {
        if (socket != m_CoalesceSocket || m_Undo.empty())  // one undo step per drag of a value
        {
            PushUndo("Edit value");
            m_CoalesceSocket = socket;
        }
        m_Data.m_Sockets[socket].m_Value = value;
    }
}

void MockDocument::SetSocketColor(u32 socket, const ui::ColorRgba& color)
{
    if (socket < m_Data.m_Sockets.size() && m_Data.m_Sockets[socket].m_Color != color)
    {
        PushUndo("Edit colour");
        m_Data.m_Sockets[socket].m_Color = color;
    }
}

void MockDocument::WrapInFrame(std::span<const u8> nodes, const char* title)
{
    bool have = false;
    ui::Rect box{};
    for (u32 i = 0; i < m_Data.m_Nodes.size() && i < nodes.size(); ++i)
    {
        if (!nodes[i])
        {
            continue;
        }
        const ui::NodeRow& n = m_Data.m_Nodes[i];
        const f32 w = n.m_Width > 0.0f ? n.m_Width : ui::NODE_WIDTH;
        const f32 rows = static_cast<f32>(n.m_OutputCount + n.m_InputCount);
        const f32 h = ui::NODE_HEADER_HEIGHT + ui::NODE_PADDING * 1.5f + rows * ui::NODE_ROW_HEIGHT +
                      ((n.m_Flags & ui::NODE_SHOW_PREVIEW) ? ui::NODE_PREVIEW_HEIGHT + ui::NODE_PADDING * 0.5f : 0.0f);
        const ui::Rect r = ui::MakeRect(n.m_Position, { w, h });
        box = have ? ui::RectUnion(box, r) : r;
        have = true;
    }
    if (!have)
    {
        return;
    }
    PushUndo("Frame");
    box = ui::ExpandRect(box, FRAME_PADDING);
    box.min.y -= ui::FRAME_HEADER_HEIGHT;
    AddFrame(title, box.min, ui::RectSize(box), static_cast<u8>(m_Data.m_Frames.size() % 3));
}
}  // namespace editor
