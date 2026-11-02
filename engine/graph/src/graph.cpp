// engine/graph/src/graph.cpp
// DOD flavour: SoA tables indexed by handle slot, intrusive adjacency lists, retire/revive for undo, Kahn topo cache.
// Paradigm: DOD. Free functions over the plain tables declared in graph.h; no classes. This is the REAL graph
// (plan decision). Its twin is entity_variant/src/graph_entity_variant.cpp: same function names, same order, same
// algorithms, but on engine/entities. Read the two side by side; the differences are called out with "entity store twin" notes.
// Layout of this file: helpers in the anonymous namespace (columns, adjacency lists, row life cycle, commands, cycle
// check, topological order), then the public API in the same order as graph.h (life time, edits, history, queries).
// Design choices and why:
//   - Columns indexed by slot: a hop link -> socket -> node is `column[handle.index]`, one load, no lookup table.
//   - Intrusive lists of slot indices: no per-node vectors, no allocation on link changes.
//   - Retire / revive / release (handle_pool_ext.h): undo restores the SAME handle, because a removed row keeps its
//     slot until no command can bring it back.
//   - Undo stores deltas (command.h), not snapshots: memory grows with the edit, not with the graph.
//   - Version counters: structureVersion invalidates the topo cache, dataVersion only counts value edits.
//   - Direct writes: an edit changes the tables at once (the entity store twin has to record commands and flush instead).
// Measured against the entity store twin in bench/graph_bench.cpp; the numbers are in engine/graph/README.md ("DOD vs entity store").
#include <algorithm>
#include <functional>

#include <core/assert.h>
#include <graph/graph.h>
#include <graph/handle_pool_ext.h>
#include <profile/profile.h>

