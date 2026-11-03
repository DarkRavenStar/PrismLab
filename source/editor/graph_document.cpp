// source/editor/graph_document.cpp
// GraphDocument: engine::graph topology plus a UI sidecar, one undo timeline.
#include <algorithm>

#include <editor/catalogue.h>
#include <editor/graph_document.h>
#include <ui/Canvas.h>

namespace
{
using namespace editor;

constexpr std::size_t UNDO_LIMIT = 128;
constexpr f32 FRAME_PADDING = 28.0f;

graph::TypeRules MakeRules()
{
    const u32 count = static_cast<u32>(ui::SocketType::STRING_COUNT);
    graph::TypeRules rules = graph::MakeTypeRules(count, true);
    for (u32 from = 0; from < count; ++from)
    {
        for (u32 to = 0; to < count; ++to)
        {
            if (from != to && ui::AreSocketsCompatible(static_cast<ui::SocketType>(from), static_cast<ui::SocketType>(to)))
            {
                graph::AllowTypeConversion
                (
                    rules,
                    static_cast<graph::SocketTypeId>(from),
                    static_cast<graph::SocketTypeId>(to)
                );
            }
        }
    }
    return rules;
}

graph::Graph MakeGraph(const graph::TypeRules* rules)
{
    graph::GraphDesc desc;
    desc.m_TypeRules = rules ? *rules : MakeRules();
    return graph::CreateGraph(desc);
}

graph::SocketTypeId TypeOf(const ui::SocketRow& row)
{
    return static_cast<graph::SocketTypeId>(row.m_Type);
}
}  // namespace

namespace editor
{
GraphDocument::GraphDocument(const char* name, const std::vector<NodeKind>* kinds, const graph::TypeRules* rules)
    : m_Name(name)
    , m_Kinds(kinds ? kinds : &Catalogue())
    , m_Graph(MakeGraph(rules))
{
}

void GraphDocument::DecorateViewNode(u32, graph::NodeHandle, ui::NodeRow&) const
{
}

GraphDocument::~GraphDocument()
{
    graph::DestroyGraph(m_Graph);
}

void GraphDocument::FitSidecar(u32 nodeSlots, u32 socketSlots)
{
    if (m_Side.m_Nodes.size() < nodeSlots)
    {
        m_Side.m_Nodes.resize(nodeSlots);
        m_Side.m_Kinds.resize(nodeSlots, ui::INVALID_INDEX);
    }
    if (m_Side.m_Sockets.size() < socketSlots)
    {
        m_Side.m_Sockets.resize(socketSlots);
    }
}

