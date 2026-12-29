// Source/Graph/Graph.h
// Typed node graph as data tables: SOA node, socket and link tables on core::HandlePool, type rules.
// It also has a topological-order cache and undo.
//
// Plain structs of columns plus free functions that take `Graph&`.
//
// Why DOD here:
//   - A graph document is edited and traversed by handle (link -> socket -> node), which is random access.
//   - Every hop is one array load by slot index.
//
// The three ideas of this file:
//   1. Tables = a core::HandlePool (slot bookkeeping) + one std::vector per column (structure of arrays).
//   2. A version counter: m_StructureVersion bumps on every topology change.
//      TopologicalOrderCache::m_BuiltVersion remembers which version the cached topological order belongs to.
//      So TopologicalOrder rebuilds lazily and only when needed.
//
//   3. Undo / redo through the undo tree (Source/Undo, domain GRAPH_CHANGES) and RETIRED rows (HandlePoolLifecycle.h).
//      A removed row keeps its slot, so undo brings back the same handle and later changes still point at the right objects.
//      A retired row stays retired until the history forgets the change that could bring it back.
//      That is ClearHistory, a cancelled group, or pruning past the step limit, undo::DEFAULT_STEP_LIMIT by default.
//
// Who calls it:
//   - The prismlab editor (Source/Editor/GraphDocument.h).
//   - The material code (Source/Material/NodeCatalog.h, Compiler.h).
//   - The tests and the benchmark in Source/Graph.

#pragma once

#include <span>
#include <vector>

#include "Core/Array.h"
#include "Graph/GraphTypes.h"
#include "Undo/UndoHistory.h"

namespace graph
{
	// ---- Data layout ---------------------------------------------------------------------------------------------------
	//
	// Tables:
	//   - Each table is a core::HandlePool plus one std::vector per column, all indexed by the handle's slot index.
	//   - The pool owns the slot bookkeeping: generation, in-use flag, free list.
	//   - The pool's own `m_Items` array holds the empty tag type, so the real data lives in the columns (structure of arrays).
	//   - A pass that only needs `m_Sockets.m_Node` touches only that column.
	//   - Slots of removed rows leave holes; loops skip them with core::ForEachLiveSlot.
	//
	// Adjacency:
	//   - It is stored inside the tables as intrusive singly linked lists of slot indices (INVALID_SLOT_INDEX terminates).
	//   - A hop is one array load by index.
	//
	//   m_FirstSocket -> m_NextSocket -> ...                  the node's sockets in creation order
	//   m_FirstFromLink -> m_NextFromLink -> ...              links leaving this socket
	//   m_FirstToLink -> m_NextToLink -> ...                  links entering this socket
	inline constexpr u32 INVALID_SLOT_INDEX = core::INVALID_HANDLE_POOL_INDEX;

	// Nodes: one slot per node. m_FirstSocket is the head of the intrusive socket list; m_VisitStamp is scratch.
	struct NodeTable
	{
		core::HandlePool<NodeTag> m_Pool;
		std::vector<u32> m_Type;
		std::vector<f32> m_Parameter;
		std::vector<u32> m_FirstSocket;
		// scratch for the cycle check: "visited" = stamp == the current epoch, no clearing
		std::vector<u32> m_VisitStamp;
	};

	// Sockets: type and direction are the data, the three index columns are the adjacency (see the list diagram above).
	struct SocketTable
	{
		core::HandlePool<SocketTag> m_Pool;
		std::vector<NodeHandle> m_Node;
		std::vector<SocketTypeID> m_Type;
		std::vector<Direction> m_Direction;
		std::vector<u16> m_Position;
		std::vector<u32> m_NextSocket;
		std::vector<u32> m_FirstFromLink;
		std::vector<u32> m_FirstToLink;
	};

	// Links: from / to are socket handles (generation-checked), the two next columns thread the link into the lists.
	struct LinkTable
	{
		core::HandlePool<LinkTag> m_Pool;
		std::vector<SocketHandle> m_FromSocket;
		std::vector<SocketHandle> m_ToSocket;
		std::vector<u32> m_NextFromLink;
		std::vector<u32> m_NextToLink;
	};

	// Derived data: rebuilt only when `m_BuiltVersion` differs from the graph's m_StructureVersion (lazy cache).
	// m_RebuildCount lets tests prove the cache works (no rebuild without a structural change). m_InDegree and m_ReadyHeap are
	// scratch buffers kept between rebuilds so a rebuild does not allocate; Validate also reads m_InDegree to find the
	// nodes left over by a cycle.
	struct TopologicalOrderCache
	{
		std::vector<NodeHandle> m_Order;
		u64 m_BuiltVersion = ~u64{ 0 };
		Error m_Error = Error::NONE;
		u32 m_RebuildCount = 0;
		std::vector<u32> m_InDegree; // scratch, per node slot
		// scratch: ready node slots, smallest index first (deterministic order)
		std::vector<u32> m_ReadyHeap;
	};

