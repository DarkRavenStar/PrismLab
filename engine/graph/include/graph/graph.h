// engine/graph/include/graph/graph.h
// Typed node graph as DOD tables: SoA node, socket and link tables on core::HandlePool, type rules, topo cache, undo.
// Paradigm: DOD. This is the real graph implementation (plan decision: the DOD graph is the one to use).
// Plain structs of columns plus free functions that take `Graph&`; no classes, no virtuals, no hidden state.
// Why DOD here: a graph document is edited and traversed by handle (link -> socket -> node), which is random access,
// and every hop is one array load by slot index. The entity store flavour (entity_variant/, same API, namespace graph::entity_variant) is
// kept as a teaching and benchmark variant; it is 2x to 28x slower, see engine/graph/README.md ("DOD vs entity store").
// The three ideas of this file:
//   1. Tables = a core::HandlePool (slot bookkeeping) + one std::vector per column (structure of arrays).
//   2. A version counter: structureVersion bumps on every topology change, TopoCache::builtVersion remembers which
//      version the cached topological order belongs to, so TopoOrder rebuilds lazily and only when needed.
//   3. Undo / redo through delta command records (command.h) and RETIRED rows (handle_pool_ext.h): a removed row
//      keeps its slot, so undo brings back the same handle and later commands still point at the right objects.
// Who calls it: the prismlab editor (source/editor/graph_document.h) and the material code
// (source/material/catalogue.h, compiler.h), plus the tests and the benchmark in engine/graph.
#pragma once

#include <span>
#include <vector>

#include <graph/command.h>
#include <graph/types.h>