    // Creates the graph node and its sidecar rows. Outputs first, then inputs (the canvas order).
u32 GraphDocument::CreateNode(
    const ui::NodeRow& row,
    u32 kind,
    const std::vector<ui::SocketRow>& outputs,
    const std::vector<ui::SocketRow>& inputs,
    const std::vector<graph::SocketTypeId>* outputTypes,
    const std::vector<graph::SocketTypeId>* inputTypes
)
{
    std::vector<graph::SocketTypeId> outTypes;
    std::vector<graph::SocketTypeId> inTypes;
    for (const ui::SocketRow& s : outputs)
    {
        outTypes.push_back(TypeOf(s));
    }
    for (const ui::SocketRow& s : inputs)
    {
        inTypes.push_back(TypeOf(s));
    }
    if (outputTypes)
    {
        outTypes = *outputTypes;
    }
    if (inputTypes)
    {
        inTypes = *inputTypes;
    }
    graph::NodeDesc desc;
    desc.m_Kind = kind;
    desc.m_InputTypes = inTypes;
    desc.m_OutputTypes = outTypes;
    graph::NodeHandle node;
    if (graph::AddNode(m_Graph, desc, &node) != graph::Error::NONE)
    {
        return ui::INVALID_INDEX;
    }
    u32 maxSocket = 0;
    for (u32 slot = 0; slot < outputs.size(); ++slot)
    {
        maxSocket = std::max(maxSocket, graph::FindSocket(m_Graph, node, graph::Direction::OUTPUT, slot).m_Index + 1);
    }
    for (u32 slot = 0; slot < inputs.size(); ++slot)
    {
        maxSocket = std::max(maxSocket, graph::FindSocket(m_Graph, node, graph::Direction::INPUT, slot).m_Index + 1);
    }
    FitSidecar(node.m_Index + 1, maxSocket);
    m_Side.m_Nodes[node.m_Index] = row;
    m_Side.m_Nodes[node.m_Index].m_OutputCount = static_cast<u16>(outputs.size());
    m_Side.m_Nodes[node.m_Index].m_InputCount = static_cast<u16>(inputs.size());
    m_Side.m_Kinds[node.m_Index] = kind;
    for (u32 slot = 0; slot < outputs.size(); ++slot)
    {
        m_Side.m_Sockets[graph::FindSocket(m_Graph, node, graph::Direction::OUTPUT, slot).m_Index] = outputs[slot];
    }
    for (u32 slot = 0; slot < inputs.size(); ++slot)
    {
        m_Side.m_Sockets[graph::FindSocket(m_Graph, node, graph::Direction::INPUT, slot).m_Index] = inputs[slot];
    }
    return node.m_Index;
}

GraphDocument::GraphDocument(const char* name, const MockData& source)
    : GraphDocument(name)
{
    std::vector<graph::SocketHandle> socketOf(source.m_Sockets.size());
    for (u32 i = 0; i < source.m_Nodes.size(); ++i)
    {
        const ui::NodeRow& row = source.m_Nodes[i];
        std::vector<ui::SocketRow> outputs
        (
            source.m_Sockets.begin() + row.m_FirstSocket,
            source.m_Sockets.begin() + row.m_FirstSocket + row.m_OutputCount
        );
        std::vector<ui::SocketRow> inputs
        (
            source.m_Sockets.begin() + row.m_FirstSocket + row.m_OutputCount,
            source.m_Sockets.begin() + row.m_FirstSocket + row.m_OutputCount + row.m_InputCount
        );
        const u32 slot = CreateNode(row, source.m_Kinds[i], outputs, inputs);
        graph::NodeHandle handle;
        handle.m_Index = slot;
        handle.m_Generation = m_Graph.m_Nodes.m_Pool.m_Generations[slot];
        for (u32 s = 0; s < row.m_OutputCount; ++s)
        {
            socketOf[row.m_FirstSocket + s] = graph::FindSocket(m_Graph, handle, graph::Direction::OUTPUT, s);
        }
        for (u32 s = 0; s < row.m_InputCount; ++s)
        {
            socketOf[row.m_FirstSocket + row.m_OutputCount + s] =
                graph::FindSocket(m_Graph, handle, graph::Direction::INPUT, s);
        }
    }
    for (const ui::LinkRow& link : source.m_Links)
    {
        graph::AddLinkUnchecked(m_Graph, socketOf[link.m_FromSocket], socketOf[link.m_ToSocket], nullptr);
    }
    m_Side.m_Frames = source.m_Frames;
    m_Side.m_FrameTitles = source.m_FrameTitles;
    RebindFrames();
    graph::ClearHistory(m_Graph);
    Touch();
}

void GraphDocument::RebindFrames()
{
    for (std::size_t i = 0; i < m_Side.m_Frames.size() && i < m_Side.m_FrameTitles.size(); ++i)
    {
        m_Side.m_Frames[i].m_Title = m_Side.m_FrameTitles[i].c_str();
    }
}

void GraphDocument::EnsureView() const
{
    if (m_BuiltRevision == m_Revision)
    {
        return;
    }
    m_BuiltRevision = m_Revision;
    m_ViewNodes.clear();
    m_ViewSockets.clear();
    m_ViewLinks.clear();
    m_NodeHandles.clear();
    m_SocketHandles.clear();
    m_LinkHandles.clear();
    m_NodeKinds.clear();
    graph::ListNodes(m_Graph, m_NodeHandles);
    std::vector<u32> socketToView(m_Graph.m_Sockets.m_Pool.m_Capacity, ui::INVALID_INDEX);
    for (graph::NodeHandle handle : m_NodeHandles)
    {
        ui::NodeRow row = m_Side.m_Nodes[handle.m_Index];
        row.m_FirstSocket = static_cast<u32>(m_ViewSockets.size());
        for (u32 s = 0; s < row.m_OutputCount; ++s)
        {
            const graph::SocketHandle socket = graph::FindSocket(m_Graph, handle, graph::Direction::OUTPUT, s);
            socketToView[socket.m_Index] = static_cast<u32>(m_ViewSockets.size());
            m_ViewSockets.push_back(m_Side.m_Sockets[socket.m_Index]);
            m_SocketHandles.push_back(socket);
        }
        for (u32 s = 0; s < row.m_InputCount; ++s)
        {
            const graph::SocketHandle socket = graph::FindSocket(m_Graph, handle, graph::Direction::INPUT, s);
            socketToView[socket.m_Index] = static_cast<u32>(m_ViewSockets.size());
            m_ViewSockets.push_back(m_Side.m_Sockets[socket.m_Index]);
            m_SocketHandles.push_back(socket);
        }
        DecorateViewNode(static_cast<u32>(m_ViewNodes.size()), handle, row);
        m_ViewNodes.push_back(row);
        m_NodeKinds.push_back(m_Side.m_Kinds[handle.m_Index]);
    }
    std::vector<graph::LinkHandle> links;
    graph::ListLinks(m_Graph, links);
    for (graph::LinkHandle handle : links)
    {
        graph::LinkRecord record;
        if (graph::GetLink(m_Graph, handle, &record) == graph::Error::NONE)
        {
            m_ViewLinks.push_back({ socketToView[record.m_FromSocket.m_Index], socketToView[record.m_ToSocket.m_Index] });
            m_LinkHandles.push_back(handle);
        }
    }
}

ui::GraphView GraphDocument::View() const
{
    EnsureView();
    return { std::span<const ui::NodeRow>(m_ViewNodes),
             std::span<const ui::SocketRow>(m_ViewSockets),
             std::span<const ui::LinkRow>(m_ViewLinks),
             std::span<const ui::FrameRow>(m_Side.m_Frames) };
}

u32 GraphDocument::KindOf(u32 node) const
{
    EnsureView();
    return node < m_NodeKinds.size() ? m_NodeKinds[node] : ui::INVALID_INDEX;
}

graph::NodeHandle GraphDocument::NodeAt(u32 viewIndex) const
{
    EnsureView();
    return viewIndex < m_NodeHandles.size() ? m_NodeHandles[viewIndex] : graph::NodeHandle{};
}

void GraphDocument::PushEntry(const char* label, bool graphStep, bool uiSnapshot)
{
    Entry entry;
    entry.m_Label = label;
    entry.m_Graph = graphStep;
    entry.m_Ui = uiSnapshot;
    if (uiSnapshot)
    {
        entry.m_Snapshot = m_Side;
    }
    if (m_Undo.size() >= UNDO_LIMIT)
    {
        m_Undo.erase(m_Undo.begin());
    }
    m_Undo.push_back(std::move(entry));
    m_Redo.clear();
    m_CoalesceSocket = ui::INVALID_INDEX;
    Touch();
}

u32 GraphDocument::AddNode(u32 kindIndex, ui::Vec2 pos)
{
    const NodeKind& kind = (*m_Kinds)[kindIndex];
    ui::NodeRow row;
    row.m_Title = kind.m_Name;
    row.m_Category = kind.m_Category;
    row.m_Flags = kind.m_Flags;
    row.m_Position = pos;
    row.m_PreviewColor = kind.m_PreviewColor;
    row.m_Badge = kind.m_Badge;
    auto toRows = [](const std::vector<SocketDecl>& decls)
    {
        std::vector<ui::SocketRow> rows;
        for (const SocketDecl& d : decls)
        {
            rows.push_back({ d.m_Name, d.m_Type, d.m_Shape, d.m_HasValue, d.m_Value, d.m_Color });
        }
        return rows;
    };
    auto toTypes = [](const std::vector<SocketDecl>& decls)
    {
        std::vector<graph::SocketTypeId> ids;
        for (const SocketDecl& d : decls)
        {
            ids.push_back(d.m_TypeId != 0xff ? d.m_TypeId : static_cast<graph::SocketTypeId>(d.m_Type));
        }
        return ids;
    };
    const std::vector<graph::SocketTypeId> outTypes = toTypes(kind.m_Outputs);
    const std::vector<graph::SocketTypeId> inTypes = toTypes(kind.m_Inputs);
    graph::BeginCommandGroup(m_Graph);
    const u32 slot = CreateNode(row, kindIndex, toRows(kind.m_Outputs), toRows(kind.m_Inputs), &outTypes, &inTypes);
    graph::EndCommandGroup(m_Graph);
    PushEntry("Add node", true, false);
    EnsureView();
    for (u32 i = 0; i < m_NodeHandles.size(); ++i)
    {
        if (m_NodeHandles[i].m_Index == slot)
        {
            return i;
        }
    }
    return ui::INVALID_INDEX;
}

u32 GraphDocument::AddReroute(ui::Vec2 pos, ui::SocketType type)
{
    ui::NodeRow row;
    row.m_Title = "Reroute";
    row.m_Category = ui::NodeCategory::LAYOUT;
    row.m_Flags = ui::NODE_REROUTE;
    row.m_Position = pos;
    const ui::SocketRow socket{ "", type, ui::SocketShape::CIRCLE, false, 0.0f, {} };
    graph::BeginCommandGroup(m_Graph);
    const u32 slot = CreateNode(row, ui::INVALID_INDEX, { socket }, { socket });
    graph::EndCommandGroup(m_Graph);
    PushEntry("Add reroute", true, false);
    EnsureView();
    for (u32 i = 0; i < m_NodeHandles.size(); ++i)
    {
        if (m_NodeHandles[i].m_Index == slot)
        {
            return i;
        }
    }
    return ui::INVALID_INDEX;
}

void GraphDocument::MoveSelection(std::span<const u32> nodes, std::span<const u32> frames, ui::Vec2 delta)
{
    if (nodes.empty() && frames.empty())
    {
        return;
    }
    PushEntry("Move", false, true);
    for (u32 n : nodes)
    {
        const graph::NodeHandle handle = NodeAt(n);
        if (handle.m_Generation != 0)
        {
            m_Side.m_Nodes[handle.m_Index].m_Position = m_Side.m_Nodes[handle.m_Index].m_Position + delta;
        }
    }
    for (u32 f : frames)
    {
        m_Side.m_Frames[f].m_Position = m_Side.m_Frames[f].m_Position + delta;
    }
    Touch();
}

bool GraphDocument::Connect(u32 outputSocket, u32 inputSocket)
{
    EnsureView();
    if (outputSocket >= m_SocketHandles.size() || inputSocket >= m_SocketHandles.size())
    {
        return false;
    }
    const graph::SocketHandle from = m_SocketHandles[outputSocket];
    const graph::SocketHandle to = m_SocketHandles[inputSocket];
    u32 occupied = ui::INVALID_INDEX;
    for (u32 l = 0; l < m_ViewLinks.size(); ++l)
    {
        if (m_ViewLinks[l].m_ToSocket == inputSocket)
        {
            occupied = l;
        }
    }
    graph::BeginCommandGroup(m_Graph);
    if (occupied != ui::INVALID_INDEX)
    {
        graph::RemoveLink(m_Graph, m_LinkHandles[occupied]);
    }
    const graph::Error error = graph::AddLink(m_Graph, from, to, nullptr);
    graph::EndCommandGroup(m_Graph);
    if (error != graph::Error::NONE)
    {
        if (occupied != ui::INVALID_INDEX)
        {
            graph::Undo(m_Graph);  // put the replaced link back: the group held only the removal
        }
        Touch();
        return false;
    }
    PushEntry("Connect", true, false);
    return true;
}

void GraphDocument::Disconnect(u32 link)
{
    EnsureView();
    if (link >= m_LinkHandles.size())
    {
        return;
    }
    graph::BeginCommandGroup(m_Graph);
    graph::RemoveLink(m_Graph, m_LinkHandles[link]);
    graph::EndCommandGroup(m_Graph);
    PushEntry("Disconnect", true, false);
}

void GraphDocument::DeleteSelection(std::span<const u8> nodes, std::span<const u8> frames)
{
    EnsureView();
    std::vector<graph::NodeHandle> doomed;
    for (u32 i = 0; i < m_NodeHandles.size() && i < nodes.size(); ++i)
    {
        if (nodes[i])
        {
            doomed.push_back(m_NodeHandles[i]);
        }
    }
    const bool anyFrame = std::any_of
    (
        frames.begin(),
        frames.end(),
        [](u8 v)
        {
            return v != 0;
        }
    );
    if (doomed.empty() && !anyFrame)
    {
        return;
    }
    if (!doomed.empty())
    {
        graph::BeginCommandGroup(m_Graph);
        for (graph::NodeHandle handle : doomed)
        {
            graph::RemoveNode(m_Graph, handle);
        }
        graph::EndCommandGroup(m_Graph);
    }
    PushEntry("Delete", !doomed.empty(), anyFrame);
    if (anyFrame)
    {
        Sidecar& side = m_Side;
        std::vector<ui::FrameRow> keep;
        std::vector<std::string> keepTitles;
        for (u32 f = 0; f < side.m_Frames.size(); ++f)
        {
            if (f < frames.size() && frames[f])
            {
                continue;
            }
            keep.push_back(side.m_Frames[f]);
            keepTitles.push_back(side.m_FrameTitles[f]);
        }
        side.m_Frames = std::move(keep);
        side.m_FrameTitles = std::move(keepTitles);
        RebindFrames();
        Touch();
    }
}

void GraphDocument::ToggleFlag(std::span<const u8> nodes, u32 flag)
{
    PushEntry(flag == ui::NODE_BYPASSED ? "Bypass" : "Toggle", false, true);
    EnsureView();
    for (u32 i = 0; i < m_NodeHandles.size() && i < nodes.size(); ++i)
    {
        if (nodes[i])
        {
            m_Side.m_Nodes[m_NodeHandles[i].m_Index].m_Flags ^= flag;
        }
    }
    Touch();
}

void GraphDocument::SetActive(u32 node)
{
    EnsureView();
    const graph::NodeHandle target = NodeAt(node);
    PushEntry("Set active", false, true);
    for (graph::NodeHandle handle : m_NodeHandles)
    {
        m_Side.m_Nodes[handle.m_Index].m_Flags &= ~ui::NODE_ACTIVE;
    }
    if (target.m_Generation != 0)
    {
        m_Side.m_Nodes[target.m_Index].m_Flags |= ui::NODE_ACTIVE;
    }
    Touch();
}

void GraphDocument::SetNodeWidth(u32 node, f32 width)
{
    const graph::NodeHandle handle = NodeAt(node);
    if (handle.m_Generation == 0 || m_Side.m_Nodes[handle.m_Index].m_Width == width)
    {
        return;
    }
    const u32 key = 0x80000000u | node;
    if (key != m_CoalesceSocket || m_Undo.empty())
    {
        PushEntry("Resize", false, true);
        m_CoalesceSocket = key;
    }
    m_Side.m_Nodes[handle.m_Index].m_Width = width;
    Touch();
}

void GraphDocument::SetSocketValue(u32 socket, f32 value)
{
    EnsureView();
    if (socket >= m_SocketHandles.size())
    {
        return;
    }
    ui::SocketRow& row = m_Side.m_Sockets[m_SocketHandles[socket].m_Index];
    if (row.m_Value == value)
    {
        return;
    }
    if (socket == m_CoalesceSocket && !m_Undo.empty())  // one undo step per drag of a value
    {
        Touch();
    }
    else
    {
        PushEntry("Edit value", false, true);
        m_CoalesceSocket = socket;
    }
    m_Side.m_Sockets[m_SocketHandles[socket].m_Index].m_Value = value;
    Touch();
}

void GraphDocument::SetSocketColor(u32 socket, const ui::ColorRgba& color)
{
    EnsureView();
    if (socket >= m_SocketHandles.size() || m_Side.m_Sockets[m_SocketHandles[socket].m_Index].m_Color == color)
    {
        return;
    }
    PushEntry("Edit colour", false, true);
    m_Side.m_Sockets[m_SocketHandles[socket].m_Index].m_Color = color;
    Touch();
}

void GraphDocument::WrapInFrame(std::span<const u8> nodes, const char* title)
{
    EnsureView();
    bool have = false;
    ui::Rect box{};
    for (u32 i = 0; i < m_ViewNodes.size() && i < nodes.size(); ++i)
    {
        if (!nodes[i])
        {
            continue;
        }
        const ui::NodeRow& n = m_ViewNodes[i];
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
    PushEntry("Frame", false, true);
    box = ui::ExpandRect(box, FRAME_PADDING);
    box.min.y -= ui::FRAME_HEADER_HEIGHT;
    m_Side.m_FrameTitles.emplace_back(title);
    ui::FrameRow frame;
    frame.m_Position = box.min;
    frame.m_Size = ui::RectSize(box);
    frame.m_NestingDepth = static_cast<u8>(m_Side.m_Frames.size() % 3);
    m_Side.m_Frames.push_back(frame);
    RebindFrames();
    Touch();
}

bool GraphDocument::Undo()
{
    if (m_Undo.empty())
    {
        return false;
    }
    Entry entry = std::move(m_Undo.back());
    m_Undo.pop_back();
    Entry redo;
    redo.m_Label = entry.m_Label;
    redo.m_Graph = entry.m_Graph;
    redo.m_Ui = entry.m_Ui;
    if (entry.m_Ui)
    {
        redo.m_Snapshot = std::move(m_Side);
        m_Side = std::move(entry.m_Snapshot);
        RebindFrames();
    }
    if (entry.m_Graph)
    {
        graph::Undo(m_Graph);
    }
    m_Redo.push_back(std::move(redo));
    m_CoalesceSocket = ui::INVALID_INDEX;
    Touch();
    return true;
}

bool GraphDocument::Redo()
{
    if (m_Redo.empty())
    {
        return false;
    }
    Entry entry = std::move(m_Redo.back());
    m_Redo.pop_back();
    Entry undo;
    undo.m_Label = entry.m_Label;
    undo.m_Graph = entry.m_Graph;
    undo.m_Ui = entry.m_Ui;
    if (entry.m_Ui)
    {
        undo.m_Snapshot = std::move(m_Side);
        m_Side = std::move(entry.m_Snapshot);
        RebindFrames();
    }
    if (entry.m_Graph)
    {
        graph::Redo(m_Graph);
    }
    m_Undo.push_back(std::move(undo));
    m_CoalesceSocket = ui::INVALID_INDEX;
    Touch();
    return true;
}

}  // namespace editor