	// The graph's undo operations: UndoChange::m_Op of the GRAPH_CHANGES domain.
	// Their payloads are the record structs of GraphTypes.h, as bytes.
	// The change's target is the handle of the node, socket or link.
	// A handle here is its index and generation.
	//
	//   ADD_NODE       new = NodeRecord, then the node's SocketRecords in list order
	//   REMOVE_NODE    old = the same; the links it took with it are REMOVE_LINK changes recorded just before it
	//   ADD_SOCKET     new = SocketRecord
	//   ADD_LINK       new = LinkRecord           REMOVE_LINK    old = LinkRecord
	//   SET_NODE_DATA  old = NodeRecord before, new = NodeRecord after
	enum class GraphOp : u16
	{
		ADD_NODE,
		REMOVE_NODE,
		ADD_SOCKET,
		ADD_LINK,
		REMOVE_LINK,
		SET_NODE_DATA,
		COUNT,
	};

	// Applies and releases graph changes; bind it to the graph: `{ &graph::GRAPH_CHANGES, &graph }`.
	extern const undo::ChangeDomain GRAPH_CHANGES;

	// The whole document: three tables, rules, history, the version counters and the caches / scratch. A plain value:
	// create it with CreateGraph, free it with DestroyGraph (the pools own raw memory), pass it by reference.
	// GraphDesc::m_Allocator covers the three pools only; the topological cache and the scratch stacks are standard
	// containers on the global heap and so are outside the allocator leak report.
	struct Graph
	{
		NodeTable m_Nodes;
		SocketTable m_Sockets;
		LinkTable m_Links;
		TypeRules m_TypeRules;
		undo::UndoHistory m_History = // may also hold changes of other domains (a document's own)
			undo::CreateHistory(undo::DEFAULT_STEP_LIMIT);
		bool m_ShouldRecordHistory = true;
		// bumps on add/remove of nodes, sockets, links (topology may have changed)
		u64 m_StructureVersion = 0;
		// bumps on SetNodeType/SetNodeParameter (values changed, topology did not)
		u64 m_DataVersion = 0;
		TopologicalOrderCache m_TopologicalOrderCache;
		u32 m_VisitEpoch = 0;
		std::vector<u32> m_DepthFirstStack; // scratch for the cycle check
		// scratch for the record bytes of AddNode and RemoveNode (the history copies them); cleared at the start of the next edit,
		// capacity kept
		std::vector<u8> m_NodePayloadScratch;
	};

	// ---- Life time -----------------------------------------------------------------------------------------------------
	Graph CreateGraph(const GraphDesc& desc);

	void DestroyGraph(Graph& graph);

	// existing links are re-checked by Validate, not here
	void SetTypeRules(Graph& graph, const TypeRules& rules);

	// ---- Edits (each one is an undo step, or part of the open one; a new edit after an undo starts a new branch) --------

	// Socket types must be in range, with at most 65535 sockets per direction; outNode may be null.
	Error AddNode(Graph& graph, const NodeDesc& desc, NodeHandle* outNode);

	// Appends within its direction; outSocket may be null. Rejects stale nodes and unknown types.
	[[nodiscard]] Error AddSocket
	(
		Graph& graph,
		NodeHandle node,
		Direction direction,
		SocketTypeID type,
		SocketHandle* outSocket
	);

	Error RemoveNode(Graph& graph, NodeHandle node); // also removes every link attached to the node

	[[nodiscard]] Error SetNodeType(Graph& graph, NodeHandle node, u32 nodeType);

	[[nodiscard]] Error SetNodeParameter(Graph& graph, NodeHandle node, f32 parameter);

	// Checks handles, direction, types, the one-link-per-input rule, duplicates and cycles (in that order).
	[[nodiscard]] Error CanLink(Graph& graph, SocketHandle from, SocketHandle to);

	// Applies CanLink before insertion; outLink may be null.
	Error AddLink(Graph& graph, SocketHandle from, SocketHandle to, LinkHandle* outLink);

	// Loader path: inserts without any check (stale ends become dangling links). Run Validate afterwards.
	Error AddLinkUnchecked(Graph& graph, SocketHandle from, SocketHandle to, LinkHandle* outLink);

	Error RemoveLink(Graph& graph, LinkHandle link);

