// source/editor/GraphDocument.cpp
// GraphDocument: engine::graph topology plus a UI sidecar, one undo timeline.
#include <algorithm>

#include <editor/GraphDocument.h>
#include <editor/MockNodeKinds.h>
#include <editor/NodeSettingsInspector.h>
#include <ui/Canvas.h>

namespace
{
using namespace editor;

constexpr std::size_t UNDO_LIMIT = 128;
constexpr f32 FRAME_PADDING = 28.0f;

graph::TypeRules MakeTypeRules()
{
    const u32 count = static_cast<u32>(ui::SocketType::STRING_COUNT);
    graph::TypeRules rules = graph::MakeTypeRules(count, true);
    for (u32 from = 0; from < count; ++from)
    {
        for (u32 to = 0; to < count; ++to)
        {
            if (from != to &&
                ui::AreSocketsCompatible(static_cast<ui::SocketType>(from), static_cast<ui::SocketType>(to)))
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
    desc.m_TypeRules = rules ? *rules : MakeTypeRules();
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
    , m_Kinds(kinds ? kinds : &MockNodeKinds())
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

void GraphDocument::GrowSidecar(u32 nodeSlots, u32 socketSlots)
{
    if (m_Sidecar.m_Nodes.size() < nodeSlots)
    {
        m_Sidecar.m_Nodes.resize(nodeSlots);
        m_Sidecar.m_NodeKinds.resize(nodeSlots, ui::INVALID_INDEX);
    }
    if (m_Sidecar.m_Sockets.size() < socketSlots)
    {
        m_Sidecar.m_Sockets.resize(socketSlots);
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
    std::vector<graph::SocketTypeId> resolvedOutputTypes;
    std::vector<graph::SocketTypeId> resolvedInputTypes;
    for (const ui::SocketRow& s : outputs)
    {
        resolvedOutputTypes.push_back(TypeOf(s));
    }
    for (const ui::SocketRow& s : inputs)
    {
        resolvedInputTypes.push_back(TypeOf(s));
    }
    if (outputTypes)
    {
        resolvedOutputTypes = *outputTypes;
    }
    if (inputTypes)
    {
        resolvedInputTypes = *inputTypes;
    }
    graph::NodeDesc desc;
    desc.m_Kind = kind;
    desc.m_InputTypes = resolvedInputTypes;
    desc.m_OutputTypes = resolvedOutputTypes;
    graph::NodeHandle node;
    if (graph::AddNode(m_Graph, desc, &node) != graph::Error::NONE)
    {
        return ui::INVALID_INDEX;
    }
    u32 socketSlotCount = 0;
    for (u32 slot = 0; slot < outputs.size(); ++slot)
    {
        socketSlotCount =
            std::max(socketSlotCount, graph::FindSocket(m_Graph, node, graph::Direction::OUTPUT, slot).m_Index + 1);
    }
    for (u32 slot = 0; slot < inputs.size(); ++slot)
    {
        socketSlotCount =
            std::max(socketSlotCount, graph::FindSocket(m_Graph, node, graph::Direction::INPUT, slot).m_Index + 1);
    }
    GrowSidecar(node.m_Index + 1, socketSlotCount);
    m_Sidecar.m_Nodes[node.m_Index] = row;
    m_Sidecar.m_Nodes[node.m_Index].m_OutputCount = static_cast<u16>(outputs.size());
    m_Sidecar.m_Nodes[node.m_Index].m_InputCount = static_cast<u16>(inputs.size());
    m_Sidecar.m_NodeKinds[node.m_Index] = kind;
    for (u32 slot = 0; slot < outputs.size(); ++slot)
    {
        m_Sidecar.m_Sockets[graph::FindSocket(m_Graph, node, graph::Direction::OUTPUT, slot).m_Index] = outputs[slot];
    }
    for (u32 slot = 0; slot < inputs.size(); ++slot)
    {
        m_Sidecar.m_Sockets[graph::FindSocket(m_Graph, node, graph::Direction::INPUT, slot).m_Index] = inputs[slot];
    }
    return node.m_Index;
}

GraphDocument::GraphDocument(const char* name, const MockGraphRows& source)
    : GraphDocument(name)
{
    std::vector<graph::SocketHandle> socketHandles(source.m_Sockets.size());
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
        const u32 slot = CreateNode(row, source.m_NodeKinds[i], outputs, inputs);
        graph::NodeHandle handle;
        handle.m_Index = slot;
        handle.m_Generation = m_Graph.m_Nodes.m_Pool.m_Generations[slot];
        for (u32 s = 0; s < row.m_OutputCount; ++s)
        {
            socketHandles[row.m_FirstSocket + s] = graph::FindSocket(m_Graph, handle, graph::Direction::OUTPUT, s);
        }
        for (u32 s = 0; s < row.m_InputCount; ++s)
        {
            socketHandles[row.m_FirstSocket + row.m_OutputCount + s] =
                graph::FindSocket(m_Graph, handle, graph::Direction::INPUT, s);
        }
    }
    for (const ui::LinkRow& link : source.m_Links)
    {
        graph::AddLinkUnchecked(m_Graph, socketHandles[link.m_FromSocket], socketHandles[link.m_ToSocket], nullptr);
    }
    m_Sidecar.m_Frames = source.m_Frames;
    m_Sidecar.m_FrameTitles = source.m_FrameTitles;
    RebindFrameTitles();
    graph::ClearHistory(m_Graph);
    BumpRevision();
}

void GraphDocument::RebindFrameTitles()
{
    for (std::size_t i = 0; i < m_Sidecar.m_Frames.size() && i < m_Sidecar.m_FrameTitles.size(); ++i)
    {
        m_Sidecar.m_Frames[i].m_Title = m_Sidecar.m_FrameTitles[i].c_str();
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
    m_ViewNodeKinds.clear();
    graph::ListNodes(m_Graph, m_NodeHandles);
    std::vector<u32> socketToView(m_Graph.m_Sockets.m_Pool.m_Capacity, ui::INVALID_INDEX);
    for (graph::NodeHandle handle : m_NodeHandles)
    {
        ui::NodeRow row = m_Sidecar.m_Nodes[handle.m_Index];
        row.m_FirstSocket = static_cast<u32>(m_ViewSockets.size());
        for (u32 s = 0; s < row.m_OutputCount; ++s)
        {
            const graph::SocketHandle socket = graph::FindSocket(m_Graph, handle, graph::Direction::OUTPUT, s);
            socketToView[socket.m_Index] = static_cast<u32>(m_ViewSockets.size());
            m_ViewSockets.push_back(m_Sidecar.m_Sockets[socket.m_Index]);
            m_SocketHandles.push_back(socket);
        }
        for (u32 s = 0; s < row.m_InputCount; ++s)
        {
            const graph::SocketHandle socket = graph::FindSocket(m_Graph, handle, graph::Direction::INPUT, s);
            socketToView[socket.m_Index] = static_cast<u32>(m_ViewSockets.size());
            m_ViewSockets.push_back(m_Sidecar.m_Sockets[socket.m_Index]);
            m_SocketHandles.push_back(socket);
        }
        DecorateViewNode(static_cast<u32>(m_ViewNodes.size()), handle, row);
        m_ViewNodes.push_back(row);
        m_ViewNodeKinds.push_back(m_Sidecar.m_NodeKinds[handle.m_Index]);
    }
    std::vector<graph::LinkHandle> links;
    graph::ListLinks(m_Graph, links);
    for (graph::LinkHandle handle : links)
    {
        graph::LinkRecord record;
        if (graph::GetLink(m_Graph, handle, &record) == graph::Error::NONE)
        {
            m_ViewLinks.push_back({ socketToView[record.m_FromSocket.m_Index], socketToView[record.m_ToSocket.m_Index] }
            );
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
             std::span<const ui::FrameRow>(m_Sidecar.m_Frames) };
}

u32 GraphDocument::NodeKindIndex(u32 node) const
{
    EnsureView();
    return node < m_ViewNodeKinds.size() ? m_ViewNodeKinds[node] : ui::INVALID_INDEX;
}

graph::NodeHandle GraphDocument::NodeAt(u32 viewIndex) const
{
    EnsureView();
    return viewIndex < m_NodeHandles.size() ? m_NodeHandles[viewIndex] : graph::NodeHandle{};
}

void GraphDocument::PushEntry(const char* label, bool graphStep, bool uiSnapshot)
{
    UndoEntry entry;
    entry.m_Label = label;
    entry.m_HasGraphStep = graphStep;
    entry.m_HasUiSnapshot = uiSnapshot;
    if (uiSnapshot)
    {
        entry.m_Snapshot = m_Sidecar;
    }
    if (m_Undo.size() >= UNDO_LIMIT)
    {
        m_Undo.erase(m_Undo.begin());
    }
    m_Undo.push_back(std::move(entry));
    m_Redo.clear();
    m_CoalesceKey = ui::INVALID_INDEX;
    m_FieldCoalesceKey = 0;
    BumpRevision();
}

u32 GraphDocument::AddNode(u32 kindIndex, ui::Vec2 pos)
{
    if (kindIndex >= m_Kinds->size())
    {
        return ui::INVALID_INDEX;  // an unknown kind name gives an invalid kind index: refuse it, do not read past the table
    }
    const NodeKind& kind = (*m_Kinds)[kindIndex];
    ui::NodeRow row;
    row.m_Title = kind.m_Name;
    row.m_Category = kind.m_Category;
    row.m_Flags = kind.m_Flags;
    row.m_Position = pos;
    row.m_PreviewColor = kind.m_PreviewColor;
    row.m_Badge = kind.m_Badge;
    auto toRows = [](const std::vector<SocketDeclaration>& declarations)
    {
        std::vector<ui::SocketRow> rows;
        for (const SocketDeclaration& declaration : declarations)
        {
            rows.push_back({ declaration.m_Name,
                             declaration.m_Type,
                             declaration.m_Shape,
                             declaration.m_HasValue,
                             declaration.m_Value,
                             declaration.m_Color });
        }
        return rows;
    };
    auto toTypes = [](const std::vector<SocketDeclaration>& declarations)
    {
        std::vector<graph::SocketTypeId> ids;
        for (const SocketDeclaration& declaration : declarations)
        {
            ids.push_back
            (
                declaration.m_TypeId != 0xff ? declaration.m_TypeId
                                             : static_cast<graph::SocketTypeId>(declaration.m_Type)
            );
        }
        return ids;
    };
    const std::vector<graph::SocketTypeId> outputTypes = toTypes(kind.m_Outputs);
    const std::vector<graph::SocketTypeId> inputTypes = toTypes(kind.m_Inputs);
    graph::BeginCommandGroup(m_Graph);
    const u32 slot =
        CreateNode(row, kindIndex, toRows(kind.m_Outputs), toRows(kind.m_Inputs), &outputTypes, &inputTypes);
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
    for (u32 node : nodes)
    {
        const graph::NodeHandle handle = NodeAt(node);
        if (handle.m_Generation != 0)
        {
            m_Sidecar.m_Nodes[handle.m_Index].m_Position = m_Sidecar.m_Nodes[handle.m_Index].m_Position + delta;
        }
    }
    for (u32 f : frames)
    {
        m_Sidecar.m_Frames[f].m_Position = m_Sidecar.m_Frames[f].m_Position + delta;
    }
    BumpRevision();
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
    u32 replacedLink = ui::INVALID_INDEX;
    for (u32 l = 0; l < m_ViewLinks.size(); ++l)
    {
        if (m_ViewLinks[l].m_ToSocket == inputSocket)
        {
            replacedLink = l;
        }
    }
    graph::BeginCommandGroup(m_Graph);
    if (replacedLink != ui::INVALID_INDEX)
    {
        graph::RemoveLink(m_Graph, m_LinkHandles[replacedLink]);
    }
    const graph::Error error = graph::AddLink(m_Graph, from, to, nullptr);
    if (error != graph::Error::NONE)
    {
        // A failed edit leaves no step: the group is reverted and dropped, so the replaced link is back and the graph history
        // holds nothing for it. (graph::Undo would keep the group as a redo step the editor does not know about.)
        graph::CancelCommandGroup(m_Graph);
        if (replacedLink != ui::INVALID_INDEX)
        {
            // Removing the old link already dropped the graph's redo tail, so the editor's redo entries have no graph steps left.
            m_Redo.clear();
        }
        BumpRevision();
        return false;
    }
    graph::EndCommandGroup(m_Graph);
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
    std::vector<graph::NodeHandle> removedNodes;
    for (u32 i = 0; i < m_NodeHandles.size() && i < nodes.size(); ++i)
    {
        if (nodes[i])
        {
            removedNodes.push_back(m_NodeHandles[i]);
        }
    }
    const bool hasSelectedFrame = std::any_of
    (
        frames.begin(),
        frames.end(),
        [](u8 v)
        {
            return v != 0;
        }
    );
    if (removedNodes.empty() && !hasSelectedFrame)
    {
        return;
    }
    if (!removedNodes.empty())
    {
        graph::BeginCommandGroup(m_Graph);
        for (graph::NodeHandle handle : removedNodes)
        {
            graph::RemoveNode(m_Graph, handle);
        }
        graph::EndCommandGroup(m_Graph);
    }
    PushEntry("Delete", !removedNodes.empty(), hasSelectedFrame);
    if (hasSelectedFrame)
    {
        Sidecar& sidecar = m_Sidecar;
        std::vector<ui::FrameRow> keptFrames;
        std::vector<std::string> keptFrameTitles;
        for (u32 f = 0; f < sidecar.m_Frames.size(); ++f)
        {
            if (f < frames.size() && frames[f])
            {
                continue;
            }
            keptFrames.push_back(sidecar.m_Frames[f]);
            keptFrameTitles.push_back(sidecar.m_FrameTitles[f]);
        }
        sidecar.m_Frames = std::move(keptFrames);
        sidecar.m_FrameTitles = std::move(keptFrameTitles);
        RebindFrameTitles();
        BumpRevision();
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
            m_Sidecar.m_Nodes[m_NodeHandles[i].m_Index].m_Flags ^= flag;
        }
    }
    BumpRevision();
}

void GraphDocument::SetActiveNode(u32 node)
{
    EnsureView();
    const graph::NodeHandle target = NodeAt(node);
    PushEntry("Set active", false, true);
    for (graph::NodeHandle handle : m_NodeHandles)
    {
        m_Sidecar.m_Nodes[handle.m_Index].m_Flags &= ~ui::NODE_ACTIVE;
    }
    if (target.m_Generation != 0)
    {
        m_Sidecar.m_Nodes[target.m_Index].m_Flags |= ui::NODE_ACTIVE;
    }
    BumpRevision();
}

void GraphDocument::SetNodeWidth(u32 node, f32 width)
{
    const graph::NodeHandle handle = NodeAt(node);
    if (handle.m_Generation == 0 || m_Sidecar.m_Nodes[handle.m_Index].m_Width == width)
    {
        return;
    }
    const u32 key = 0x80000000u | node;
    if (key != m_CoalesceKey || m_Undo.empty())
    {
        PushEntry("Resize", false, true);
        m_CoalesceKey = key;
    }
    m_Sidecar.m_Nodes[handle.m_Index].m_Width = width;
    BumpRevision();
}

void GraphDocument::EditNodeFields(u32 node, std::span<const u8> selection, std::span<const ui::FieldEdit> edits)
{
    EnsureView();
    if (NodeAt(node).m_Generation == 0 || edits.empty())
    {
        return;
    }
    // The plan works on view indices over the sidecar rows by slot, so translate through the handles.
    std::vector<u32> liveSlots;
    std::vector<u32> selectedSlots;
    for (u32 i = 0; i < m_NodeHandles.size(); ++i)
    {
        liveSlots.push_back(m_NodeHandles[i].m_Index);
        if (i < selection.size() && selection[i])
        {
            selectedSlots.push_back(m_NodeHandles[i].m_Index);
        }
    }
    NodeFieldChanges changes = PlanNodeFieldChanges
    (
        m_Sidecar.m_Nodes,
        liveSlots,
        NodeAt(node).m_Index,
        selectedSlots,
        edits
    );
    if (changes.m_Changes.empty())
    {
        return;
    }
    ApplyNodeFieldChanges(m_Sidecar.m_Nodes, changes, true);
    UndoEntry* newest = m_Undo.empty() ? nullptr : &m_Undo.back();
    if (newest != nullptr && changes.m_CoalesceKey != 0 && changes.m_CoalesceKey == m_FieldCoalesceKey &&
        CanMergeNodeFieldChanges(newest->m_Fields, changes))
    {
        MergeNodeFieldChanges(newest->m_Fields, changes);  // one drag of a field is one undo step
    }
    else
    {
        const u64 key = changes.m_CoalesceKey;
        PushEntry("Edit", false, false);
        m_Undo.back().m_FieldLabel = changes.m_Label;
        m_Undo.back().m_Fields = std::move(changes);
        m_FieldCoalesceKey = key;
    }
    BumpRevision();
}

void GraphDocument::SetSocketValue(u32 socket, f32 value)
{
    EnsureView();
    if (socket >= m_SocketHandles.size())
    {
        return;
    }
    ui::SocketRow& row = m_Sidecar.m_Sockets[m_SocketHandles[socket].m_Index];
    if (row.m_Value == value)
    {
        return;
    }
    if (socket == m_CoalesceKey && !m_Undo.empty())  // one undo step per drag of a value
    {
        BumpRevision();
    }
    else
    {
        PushEntry("Edit value", false, true);
        m_CoalesceKey = socket;
    }
    m_Sidecar.m_Sockets[m_SocketHandles[socket].m_Index].m_Value = value;
    BumpRevision();
}

void GraphDocument::SetSocketColor(u32 socket, const ui::ColorRgba& color)
{
    EnsureView();
    if (socket >= m_SocketHandles.size() || m_Sidecar.m_Sockets[m_SocketHandles[socket].m_Index].m_Color == color)
    {
        return;
    }
    PushEntry("Edit colour", false, true);
    m_Sidecar.m_Sockets[m_SocketHandles[socket].m_Index].m_Color = color;
    BumpRevision();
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
        const ui::NodeRow& node = m_ViewNodes[i];
        const f32 w = node.m_Width > 0.0f ? node.m_Width : ui::NODE_WIDTH;
        const f32 rows = static_cast<f32>(node.m_OutputCount + node.m_InputCount);
        const f32 h =
            ui::NODE_HEADER_HEIGHT + ui::NODE_PADDING * 1.5f + rows * ui::NODE_ROW_HEIGHT +
            ((node.m_Flags & ui::NODE_SHOW_PREVIEW) ? ui::NODE_PREVIEW_HEIGHT + ui::NODE_PADDING * 0.5f : 0.0f);
        const ui::Rect r = ui::MakeRect(node.m_Position, { w, h });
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
    m_Sidecar.m_FrameTitles.emplace_back(title);
    ui::FrameRow frame;
    frame.m_Position = box.min;
    frame.m_Size = ui::RectSize(box);
    frame.m_NestingDepth = static_cast<u8>(m_Sidecar.m_Frames.size() % 3);
    m_Sidecar.m_Frames.push_back(frame);
    RebindFrameTitles();
    BumpRevision();
}

bool GraphDocument::Undo()
{
    if (m_Undo.empty())
    {
        return false;
    }
    UndoEntry entry = std::move(m_Undo.back());
    m_Undo.pop_back();
    UndoEntry redo;
    redo.m_Label = entry.m_Label;
    redo.m_HasGraphStep = entry.m_HasGraphStep;
    redo.m_HasUiSnapshot = entry.m_HasUiSnapshot;
    redo.m_FieldLabel = entry.m_FieldLabel;
    if (!entry.m_Fields.m_Changes.empty())
    {
        ApplyNodeFieldChanges(m_Sidecar.m_Nodes, entry.m_Fields, false);
        redo.m_Fields = std::move(entry.m_Fields);
    }
    if (entry.m_HasUiSnapshot)
    {
        redo.m_Snapshot = std::move(m_Sidecar);
        m_Sidecar = std::move(entry.m_Snapshot);
        RebindFrameTitles();
    }
    if (entry.m_HasGraphStep)
    {
        graph::Undo(m_Graph);
    }
    m_Redo.push_back(std::move(redo));
    m_CoalesceKey = ui::INVALID_INDEX;
    m_FieldCoalesceKey = 0;
    BumpRevision();
    return true;
}

bool GraphDocument::Redo()
{
    if (m_Redo.empty())
    {
        return false;
    }
    UndoEntry entry = std::move(m_Redo.back());
    m_Redo.pop_back();
    UndoEntry undo;
    undo.m_Label = entry.m_Label;
    undo.m_HasGraphStep = entry.m_HasGraphStep;
    undo.m_HasUiSnapshot = entry.m_HasUiSnapshot;
    undo.m_FieldLabel = entry.m_FieldLabel;
    if (!entry.m_Fields.m_Changes.empty())
    {
        ApplyNodeFieldChanges(m_Sidecar.m_Nodes, entry.m_Fields, true);
        undo.m_Fields = std::move(entry.m_Fields);
    }
    if (entry.m_HasUiSnapshot)
    {
        undo.m_Snapshot = std::move(m_Sidecar);
        m_Sidecar = std::move(entry.m_Snapshot);
        RebindFrameTitles();
    }
    if (entry.m_HasGraphStep)
    {
        graph::Redo(m_Graph);
    }
    m_Undo.push_back(std::move(undo));
    m_CoalesceKey = ui::INVALID_INDEX;
    m_FieldCoalesceKey = 0;
    BumpRevision();
    return true;
}

NodeSettings GraphDocument::StoredNodeSettings(u32 node) const
{
    const graph::NodeHandle handle = NodeAt(node);
    return handle.m_Generation == 0 ? NodeSettings{} : ReadNodeSettings(m_Sidecar.m_Nodes[handle.m_Index]);
}

NodeSettings GraphDocument::StoredNodeSettingsOfSlot(u32 slot) const
{
    return slot < m_Sidecar.m_Nodes.size() ? ReadNodeSettings(m_Sidecar.m_Nodes[slot]) : NodeSettings{};
}

void GraphDocument::SetStoredNodeSettings(u32 node, const NodeSettings& settings)
{
    const graph::NodeHandle handle = NodeAt(node);
    if (handle.m_Generation != 0)
    {
        WriteNodeSettings(m_Sidecar.m_Nodes[handle.m_Index], settings);
        BumpRevision();
    }
}
}  // namespace editor