namespace graph
{
namespace
{
// Rebuilds the handle of a live or retired slot from its index (the current generation). Used when walking the
// intrusive lists, which store slot indices only. Template machinery over the pool's tag type.
template <typename T>
core::Handle<T> HandleAt(const core::HandlePool<T>& pool, u32 index)
{
    return core::Handle<T>{ .index = index, .generation = pool.generations[index] };
}

// The three Fit*Columns functions keep every column the same length as its pool (the pool grows by doubling in
// HandleAllocGrow / HandlePoolReserveFree, the columns are plain vectors that must follow). New cells get the
// "empty" value (GRAPH_END for list heads).
// Columns follow the pool's capacity; called after every allocation that may have grown the pool.
void FitNodeColumns(NodeTable& table)
{
    const size_t size = table.pool.capacity;
    if (table.kind.size() == size)
    {
        return;
    }
    table.kind.resize(size, 0);
    table.param.resize(size, 0.0f);
    table.firstSocket.resize(size, GRAPH_END);
    table.visitStamp.resize(size, 0);
}

void FitSocketColumns(SocketTable& table)
{
    const size_t size = table.pool.capacity;
    if (table.node.size() == size)
    {
        return;
    }
    table.node.resize(size);
    table.type.resize(size, 0);
    table.direction.resize(size, Direction::INPUT);
    table.slot.resize(size, 0);
    table.nextSocket.resize(size, GRAPH_END);
    table.firstFromLink.resize(size, GRAPH_END);
    table.firstToLink.resize(size, GRAPH_END);
}

void FitLinkColumns(LinkTable& table)
{
    const size_t size = table.pool.capacity;
    if (table.from.size() == size)
    {
        return;
    }
    table.from.resize(size);
    table.to.resize(size);
    table.nextFromLink.resize(size, GRAPH_END);
    table.nextToLink.resize(size, GRAPH_END);
}

// Generation-checked liveness: a retired, freed or reused slot reads as invalid. DOD twin of SocketLive (entity store variant).
bool SocketValid(const Graph& graph, SocketHandle socket)
{
    return core::HandleIsValid(graph.sockets.pool, socket);
}

// ---- Adjacency lists -----------------------------------------------------------------------------------------------

// Appends at the END of the node's list (a walk), so sockets stay in creation order: FindSocket and the slot numbers
// rely on that order. Node socket counts are small, so the walk is cheap.
void AppendSocketToNode(Graph& graph, u32 nodeIndex, u32 socketIndex)
{
    u32* next = &graph.nodes.firstSocket[nodeIndex];
    while (*next != GRAPH_END)
    {
        next = &graph.sockets.nextSocket[*next];
    }
    *next = socketIndex;
    graph.sockets.nextSocket[socketIndex] = GRAPH_END;
}

// Removes one socket from its node's list (only the ADD_SOCKET undo needs it; node removal retires the whole list).
void UnlinkSocketFromNode(Graph& graph, u32 nodeIndex, u32 socketIndex)
{
    u32* next = &graph.nodes.firstSocket[nodeIndex];
    while (*next != GRAPH_END && *next != socketIndex)
    {
        next = &graph.sockets.nextSocket[*next];
    }
    if (*next == socketIndex)
    {
        *next = graph.sockets.nextSocket[socketIndex];
    }
}

// Push-front into both socket lists; a stale end (dangling link from the unchecked loader path) is skipped.
void ThreadLink(Graph& graph, u32 linkIndex)
{
    const SocketHandle from = graph.links.from[linkIndex];
    const SocketHandle to = graph.links.to[linkIndex];
    graph.links.nextFromLink[linkIndex] = GRAPH_END;
    graph.links.nextToLink[linkIndex] = GRAPH_END;
    if (SocketValid(graph, from))
    {
        graph.links.nextFromLink[linkIndex] = graph.sockets.firstFromLink[from.index];
        graph.sockets.firstFromLink[from.index] = linkIndex;
    }
    if (SocketValid(graph, to))
    {
        graph.links.nextToLink[linkIndex] = graph.sockets.firstToLink[to.index];
        graph.sockets.firstToLink[to.index] = linkIndex;
    }
}

// Inverse of ThreadLink: removes the link from the from-socket's and the to-socket's lists (a walk per list, lists are
// short). A stale end is skipped, as in ThreadLink.
void UnthreadLink(Graph& graph, u32 linkIndex)
{
    const SocketHandle from = graph.links.from[linkIndex];
    const SocketHandle to = graph.links.to[linkIndex];
    if (SocketValid(graph, from))
    {
        u32* next = &graph.sockets.firstFromLink[from.index];
        while (*next != GRAPH_END && *next != linkIndex)
        {
            next = &graph.links.nextFromLink[*next];
        }
        if (*next == linkIndex)
        {
            *next = graph.links.nextFromLink[linkIndex];
        }
    }
    if (SocketValid(graph, to))
    {
        u32* next = &graph.sockets.firstToLink[to.index];
        while (*next != GRAPH_END && *next != linkIndex)
        {
            next = &graph.links.nextToLink[*next];
        }
        if (*next == linkIndex)
        {
            *next = graph.links.nextToLink[linkIndex];
        }
    }
}

// ---- Row life cycle: retire (hidden, slot kept for undo), revive (same handle back), release (slot reusable) -------

// Retire = hide the row but keep its slot: the handle reads as stale, the slot stays off the free list so undo can
// revive the same handle. entity store twin: add the Retired tag through the command buffer (a flush per step).
void RetireLink(Graph& graph, LinkHandle link)
{
    UnthreadLink(graph, link.index);
    const bool retired = HandleRetire(graph.links.pool, link);
    CORE_ASSERT(retired);
    MARK_UNUSED(retired);
}

// Revive = undo of retire: the same handle becomes live again and the row is rewritten from the command record.
void ReviveLink(Graph& graph, const LinkRecord& record)
{
    const bool revived = HandleRevive(graph.links.pool, record.link);
    CORE_ASSERT(revived);
    MARK_UNUSED(revived);
    graph.links.from[record.link.index] = record.from;
    graph.links.to[record.link.index] = record.to;
    ThreadLink(graph, record.link.index);
}

// `alone` = the socket leaves a live node (ADD_SOCKET undo); otherwise the whole node retires and keeps its list.
void RetireSocket(Graph& graph, SocketHandle socket, bool alone)
{
    if (alone)
    {
        UnlinkSocketFromNode(graph, graph.sockets.node[socket.index].index, socket.index);
    }
    const bool retired = HandleRetire(graph.sockets.pool, socket);
    CORE_ASSERT(retired);
    MARK_UNUSED(retired);
}

// Fills the socket's columns from a record and appends it to its node. Shared by AddNode / AddSocket (first "do")
// and by the revive path (undo / redo), so the first do and a redo cannot drift apart.
void WriteSocket(Graph& graph, const SocketRecord& record)
{
    const u32 index = record.socket.index;
    graph.sockets.node[index] = record.node;
    graph.sockets.type[index] = record.type;
    graph.sockets.direction[index] = record.direction;
    graph.sockets.slot[index] = record.slot;
    graph.sockets.firstFromLink[index] = GRAPH_END;
    graph.sockets.firstToLink[index] = GRAPH_END;
    AppendSocketToNode(graph, record.node.index, index);
}

void ReviveSocket(Graph& graph, const SocketRecord& record)
{
    const bool revived = HandleRevive(graph.sockets.pool, record.socket);
    CORE_ASSERT(revived);
    MARK_UNUSED(revived);
    WriteSocket(graph, record);
}

// Retires the node and all its sockets, which keep their list order (so a revive finds them as they were). It does
// not touch links: the caller retires them first (RemoveNodeRows, ApplyCommand), or none exist (undo of ADD_NODE).
void RetireNodeRows(Graph& graph, NodeHandle node)
{
    for (u32 s = graph.nodes.firstSocket[node.index]; s != GRAPH_END; s = graph.sockets.nextSocket[s])
    {
        RetireSocket(graph, HandleAt(graph.sockets.pool, s), false);
    }
    const bool retired = HandleRetire(graph.nodes.pool, node);
    CORE_ASSERT(retired);
    MARK_UNUSED(retired);
}

void ReviveNodeRows(Graph& graph, const NodeRecord& node, std::span<const SocketRecord> sockets)
{
    const bool revived = HandleRevive(graph.nodes.pool, node.node);
    CORE_ASSERT(revived);
    MARK_UNUSED(revived);
    graph.nodes.kind[node.node.index] = node.kind;
    graph.nodes.param[node.node.index] = node.param;
    graph.nodes.firstSocket[node.node.index] = GRAPH_END;
    for (const SocketRecord& socket : sockets)
    {
        ReviveSocket(graph, socket);
    }
}

// Release = the slot becomes reusable (generation bumped), used when no command can bring the row back any more.
void ReleaseNodeRows(Graph& graph, const NodeRecord& node, std::span<const SocketRecord> sockets)
{
    for (const SocketRecord& socket : sockets)
    {
        HandleReleaseRetired(graph.sockets.pool, socket.socket);
    }
    HandleReleaseRetired(graph.nodes.pool, node.node);
}

// Takes every link off the node's sockets (recording each when history is on), then retires the node and sockets.
void RemoveNodeRows(Graph& graph, NodeHandle node, bool record)
{
    for (u32 s = graph.nodes.firstSocket[node.index]; s != GRAPH_END; s = graph.sockets.nextSocket[s])
    {
        u32* const lists[2] = { &graph.sockets.firstFromLink[s], &graph.sockets.firstToLink[s] };
        for (u32* head : lists)
        {
            while (*head != GRAPH_END)  // RetireLink unthreads the head, so this loop ends
            {
                const LinkHandle link = HandleAt(graph.links.pool, *head);
                if (record)
                {
                    CommandPushLink(graph.history, { link, graph.links.from[link.index], graph.links.to[link.index] });
                }
                RetireLink(graph, link);
                if (!graph.recordHistory)
                {
                    HandleReleaseRetired(graph.links.pool, link);
                }
            }
        }
    }
    RetireNodeRows(graph, node);
}

// ---- Commands ------------------------------------------------------------------------------------------------------

// Undo and redo write rows back from the records; the same functions run for the first "do" where possible.
// RevertCommand undoes one command (called by CommandStackUndo through Undo), ApplyCommand redoes it. Both bump
// structureVersion (or dataVersion for SET_NODE_DATA), so the topo cache notices undo and redo too.
// entity store twin: identical structure, but each case needs a Sync (flush) and a Finish step after it.
void RevertCommand(Graph& graph, const Command& command)
{
    const std::span<const NodeRecord> nodes = CommandNodes(graph.history, command);
    const std::span<const SocketRecord> sockets = CommandSockets(graph.history, command);
    const std::span<const LinkRecord> links = CommandLinks(graph.history, command);
    switch (command.type)
    {
        case CommandType::ADD_NODE:
            RetireNodeRows(graph, nodes[0].node);
            break;
        case CommandType::REMOVE_NODE:
            ReviveNodeRows(graph, nodes[0], sockets);
            for (size_t i = links.size(); i > 0; --i)  // reverse: push-front restores each list's original order
            {
                ReviveLink(graph, links[i - 1]);
            }
            break;
        case CommandType::ADD_SOCKET:
            RetireSocket(graph, sockets[0].socket, true);
            break;
        case CommandType::ADD_LINK:
            RetireLink(graph, links[0].link);
            break;
        case CommandType::REMOVE_LINK:
            ReviveLink(graph, links[0]);
            break;
        case CommandType::SET_NODE_DATA:
            graph.nodes.kind[nodes[0].node.index] = nodes[0].kind;
            graph.nodes.param[nodes[0].node.index] = nodes[0].param;
            ++graph.dataVersion;
            return;
    }
    ++graph.structureVersion;
}

void ApplyCommand(Graph& graph, const Command& command)
{
    const std::span<const NodeRecord> nodes = CommandNodes(graph.history, command);
    const std::span<const SocketRecord> sockets = CommandSockets(graph.history, command);
    const std::span<const LinkRecord> links = CommandLinks(graph.history, command);
    switch (command.type)
    {
        case CommandType::ADD_NODE:
            ReviveNodeRows(graph, nodes[0], sockets);
            break;
        case CommandType::REMOVE_NODE:
            for (const LinkRecord& link : links)
            {
                RetireLink(graph, link.link);
            }
            RetireNodeRows(graph, nodes[0].node);
            break;
        case CommandType::ADD_SOCKET:
            ReviveSocket(graph, sockets[0]);
            break;
        case CommandType::ADD_LINK:
            ReviveLink(graph, links[0]);
            break;
        case CommandType::REMOVE_LINK:
            RetireLink(graph, links[0].link);
            break;
        case CommandType::SET_NODE_DATA:
            graph.nodes.kind[nodes[1].node.index] = nodes[1].kind;
            graph.nodes.param[nodes[1].node.index] = nodes[1].param;
            ++graph.dataVersion;
            return;
    }
    ++graph.structureVersion;
}

// Rows an undone ADD_* keeps retired can never come back once its redo entry is dropped: release them.
void ReleaseUndone(Graph& graph, const Command& command)
{
    const std::span<const NodeRecord> nodes = CommandNodes(graph.history, command);
    const std::span<const SocketRecord> sockets = CommandSockets(graph.history, command);
    const std::span<const LinkRecord> links = CommandLinks(graph.history, command);
    switch (command.type)
    {
        case CommandType::ADD_NODE:
            ReleaseNodeRows(graph, nodes[0], sockets);
            break;
        case CommandType::ADD_SOCKET:
            HandleReleaseRetired(graph.sockets.pool, sockets[0].socket);
            break;
        case CommandType::ADD_LINK:
            HandleReleaseRetired(graph.links.pool, links[0].link);
            break;
        default:
            break;  // undone removals are live rows again
    }
}

// Rows an applied REMOVE_* keeps retired: released when the history is cleared.
void ReleaseApplied(Graph& graph, const Command& command)
{
    const std::span<const NodeRecord> nodes = CommandNodes(graph.history, command);
    const std::span<const SocketRecord> sockets = CommandSockets(graph.history, command);
    const std::span<const LinkRecord> links = CommandLinks(graph.history, command);
    switch (command.type)
    {
        case CommandType::REMOVE_NODE:
            for (const LinkRecord& link : links)
            {
                HandleReleaseRetired(graph.links.pool, link.link);
            }
            ReleaseNodeRows(graph, nodes[0], sockets);
            break;
        case CommandType::REMOVE_LINK:
            HandleReleaseRetired(graph.links.pool, links[0].link);
            break;
        default:
            break;
    }
}

// Every edit starts here: a new command makes the redo tail unreachable.
// The rows the dropped commands kept retired are released first (their slots become reusable), then the record
// arrays are truncated. Called by every public edit and by ClearHistory.
void BeginEdit(Graph& graph)
{
    CommandStack& history = graph.history;
    for (u32 i = history.undoCount; i < history.commands.size(); ++i)
    {
        ReleaseUndone(graph, history.commands[i]);
    }
    CommandStackTruncateRedo(history);
}

bool TypeValid(const Graph& graph, TypeId type)
{
    return type < graph.rules.typeCount;
}

// ---- Cycle check and topological order -----------------------------------------------------------------------------

// Called by CanLink to reject a link that would close a cycle.
// Depth-first walk downstream from `start`; true when it reaches `target`. The visit stamp avoids clearing a visited
// array per query: a node is visited when its stamp equals the current epoch.
bool Reaches(Graph& graph, u32 start, u32 target)
{
    PROFILE_ZONE("graph::CycleCheck");
    if (++graph.visitEpoch == 0)
    {
        std::fill(graph.nodes.visitStamp.begin(), graph.nodes.visitStamp.end(), 0u);
        graph.visitEpoch = 1;
    }
    std::vector<u32>& stack = graph.dfsStack;
    stack.clear();
    stack.push_back(start);
    graph.nodes.visitStamp[start] = graph.visitEpoch;
    while (!stack.empty())
    {
        const u32 node = stack.back();
        stack.pop_back();
        if (node == target)
        {
            return true;
        }
        for (u32 s = graph.nodes.firstSocket[node]; s != GRAPH_END; s = graph.sockets.nextSocket[s])
        {
            for (u32 l = graph.sockets.firstFromLink[s]; l != GRAPH_END; l = graph.links.nextFromLink[l])
            {
                const SocketHandle to = graph.links.to[l];
                if (!SocketValid(graph, to))
                {
                    continue;
                }
                const u32 next = graph.sockets.node[to.index].index;
                if (graph.nodes.visitStamp[next] != graph.visitEpoch)
                {
                    graph.nodes.visitStamp[next] = graph.visitEpoch;
                    stack.push_back(next);
                }
            }
        }
    }
    return false;
}

// Called by TopoOrder when builtVersion != structureVersion (the version counter is what makes the cache lazy).
// Kahn's algorithm. Ready nodes wait in a min-heap of slot indices, so the order depends only on which nodes and
// links exist, never on list order or insertion history (undo then redo yields the same order).
// Benchmark "topo" and "validate" (graph_bench.cpp) time this function; entity store twin: the in-degree pass scans the link
// archetype linearly (cheap) but the propagation pass pays an entity lookup on every hop.
void RebuildTopo(Graph& graph)
{
    PROFILE_ZONE("graph::TopoRebuild");
    TopoCache& topo = graph.topo;
    const u32 nodeSlots = graph.nodes.pool.capacity;
    topo.inDegree.assign(nodeSlots, 0);
    topo.order.clear();
    topo.heap.clear();
    // In-degree: one pass over the link table, two dependent loads per link (link -> socket -> node).
    for (u32 l = 0; l < graph.links.pool.capacity; ++l)
    {
        if (!graph.links.pool.inUse[l])
        {
            continue;
        }
        const SocketHandle from = graph.links.from[l];
        const SocketHandle to = graph.links.to[l];
        if (SocketValid(graph, from) && SocketValid(graph, to))
        {
            ++topo.inDegree[graph.sockets.node[to.index].index];
        }
    }
    for (u32 n = 0; n < nodeSlots; ++n)
    {
        if (graph.nodes.pool.inUse[n] && topo.inDegree[n] == 0)
        {
            topo.heap.push_back(n);  // ascending pushes already form a valid min-heap
        }
    }
    const std::greater<u32> minFirst{};
    while (!topo.heap.empty())
    {
        std::pop_heap(topo.heap.begin(), topo.heap.end(), minFirst);
        const u32 node = topo.heap.back();
        topo.heap.pop_back();
        topo.order.push_back(HandleAt(graph.nodes.pool, node));
        for (u32 s = graph.nodes.firstSocket[node]; s != GRAPH_END; s = graph.sockets.nextSocket[s])
        {
            for (u32 l = graph.sockets.firstFromLink[s]; l != GRAPH_END; l = graph.links.nextFromLink[l])
            {
                const SocketHandle to = graph.links.to[l];
                if (!SocketValid(graph, to))
                {
                    continue;
                }
                const u32 next = graph.sockets.node[to.index].index;
                if (--topo.inDegree[next] == 0)
                {
                    topo.heap.push_back(next);
                    std::push_heap(topo.heap.begin(), topo.heap.end(), minFirst);
                }
            }
        }
    }
    topo.error = topo.order.size() == graph.nodes.pool.count ? Error::NONE : Error::CYCLE;
    if (topo.error != Error::NONE)
    {
        topo.order.clear();
    }
    topo.builtVersion = graph.structureVersion;
    ++topo.rebuildCount;
}

// The one place that creates a link row; AddLink (checked) and AddLinkUnchecked (loader path) both end here.
// Direct writes: allocate the slot, fill the columns, thread it into the lists, record the command. The entity store twin must
// spawn the entity through the command buffer and flush before it can thread the link.
Error CreateLink(Graph& graph, SocketHandle from, SocketHandle to, LinkHandle* outLink)
{
    BeginEdit(graph);
    const LinkHandle link = HandleAllocGrow(graph.links.pool);
    if (core::HandleIsNull(link))
    {
        return Error::OUT_OF_MEMORY;
    }
    FitLinkColumns(graph.links);
    graph.links.from[link.index] = from;
    graph.links.to[link.index] = to;
    ThreadLink(graph, link.index);
    if (graph.recordHistory)
    {
        CommandStackPush(graph.history, CommandType::ADD_LINK);
        CommandPushLink(graph.history, { link, from, to });
    }
    ++graph.structureVersion;
    if (outLink)
    {
        *outLink = link;
    }
    return Error::NONE;
}

// Shared by SetNodeKind and SetNodeParam: records before and after as two node records (SET_NODE_DATA) and bumps only
// dataVersion, because the topology did not change and the topo cache stays valid.
Error SetNodeData(Graph& graph, NodeHandle node, u32 kind, f32 param)
{
    if (!IsValid(graph, node))
    {
        return Error::STALE_HANDLE;
    }
    BeginEdit(graph);
    if (graph.recordHistory)
    {
        CommandStackPush(graph.history, CommandType::SET_NODE_DATA);
        CommandPushNode(graph.history, { node, graph.nodes.kind[node.index], graph.nodes.param[node.index] });
        CommandPushNode(graph.history, { node, kind, param });
    }
    graph.nodes.kind[node.index] = kind;
    graph.nodes.param[node.index] = param;
    ++graph.dataVersion;
    return Error::NONE;
}
}  // namespace

// ---- Life time -----------------------------------------------------------------------------------------------------

// Allocates the three pools and sizes the columns. GraphDestroy must be called (the pools own raw memory).
Graph GraphCreate(const GraphDesc& desc)
{
    Graph graph;
    graph.nodes.pool = core::HandlePoolCreate<NodeTag>(desc.nodeCapacity);
    graph.sockets.pool = core::HandlePoolCreate<SocketTag>(desc.socketCapacity);
    graph.links.pool = core::HandlePoolCreate<LinkTag>(desc.linkCapacity);
    FitNodeColumns(graph.nodes);
    FitSocketColumns(graph.sockets);
    FitLinkColumns(graph.links);
    graph.rules = desc.rules;
    graph.recordHistory = desc.recordHistory;
    return graph;
}

void GraphDestroy(Graph& graph)
{
    core::HandlePoolDestroy(graph.nodes.pool);
    core::HandlePoolDestroy(graph.sockets.pool);
    core::HandlePoolDestroy(graph.links.pool);
    graph = Graph{};
}

void SetTypeRules(Graph& graph, const TypeRules& rules)
{
    graph.rules = rules;
}

// ---- Edits ---------------------------------------------------------------------------------------------------------

// Atomic: all argument checks and HandlePoolReserveFree run BEFORE anything is changed, so the node and its sockets
// either all exist afterwards or nothing changed (out of memory cannot stop half-way). One ADD_NODE command holds the
// node row and all socket rows. entity store twin: one flush creates the node and all sockets.
Error AddNode(Graph& graph, const NodeDesc& desc, NodeHandle* outNode)
{
    constexpr size_t MAX_SLOTS = 0xffff;  // SocketRecord::slot is u16
    if (desc.inputs.size() > MAX_SLOTS || desc.outputs.size() > MAX_SLOTS)
    {
        return Error::INVALID_ARGUMENT;
    }
    for (TypeId type : desc.inputs)
    {
        if (!TypeValid(graph, type))
        {
            return Error::INVALID_ARGUMENT;
        }
    }
    for (TypeId type : desc.outputs)
    {
        if (!TypeValid(graph, type))
        {
            return Error::INVALID_ARGUMENT;
        }
    }
    const u32 socketCount = static_cast<u32>(desc.inputs.size() + desc.outputs.size());
    if (!HandlePoolReserveFree(graph.nodes.pool, 1) || !HandlePoolReserveFree(graph.sockets.pool, socketCount))
    {
        return Error::OUT_OF_MEMORY;
    }
    FitNodeColumns(graph.nodes);
    FitSocketColumns(graph.sockets);
    BeginEdit(graph);

    const NodeHandle node = core::HandleAlloc(graph.nodes.pool);
    graph.nodes.kind[node.index] = desc.kind;
    graph.nodes.param[node.index] = desc.param;
    graph.nodes.firstSocket[node.index] = GRAPH_END;
    if (graph.recordHistory)
    {
        CommandStackPush(graph.history, CommandType::ADD_NODE);
        CommandPushNode(graph.history, { node, desc.kind, desc.param });
    }
    const std::span<const TypeId> lists[2] = { desc.inputs, desc.outputs };
    for (u32 d = 0; d < 2; ++d)
    {
        for (size_t slot = 0; slot < lists[d].size(); ++slot)
        {
            const SocketRecord record = {
                .socket = core::HandleAlloc(graph.sockets.pool),
                .node = node,
                .type = lists[d][slot],
                .direction = d == 0 ? Direction::INPUT : Direction::OUTPUT,
                .slot = static_cast<u16>(slot),
            };
            WriteSocket(graph, record);
            if (graph.recordHistory)
            {
                CommandPushSocket(graph.history, record);
            }
        }
    }
    ++graph.structureVersion;
    if (outNode)
    {
        *outNode = node;
    }
    return Error::NONE;
}

Error AddSocket(Graph& graph, NodeHandle node, Direction direction, TypeId type, SocketHandle* outSocket)
{
    if (!IsValid(graph, node))
    {
        return Error::STALE_HANDLE;
    }
    if (!TypeValid(graph, type))
    {
        return Error::INVALID_ARGUMENT;
    }
    u32 slot = 0;
    for (u32 s = graph.nodes.firstSocket[node.index]; s != GRAPH_END; s = graph.sockets.nextSocket[s])
    {
        slot += graph.sockets.direction[s] == direction ? 1 : 0;
    }
    if (slot > 0xffff || !HandlePoolReserveFree(graph.sockets.pool, 1))
    {
        return slot > 0xffff ? Error::INVALID_ARGUMENT : Error::OUT_OF_MEMORY;
    }
    FitSocketColumns(graph.sockets);
    BeginEdit(graph);
    const SocketRecord record = {
        .socket = core::HandleAlloc(graph.sockets.pool),
        .node = node,
        .type = type,
        .direction = direction,
        .slot = static_cast<u16>(slot),
    };
    WriteSocket(graph, record);
    if (graph.recordHistory)
    {
        CommandStackPush(graph.history, CommandType::ADD_SOCKET);
        CommandPushSocket(graph.history, record);
    }
    ++graph.structureVersion;
    if (outSocket)
    {
        *outSocket = record.socket;
    }
    return Error::NONE;
}

// Removing a node also removes every link on its sockets. With history the command stores the node row, its sockets
// and the links it took with it (REMOVE_NODE), and every row is only retired; without history the slots are released
// at once. Benchmark "delete" times this function. entity store twin: the same steps, recorded as commands, one flush.
Error RemoveNode(Graph& graph, NodeHandle node)
{
    PROFILE_ZONE("graph::RemoveNode");
    if (!IsValid(graph, node))
    {
        return Error::STALE_HANDLE;
    }
    BeginEdit(graph);
    const bool record = graph.recordHistory;
    if (record)
    {
        CommandStackPush(graph.history, CommandType::REMOVE_NODE);
        CommandPushNode(graph.history, { node, graph.nodes.kind[node.index], graph.nodes.param[node.index] });
        for (u32 s = graph.nodes.firstSocket[node.index]; s != GRAPH_END; s = graph.sockets.nextSocket[s])
        {
            CommandPushSocket
            (
                graph.history,
                {
                    .socket = HandleAt(graph.sockets.pool, s),
                    .node = node,
                    .type = graph.sockets.type[s],
                    .direction = graph.sockets.direction[s],
                    .slot = graph.sockets.slot[s],
                }
            );
        }
    }
    RemoveNodeRows(graph, node, record);
    if (!record)
    {
        for (u32 s = graph.nodes.firstSocket[node.index]; s != GRAPH_END; s = graph.sockets.nextSocket[s])
        {
            HandleReleaseRetired(graph.sockets.pool, HandleAt(graph.sockets.pool, s));
        }
        HandleReleaseRetired(graph.nodes.pool, node);
    }
    ++graph.structureVersion;
    return Error::NONE;
}

Error SetNodeKind(Graph& graph, NodeHandle node, u32 kind)
{
    return IsValid(graph, node) ? SetNodeData(graph, node, kind, graph.nodes.param[node.index]) : Error::STALE_HANDLE;
}

Error SetNodeParam(Graph& graph, NodeHandle node, f32 param)
{
    return IsValid(graph, node) ? SetNodeData(graph, node, graph.nodes.kind[node.index], param) : Error::STALE_HANDLE;
}

// The checks run in the order the header promises, cheapest first, the cycle walk last. Nothing is modified (the cycle
// check only touches scratch stamps), so a rejected link leaves the graph and its versions untouched.
Error CanLink(Graph& graph, SocketHandle from, SocketHandle to)
{
    if (!SocketValid(graph, from) || !SocketValid(graph, to))
    {
        return Error::STALE_HANDLE;
    }
    if (graph.sockets.direction[from.index] != Direction::OUTPUT ||
        graph.sockets.direction[to.index] != Direction::INPUT)
    {
        return Error::DIRECTION_MISMATCH;
    }
    if (!TypeRulesCanConnect(graph.rules, graph.sockets.type[from.index], graph.sockets.type[to.index]))
    {
        return Error::TYPE_MISMATCH;
    }
    const u32 firstIn = graph.sockets.firstToLink[to.index];
    if (graph.rules.oneLinkPerInput && firstIn != GRAPH_END)
    {
        return Error::INPUT_OCCUPIED;
    }
    for (u32 l = firstIn; l != GRAPH_END; l = graph.links.nextToLink[l])
    {
        if (graph.links.from[l] == from)
        {
            return Error::LINK_EXISTS;
        }
    }
    // from-node -> to-node closes a cycle exactly when from-node is already reachable downstream of to-node.
    const u32 fromNode = graph.sockets.node[from.index].index;
    const u32 toNode = graph.sockets.node[to.index].index;
    if (fromNode == toNode || Reaches(graph, toNode, fromNode))
    {
        return Error::CYCLE;
    }
    return Error::NONE;
}

// The normal path: CanLink, then CreateLink.
Error AddLink(Graph& graph, SocketHandle from, SocketHandle to, LinkHandle* outLink)
{
    const Error error = CanLink(graph, from, to);
    return error == Error::NONE ? CreateLink(graph, from, to, outLink) : error;
}

// For loaders: skips every check (a file may hold a cycle or a dangling end); call Validate afterwards.
Error AddLinkUnchecked(Graph& graph, SocketHandle from, SocketHandle to, LinkHandle* outLink)
{
    return CreateLink(graph, from, to, outLink);
}

Error RemoveLink(Graph& graph, LinkHandle link)
{
    if (!IsValid(graph, link))
    {
        return Error::STALE_HANDLE;
    }
    BeginEdit(graph);
    if (graph.recordHistory)
    {
        CommandStackPush(graph.history, CommandType::REMOVE_LINK);
        CommandPushLink(graph.history, { link, graph.links.from[link.index], graph.links.to[link.index] });
    }
    RetireLink(graph, link);
    if (!graph.recordHistory)
    {
        HandleReleaseRetired(graph.links.pool, link);
    }
    ++graph.structureVersion;
    return Error::NONE;
}

// ---- History -------------------------------------------------------------------------------------------------------

// Undo / Redo hand a lambda to the shared CommandStackUndo / CommandStackRedo (command.h), which walks the stack and
// handles groups; this file only supplies "revert one command" and "apply one command".
Error Undo(Graph& graph)
{
    return CommandStackUndo
    (
        graph.history,
        [&graph](const Command& command)
        {
            RevertCommand(graph, command);
        }
    );
}

Error Redo(Graph& graph)
{
    return CommandStackRedo
    (
        graph.history,
        [&graph](const Command& command)
        {
            ApplyCommand(graph, command);
        }
    );
}

bool CanUndo(const Graph& graph)
{
    return graph.history.undoCount > 0;
}

bool CanRedo(const Graph& graph)
{
    return graph.history.undoCount < graph.history.commands.size();
}

// Forgets the history and releases the rows that applied removals kept retired; their old handles stay stale forever
// (the generation was bumped). BeginEdit first drops and releases the redo tail.
void ClearHistory(Graph& graph)
{
    BeginEdit(graph);
    for (const Command& command : graph.history.commands)
    {
        ReleaseApplied(graph, command);
    }
    CommandStackClear(graph.history);
}

void BeginCommandGroup(Graph& graph)
{
    CommandStackBeginGroup(graph.history);
}

Error EndCommandGroup(Graph& graph)
{
    return CommandStackEndGroup(graph.history);
}

// ---- Queries -------------------------------------------------------------------------------------------------------

bool IsValid(const Graph& graph, NodeHandle node)
{
    return core::HandleIsValid(graph.nodes.pool, node);
}

bool IsValid(const Graph& graph, SocketHandle socket)
{
    return core::HandleIsValid(graph.sockets.pool, socket);
}

bool IsValid(const Graph& graph, LinkHandle link)
{
    return core::HandleIsValid(graph.links.pool, link);
}

u32 NodeCount(const Graph& graph)
{
    return graph.nodes.pool.count;
}

u32 SocketCount(const Graph& graph)
{
    return graph.sockets.pool.count;
}

u32 LinkCount(const Graph& graph)
{
    return graph.links.pool.count;
}

Error GetNode(const Graph& graph, NodeHandle node, NodeRecord* out)
{
    if (!IsValid(graph, node))
    {
        return Error::STALE_HANDLE;
    }
    *out = { node, graph.nodes.kind[node.index], graph.nodes.param[node.index] };
    return Error::NONE;
}

Error GetSocket(const Graph& graph, SocketHandle socket, SocketRecord* out)
{
    if (!IsValid(graph, socket))
    {
        return Error::STALE_HANDLE;
    }
    const u32 i = socket.index;
    *out = {
        .socket = socket,
        .node = graph.sockets.node[i],
        .type = graph.sockets.type[i],
        .direction = graph.sockets.direction[i],
        .slot = graph.sockets.slot[i],
    };
    return Error::NONE;
}

Error GetLink(const Graph& graph, LinkHandle link, LinkRecord* out)
{
    if (!IsValid(graph, link))
    {
        return Error::STALE_HANDLE;
    }
    *out = { link, graph.links.from[link.index], graph.links.to[link.index] };
    return Error::NONE;
}

SocketHandle FindSocket(const Graph& graph, NodeHandle node, Direction direction, u32 slot)
{
    if (!IsValid(graph, node))
    {
        return SocketHandle{};
    }
    for (u32 s = graph.nodes.firstSocket[node.index]; s != GRAPH_END; s = graph.sockets.nextSocket[s])
    {
        if (graph.sockets.direction[s] == direction && graph.sockets.slot[s] == slot)
        {
            return HandleAt(graph.sockets.pool, s);
        }
    }
    return SocketHandle{};
}

// The List* functions scan the pool's inUse bytes (holes of removed rows are skipped), so they return handles in
// ascending slot order. The entity store twin sorts to give the same contract.
void ListNodes(const Graph& graph, std::vector<NodeHandle>& out)
{
    out.clear();
    for (u32 n = 0; n < graph.nodes.pool.capacity; ++n)
    {
        if (graph.nodes.pool.inUse[n])
        {
            out.push_back(HandleAt(graph.nodes.pool, n));
        }
    }
}

void ListSockets(const Graph& graph, std::vector<SocketHandle>& out)
{
    out.clear();
    for (u32 s = 0; s < graph.sockets.pool.capacity; ++s)
    {
        if (graph.sockets.pool.inUse[s])
        {
            out.push_back(HandleAt(graph.sockets.pool, s));
        }
    }
}

void ListLinks(const Graph& graph, std::vector<LinkHandle>& out)
{
    out.clear();
    for (u32 l = 0; l < graph.links.pool.capacity; ++l)
    {
        if (graph.links.pool.inUse[l])
        {
            out.push_back(HandleAt(graph.links.pool, l));
        }
    }
}

u64 StructureVersion(const Graph& graph)
{
    return graph.structureVersion;
}

u64 DataVersion(const Graph& graph)
{
    return graph.dataVersion;
}

u32 TopoRebuildCount(const Graph& graph)
{
    return graph.topo.rebuildCount;
}

// The cache check is one integer compare. The returned span points into the cache and is valid until the next
// structural edit. A cached call (no structural change) costs nothing measurable, see README "DOD vs entity store".
Error TopoOrder(Graph& graph, std::span<const NodeHandle>* out)
{
    if (graph.topo.builtVersion != graph.structureVersion)
    {
        RebuildTopo(graph);
    }
    *out = graph.topo.order;
    return graph.topo.error;
}

// Full consistency check; the benchmark "validate" times it (after one isolated node was added, so the topo rebuild is
// paid inside Validate). It scans the link table once (dangling, direction, type), the socket table for occupied
// inputs, and runs TopoOrder for cycles. Returns the TOTAL number of issues even when `capacity` is smaller.
u32 Validate(Graph& graph, ValidationIssue* out, u32 capacity)
{
    PROFILE_ZONE("graph::Validate");
    u32 found = 0;
    const auto report = [&](Error error, LinkHandle link, NodeHandle node)
    {
        if (out && found < capacity)
        {
            out[found] = { error, link, node };
        }
        ++found;
    };
    for (u32 l = 0; l < graph.links.pool.capacity; ++l)
    {
        if (!graph.links.pool.inUse[l])
        {
            continue;
        }
        const LinkHandle link = HandleAt(graph.links.pool, l);
        const SocketHandle from = graph.links.from[l];
        const SocketHandle to = graph.links.to[l];
        if (!SocketValid(graph, from) || !SocketValid(graph, to))
        {
            report(Error::DANGLING_LINK, link, NodeHandle{});
        }
        else if (graph.sockets.direction[from.index] != Direction::OUTPUT ||
                 graph.sockets.direction[to.index] != Direction::INPUT)
        {
            report(Error::DIRECTION_MISMATCH, link, NodeHandle{});
        }
        else if (!TypeRulesCanConnect(graph.rules, graph.sockets.type[from.index], graph.sockets.type[to.index]))
        {
            report(Error::TYPE_MISMATCH, link, NodeHandle{});
        }
    }
    if (graph.rules.oneLinkPerInput)
    {
        for (u32 s = 0; s < graph.sockets.pool.capacity; ++s)
        {
            const u32 first = graph.sockets.firstToLink[s];
            if (graph.sockets.pool.inUse[s] && first != GRAPH_END && graph.links.nextToLink[first] != GRAPH_END)
            {
                report(Error::INPUT_OCCUPIED, HandleAt(graph.links.pool, first), graph.sockets.node[s]);
            }
        }
    }
    std::span<const NodeHandle> order;
    if (TopoOrder(graph, &order) == Error::CYCLE)
    {
        // Kahn leaves a positive in-degree exactly on the nodes that sit on (or downstream of) a cycle.
        for (u32 n = 0; n < graph.nodes.pool.capacity; ++n)
        {
            if (graph.nodes.pool.inUse[n] && graph.topo.inDegree[n] > 0)
            {
                report(Error::CYCLE, LinkHandle{}, HandleAt(graph.nodes.pool, n));
                break;
            }
        }
    }
    return found;
}
}  // namespace graph