	// ---- History -------------------------------------------------------------------------------------------------------
	// For a graph used on its own (tests, tools): these bind only GRAPH_CHANGES. A document that records changes of its own
	// domains into m_History navigates it with undo:: calls and all its bindings instead.
	Error Undo(Graph& graph);

	Error Redo(Graph& graph);

	bool CanUndo(const Graph& graph);

	bool CanRedo(const Graph& graph);

	void ClearHistory(Graph& graph); // releases retired rows; old handles stay stale forever

	// Everything edited between the outermost Begin / End is one undo step named `label`.
	void BeginCommandGroup(Graph& graph, const char* label = "Edit graph");

	// Returns INVALID_ARGUMENT if no command group is open.
	Error EndCommandGroup(Graph& graph);

	// Abandons the open group: its edits are reverted and leave no undo step (a failed multi-step edit). Closes the group.
	//
	// Errors:
	//   - INVALID_ARGUMENT when no group is open.
	//   - INVALID_ARGUMENT when undo::CancelStep cannot revert the edits.
	//     That happens when the group also holds changes of a document's own domain, which is not bound here.
	//     It also happens when a change is refused.
	//     The group is then closed all the same, at every nesting level, and its changes stay as a normal undo step.
	//   - NO_HISTORY on a graph without history: the group is closed, but nothing was recorded, so its edits stay.
	[[nodiscard]] Error CancelCommandGroup(Graph& graph);

	// ---- Queries -------------------------------------------------------------------------------------------------------
	bool IsValid(const Graph& graph, NodeHandle node);

	bool IsValid(const Graph& graph, SocketHandle socket);

	bool IsValid(const Graph& graph, LinkHandle link);

	u32 NodeCount(const Graph& graph);

	u32 SocketCount(const Graph& graph);

	u32 LinkCount(const Graph& graph);

	// out must be non-null for a valid handle; a stale handle returns STALE_HANDLE without writing it.
	Error FindNodeRecord(const Graph& graph, NodeHandle node, NodeRecord* out);

	// out must be non-null for a valid handle; a stale handle returns STALE_HANDLE without writing it.
	Error FindSocketRecord(const Graph& graph, SocketHandle socket, SocketRecord* out);

	// out must be non-null for a valid handle; a stale handle returns STALE_HANDLE without writing it.
	Error FindLinkRecord(const Graph& graph, LinkHandle link, LinkRecord* out);

	// null if none
	[[nodiscard]] SocketHandle FindSocket(const Graph& graph, NodeHandle node, Direction direction, u32 position);

	// live handles, ascending slot index
	void ListNodes(const Graph& graph, std::vector<NodeHandle>& out);

	// Replaces out with live handles in ascending slot order.
	void ListSockets(const Graph& graph, std::vector<SocketHandle>& out);

	// Replaces out with live handles in ascending slot order.
	void ListLinks(const Graph& graph, std::vector<LinkHandle>& out);

	// Same, into an array on the caller's allocator (scratch); false when it is out of memory.
	bool ListLinks(const Graph& graph, core::Array<LinkHandle>& out);

	u64 StructureVersion(const Graph& graph);

	u64 DataVersion(const Graph& graph);

	u32 TopologicalOrderRebuildCount(const Graph& graph);

	// Nodes in dependency order (every link goes from an earlier to a later node; ties broken by smallest slot index).
	// Cached: recomputed (Kahn's algorithm) only when StructureVersion changed. CYCLE and an empty span when cyclic.
	// The span stays valid until the next structural edit.
	Error TopologicalOrder(Graph& graph, std::span<const NodeHandle>* out);

	// The nodes grouped by dependency level: level 0 has no incoming link, level k+1 holds the nodes whose longest chain of
	// predecessors has k+1 links. Nodes of one level never depend on each other, so a level can run in parallel (GraphJobs.h);
	// the levels run one after another. Level k is m_Nodes[m_LevelStart[k] .. m_LevelStart[k + 1]), ascending slot index.
	struct NodeLevels
	{
		std::vector<NodeHandle> m_Nodes;
		std::vector<u32> m_LevelStart; // LevelCount + 1 entries; empty for an empty graph
	};

	u32 LevelCount(const NodeLevels& levels);

	// Builds the levels from the topological order (CYCLE and empty levels when cyclic). `out` is overwritten.
	[[nodiscard]] Error TopologicalLevels(Graph& graph, NodeLevels* out);

	// Full consistency check. Writes up to `capacity` issues to `out` (may be null) and returns how many were found.
	// Reports DANGLING_LINK, DIRECTION_MISMATCH, TYPE_MISMATCH, INPUT_OCCUPIED and CYCLE (one issue, `node` set).
	u32 Validate(Graph& graph, ValidationIssue* out, u32 capacity);
} // namespace graph