namespace graph
{
// ---- Data layout (DOD flavour) -------------------------------------------------------------------------------------
// Each table is a core::HandlePool (it owns the slot bookkeeping: generation, in-use flag, free list) plus one
// std::vector per column, all indexed by the handle's slot index. The pool's own `items` array holds the empty tag type,
// so the real data lives in the columns (structure of arrays): a pass that only needs `sockets.node` touches only
// that column. Slots of removed rows leave holes; loops scan `pool.inUse`, which is one byte per slot.
//
// Adjacency is stored inside the tables as intrusive singly linked lists of slot indices (GRAPH_END terminates):
//   node.firstSocket -> socket.nextSocket -> ...          the node's sockets in creation order
//   socket.firstFromLink -> link.nextFromLink -> ...      links leaving this socket
//   socket.firstToLink -> link.nextToLink -> ...          links entering this socket
// A hop is one array load by index; compare the entity store variant, where every hop goes through the entity table first.
constexpr u32 GRAPH_END = core::HANDLE_POOL_END;

// Nodes: one slot per node. firstSocket is the head of the intrusive socket list; visitStamp is scratch.
struct NodeTable
{
    core::HandlePool<NodeTag> pool;
    std::vector<u32> kind;
    std::vector<f32> param;
    std::vector<u32> firstSocket;
    std::vector<u32> visitStamp;  // scratch for the cycle check: "visited" = stamp == the current epoch, no clearing
};

// Sockets: type and direction are the data, the three index columns are the adjacency (see the list diagram above).
struct SocketTable
{
    core::HandlePool<SocketTag> pool;
    std::vector<NodeHandle> node;
    std::vector<TypeId> type;
    std::vector<Direction> direction;
    std::vector<u16> slot;
    std::vector<u32> nextSocket;
    std::vector<u32> firstFromLink;
    std::vector<u32> firstToLink;
};

// Links: from / to are socket handles (generation-checked), the two next columns thread the link into the lists.
struct LinkTable
{
    core::HandlePool<LinkTag> pool;
    std::vector<SocketHandle> from;
    std::vector<SocketHandle> to;
    std::vector<u32> nextFromLink;
    std::vector<u32> nextToLink;
};

// Derived data: rebuilt only when `builtVersion` differs from the graph's structureVersion (lazy cache).
// rebuildCount lets tests prove the cache works (no rebuild without a structural change). inDegree and heap are
// scratch buffers kept between rebuilds so a rebuild does not allocate; Validate also reads inDegree to find the
// nodes left over by a cycle.
struct TopoCache
{
    std::vector<NodeHandle> order;
    u64 builtVersion = ~u64{ 0 };
    Error error = Error::NONE;
    u32 rebuildCount = 0;
    std::vector<u32> inDegree;  // scratch, per node slot
    std::vector<u32> heap;  // scratch: ready node slots, smallest index first (deterministic order)
};

// The whole document: three tables, rules, history, the version counters and the caches / scratch. A plain value:
// create it with GraphCreate, free it with GraphDestroy (the pools own raw memory), pass it by reference.
struct Graph
{
    NodeTable nodes;
    SocketTable sockets;
    LinkTable links;
    TypeRules rules;
    CommandStack history;
    bool recordHistory = true;
    u64 structureVersion = 0;  // bumps on add/remove of nodes, sockets, links (topology may have changed)
    u64 dataVersion = 0;  // bumps on SetNodeKind/SetNodeParam (values changed, topology did not)
    TopoCache topo;
    u32 visitEpoch = 0;
    std::vector<u32> dfsStack;  // scratch for the cycle check
};

// ---- Life time -----------------------------------------------------------------------------------------------------
Graph GraphCreate(const GraphDesc& desc);
void GraphDestroy(Graph& graph);
void SetTypeRules(Graph& graph, const TypeRules& rules);  // existing links are re-checked by Validate, not here

// ---- Edits (each one is a command: undoable, clears the redo stack) ------------------------------------------------
Error AddNode(Graph& graph, const NodeDesc& desc, NodeHandle* outNode);
Error AddSocket(Graph& graph, NodeHandle node, Direction direction, TypeId type, SocketHandle* outSocket);
Error RemoveNode(Graph& graph, NodeHandle node);  // also removes every link attached to the node
Error SetNodeKind(Graph& graph, NodeHandle node, u32 kind);
Error SetNodeParam(Graph& graph, NodeHandle node, f32 param);

// Checks handles, direction, types, the one-link-per-input rule, duplicates and cycles (in that order).
Error CanLink(Graph& graph, SocketHandle from, SocketHandle to);
Error AddLink(Graph& graph, SocketHandle from, SocketHandle to, LinkHandle* outLink);
// Loader path: inserts without any check (stale ends become dangling links). Run Validate afterwards.
Error AddLinkUnchecked(Graph& graph, SocketHandle from, SocketHandle to, LinkHandle* outLink);
Error RemoveLink(Graph& graph, LinkHandle link);

// ---- History -------------------------------------------------------------------------------------------------------
Error Undo(Graph& graph);
Error Redo(Graph& graph);
bool CanUndo(const Graph& graph);
bool CanRedo(const Graph& graph);
void ClearHistory(Graph& graph);  // releases retired rows; old handles stay stale forever
void BeginCommandGroup(Graph& graph);
Error EndCommandGroup(Graph& graph);

// ---- Queries -------------------------------------------------------------------------------------------------------
bool IsValid(const Graph& graph, NodeHandle node);
bool IsValid(const Graph& graph, SocketHandle socket);
bool IsValid(const Graph& graph, LinkHandle link);
u32 NodeCount(const Graph& graph);
u32 SocketCount(const Graph& graph);
u32 LinkCount(const Graph& graph);
Error GetNode(const Graph& graph, NodeHandle node, NodeRecord* out);
Error GetSocket(const Graph& graph, SocketHandle socket, SocketRecord* out);
Error GetLink(const Graph& graph, LinkHandle link, LinkRecord* out);
SocketHandle FindSocket(const Graph& graph, NodeHandle node, Direction direction, u32 slot);  // null if none
void ListNodes(const Graph& graph, std::vector<NodeHandle>& out);  // live handles, ascending slot index
void ListSockets(const Graph& graph, std::vector<SocketHandle>& out);
void ListLinks(const Graph& graph, std::vector<LinkHandle>& out);
u64 StructureVersion(const Graph& graph);
u64 DataVersion(const Graph& graph);
u32 TopoRebuildCount(const Graph& graph);

// Nodes in dependency order (every link goes from an earlier to a later node; ties broken by smallest slot index).
// Cached: recomputed (Kahn's algorithm) only when StructureVersion changed. CYCLE and an empty span when cyclic.
// The span stays valid until the next structural edit.
Error TopoOrder(Graph& graph, std::span<const NodeHandle>* out);

// Full consistency check. Writes up to `capacity` issues to `out` (may be null) and returns how many were found.
// Reports DANGLING_LINK, DIRECTION_MISMATCH, TYPE_MISMATCH, INPUT_OCCUPIED and CYCLE (one issue, `node` set).
u32 Validate(Graph& graph, ValidationIssue* out, u32 capacity);
}  // namespace graph
