// Source/Graph/Graph.cpp
// SOA tables indexed by handle slot, intrusive adjacency lists, retire/revive for undo, Kahn topological-order cache.
//
// Free functions over the plain tables declared in Graph.h; no classes.
//
// Layout of this file:
//   - First the helpers in the anonymous namespace: columns, adjacency lists, row life cycle, commands, cycle check,
//     topological order.
//   - Then the public API in the same order as Graph.h: life time, edits, history, queries.
//
// Design choices and why:
//   - Columns indexed by slot: a hop link -> socket -> node is `column[handle.index]`, one load, no lookup table.
//   - Intrusive lists of slot indices: no per-node vectors, no allocation on link changes.
//   - Retire / revive / release (HandlePoolLifecycle.h): undo restores the SAME handle.
//     This works because a removed row keeps its slot until no change in the history can bring it back.
//     That happens, for example, at ClearHistory or a cancelled group.
//
//   - Undo stores deltas (records in the undo tree, Source/Undo), not snapshots.
//     So memory grows with the edit, not with the graph.
//   - Version counters: m_StructureVersion invalidates the topological order cache, m_DataVersion only counts value edits.
//   - Direct writes: an edit changes the tables at once.
//
// Benchmark: Bench/GraphBench.cpp times insert, delete, validate and topological order.

#include "Graph/Graph.h"

#include <algorithm>
#include <bit>
#include <cstdio>
#include <cstring>
#include <functional>

#include "Core/Assert.h"
#include "Graph/HandlePoolLifecycle.h"
#include "Profile/Profile.h"

namespace
{

	// Rebuilds the handle of a live or retired slot from its index (the current generation). Used when walking the
	// intrusive lists, which store slot indices only. Template machinery over the pool's tag type.
	template <typename T>
	core::Handle<T> MakeHandle(const core::HandlePool<T>& pool, u32 index)
	{
		return core::Handle<T>
		{
			.m_Index = index,
			.m_Generation = core::GetSlotGeneration(pool.m_Slots, index),
		};
	}

	// The three Resize*Columns functions keep every column the same length as its pool. They are called after every allocation
	// that may have grown the pool (AllocateHandleWithGrowth / ReserveFreeSlots double its capacity). New cells get the
	// "empty" value (INVALID_SLOT_INDEX for list heads).
	void ResizeNodeColumns(graph::NodeTable& table)
	{
		const size_t size = table.m_Pool.m_Slots.m_Capacity;

		if (table.m_Type.size() == size)
		{
			return;
		}

		table.m_Type.resize(size, 0);
		table.m_Parameter.resize(size, 0.0f);
		table.m_FirstSocket.resize(size, graph::INVALID_SLOT_INDEX);
		table.m_VisitStamp.resize(size, 0);
	}

	void ResizeSocketColumns(graph::SocketTable& table)
	{
		const core::SlotTable& slots = table.m_Pool.m_Slots;
		const size_t size = slots.m_Capacity;

		if (table.m_Node.size() == size)
		{
			return;
		}

		table.m_Node.resize(size);
		table.m_Type.resize(size, 0);
		table.m_Direction.resize(size, graph::Direction::INPUT);
		table.m_Position.resize(size, 0);
		table.m_NextSocket.resize(size, graph::INVALID_SLOT_INDEX);
		table.m_FirstFromLink.resize(size, graph::INVALID_SLOT_INDEX);
		table.m_FirstToLink.resize(size, graph::INVALID_SLOT_INDEX);
	}

	void ResizeLinkColumns(graph::LinkTable& table)
	{
		const core::SlotTable& slots = table.m_Pool.m_Slots;
		const size_t size = slots.m_Capacity;

		if (table.m_FromSocket.size() == size)
		{
			return;
		}

		table.m_FromSocket.resize(size);
		table.m_ToSocket.resize(size);
		table.m_NextFromLink.resize(size, graph::INVALID_SLOT_INDEX);
		table.m_NextToLink.resize(size, graph::INVALID_SLOT_INDEX);
	}

	// ---- Adjacency lists -----------------------------------------------------------------------------------------------

	// Appends at the END of the node's list (a walk), so sockets stay in creation order: FindSocket and the slot numbers
	// rely on that order. Node socket counts are small, so the walk is cheap.
	void AppendSocketToNodeList(graph::Graph& graph, u32 nodeIndex, u32 socketIndex)
	{
		u32* next = &graph.m_Nodes.m_FirstSocket[nodeIndex];

		while (*next != graph::INVALID_SLOT_INDEX)
		{
			next = &graph.m_Sockets.m_NextSocket[*next];
		}

		*next = socketIndex;
		graph.m_Sockets.m_NextSocket[socketIndex] = graph::INVALID_SLOT_INDEX;
	}

	// Removes one socket from its node's list (only the ADD_SOCKET undo needs it; node removal retires the whole list).
	void RemoveSocketFromNodeList(graph::Graph& graph, u32 nodeIndex, u32 socketIndex)
	{
		u32* next = &graph.m_Nodes.m_FirstSocket[nodeIndex];

		while (*next != graph::INVALID_SLOT_INDEX && *next != socketIndex)
		{
			next = &graph.m_Sockets.m_NextSocket[*next];
		}

		if (*next == socketIndex)
		{
			*next = graph.m_Sockets.m_NextSocket[socketIndex];
		}
	}

	// Push-front into both socket lists; a stale end (dangling link from the unchecked loader path) is skipped.
	void AddLinkToSocketLists(graph::Graph& graph, u32 linkIndex)
	{
		const graph::SocketHandle from = graph.m_Links.m_FromSocket[linkIndex];
		const graph::SocketHandle to = graph.m_Links.m_ToSocket[linkIndex];
		graph.m_Links.m_NextFromLink[linkIndex] = graph::INVALID_SLOT_INDEX;
		graph.m_Links.m_NextToLink[linkIndex] = graph::INVALID_SLOT_INDEX;

		if (IsValid(graph, from))
		{
			graph.m_Links.m_NextFromLink[linkIndex] = graph.m_Sockets.m_FirstFromLink[from.m_Index];
			graph.m_Sockets.m_FirstFromLink[from.m_Index] = linkIndex;
		}

		if (IsValid(graph, to))
		{
			graph.m_Links.m_NextToLink[linkIndex] = graph.m_Sockets.m_FirstToLink[to.m_Index];
			graph.m_Sockets.m_FirstToLink[to.m_Index] = linkIndex;
		}
	}

	// Inverse of AddLinkToSocketLists: removes the link from the from-socket's and the to-socket's lists (a walk per list, lists are
	// short). A stale end is skipped, as in AddLinkToSocketLists.
	void RemoveLinkFromSocketLists(graph::Graph& graph, u32 linkIndex)
	{
		const graph::SocketHandle from = graph.m_Links.m_FromSocket[linkIndex];
		const graph::SocketHandle to = graph.m_Links.m_ToSocket[linkIndex];

		if (IsValid(graph, from))
		{
			u32* next = &graph.m_Sockets.m_FirstFromLink[from.m_Index];

			while (*next != graph::INVALID_SLOT_INDEX && *next != linkIndex)
			{
				next = &graph.m_Links.m_NextFromLink[*next];
			}

			if (*next == linkIndex)
			{
				*next = graph.m_Links.m_NextFromLink[linkIndex];
			}
		}

		if (IsValid(graph, to))
		{
			u32* next = &graph.m_Sockets.m_FirstToLink[to.m_Index];

			while (*next != graph::INVALID_SLOT_INDEX && *next != linkIndex)
			{
				next = &graph.m_Links.m_NextToLink[*next];
			}

			if (*next == linkIndex)
			{
				*next = graph.m_Links.m_NextToLink[linkIndex];
			}
		}
	}

	// ---- Row life cycle: retire (hidden, slot kept for undo), revive (same handle back), release (slot reusable) -------

	// ---- Recording undo changes ----------------------------------------------------------------------------------------

	template <typename T>
	std::span<const u8> BytesOf(const T& record)
	{
		return { reinterpret_cast<const u8*>(&record), sizeof(T) };
	}

	template <typename T>
	void AppendRecord(std::vector<u8>& payload, const T& record)
	{
		const std::span<const u8> bytes = BytesOf(record);
		payload.insert(payload.end(), bytes.begin(), bytes.end());
	}

	// Records are copied out of the arena (its bytes have no alignment guarantee).
	template <typename T>
	T ReadRecord(std::span<const u8> bytes, size_t offset)
	{
		T record;
		std::memcpy(&record, bytes.data() + offset, sizeof(T));

		return record;
	}

	size_t SocketRecordCount(std::span<const u8> nodeBytes)
	{
		return (nodeBytes.size() - sizeof(graph::NodeRecord)) / sizeof(graph::SocketRecord);
	}

	// One change of the GRAPH_CHANGES domain into the open step (each public edit opens one, see EditStep).
	template <typename HandleType>
	void RecordGraphChange
	(
		graph::Graph& graph,
		graph::GraphOp op,
		HandleType target,
		const char* what,
		std::span<const u8> oldBytes,
		std::span<const u8> newBytes
	)
	{
		char path[undo::PATH_CAPACITY];
		std::snprintf(path, sizeof(path), "%s %u:%u", what, target.m_Index, target.m_Generation);

		undo::ChangeDesc desc;
		desc.m_Domain = &graph::GRAPH_CHANGES;
		desc.m_Op = static_cast<u16>(op);
		desc.m_TargetIndex = target.m_Index;
		desc.m_TargetGeneration = target.m_Generation;
		desc.m_Path = path;
		undo::RecordChange(graph.m_History, desc, oldBytes, newBytes);
	}

	// Pruning rebuilds the whole history, so the graph waits until the steps are this fraction of the limit above
	// it: one rebuild then pays for many edits.
	constexpr u32 PRUNE_SLACK_DIVISOR = 8;

	// Drops the oldest states once the history is past its step limit by more than the slack, or past its byte
	// limit; does nothing while a step is open. Changes of a document's own domains need no binding here: only
	// the graph's changes keep something to release.
	void PruneGraphHistory(graph::Graph& graph)
	{
		const u64 limit = graph.m_History.m_StepLimit;
		const bool isWithinStepSlack = undo::StepCount(graph.m_History) - 1 <= limit + limit / PRUNE_SLACK_DIVISOR;

		const bool isWithinByteLimit = undo::HistoryBytes(graph.m_History) <= graph.m_History.m_ByteLimit;

		if (isWithinStepSlack && isWithinByteLimit)
		{
			return;
		}

		const undo::DomainBinding bindings[] =
		{
			{ .m_Domain = &graph::GRAPH_CHANGES, .m_Context = &graph },
		};

		undo::PruneHistory(graph.m_History, bindings);
	}

	// Every public edit is one undo step, or part of the step a group (or a document) has open: Begin / End nest.
	struct EditStep
	{
		graph::Graph& m_Graph;
		bool m_IsRecording;

		EditStep(graph::Graph& graph, const char* label)
			: m_Graph(graph)
			, m_IsRecording(graph.m_ShouldRecordHistory)
		{
			if (m_IsRecording)
			{
				undo::BeginStep(m_Graph.m_History, label);
			}
		}

		~EditStep()
		{
			if (m_IsRecording)
			{
				undo::EndStep(m_Graph.m_History);
				PruneGraphHistory(m_Graph);
			}
		}

		EditStep(const EditStep&) = delete;
		EditStep& operator=(const EditStep&) = delete;
	};

	// Retire = hide the row but keep its slot: the handle reads as stale, the slot stays off the free list so undo can
	// revive the same handle.
	void RetireLink(graph::Graph& graph, graph::LinkHandle link)
	{
		RemoveLinkFromSocketLists(graph, link.m_Index);
		const bool retired = graph::RetireHandle(graph.m_Links.m_Pool, link);
		CORE_ASSERT(retired);
		MARK_UNUSED(retired);
	}

	// Revive = undo of retire: the same handle becomes live again and the row is rewritten from the command record.
	// False, with nothing written, when the record's handle names no retired slot
	// or an endpoint socket is not live (a damaged change).
	[[nodiscard]] bool ReviveLink(graph::Graph& graph, const graph::LinkRecord& record)
	{
		// A tampered record could name a dangling endpoint: both sockets must be live before anything is written.
		const bool isFromLive = core::IsHandleValid(graph.m_Sockets.m_Pool, record.m_FromSocket);
		const bool isToLive = core::IsHandleValid(graph.m_Sockets.m_Pool, record.m_ToSocket);

		if (!isFromLive || !isToLive)
		{
			return false;
		}

		if (!ReviveHandle(graph.m_Links.m_Pool, record.m_Link))
		{
			return false;
		}

		graph.m_Links.m_FromSocket[record.m_Link.m_Index] = record.m_FromSocket;
		graph.m_Links.m_ToSocket[record.m_Link.m_Index] = record.m_ToSocket;
		AddLinkToSocketLists(graph, record.m_Link.m_Index);

		return true;
	}

	// `shouldDetachFromNode`: the socket leaves a live node (ADD_SOCKET undo).
	// Otherwise the whole node retires and keeps its list.
	void RetireSocket(graph::Graph& graph, graph::SocketHandle socket, bool shouldDetachFromNode)
	{
		if (shouldDetachFromNode)
		{
			RemoveSocketFromNodeList(graph, graph.m_Sockets.m_Node[socket.m_Index].m_Index, socket.m_Index);
		}

		const bool retired = graph::RetireHandle(graph.m_Sockets.m_Pool, socket);
		CORE_ASSERT(retired);
		MARK_UNUSED(retired);
	}

	// Fills the socket's columns from a record and appends it to its node. Shared by AddNode / AddSocket (first "do")
	// and by the revive path (undo / redo), so the first do and a redo cannot drift apart.
	// `knownTail` is the node's current last socket when the caller tracks it (AddNode appends a run of sockets to a
	// fresh node), making the append O(1); INVALID_SLOT_INDEX means "unknown": walk the list.
	void WriteSocket(graph::Graph& graph, const graph::SocketRecord& record, u32 knownTail = graph::INVALID_SLOT_INDEX)
	{
		const u32 index = record.m_Socket.m_Index;
		graph.m_Sockets.m_Node[index] = record.m_Node;
		graph.m_Sockets.m_Type[index] = record.m_Type;
		graph.m_Sockets.m_Direction[index] = record.m_Direction;
		graph.m_Sockets.m_Position[index] = record.m_Position;
		graph.m_Sockets.m_FirstFromLink[index] = graph::INVALID_SLOT_INDEX;
		graph.m_Sockets.m_FirstToLink[index] = graph::INVALID_SLOT_INDEX;

		if (knownTail == graph::INVALID_SLOT_INDEX)
		{
			AppendSocketToNodeList(graph, record.m_Node.m_Index, index);
		}
		else
		{
			graph.m_Sockets.m_NextSocket[knownTail] = index;
			graph.m_Sockets.m_NextSocket[index] = graph::INVALID_SLOT_INDEX;
		}
	}

	// True when the record names a retired socket slot whose row still belongs to the record's node (a retired row keeps
	// its columns). Reads only.
	[[nodiscard]] bool IsSocketRecordRevivable(const graph::Graph& graph, const graph::SocketRecord& record)
	{
		const bool isSlotRetired = graph::IsHandleRetired(graph.m_Sockets.m_Pool, record.m_Socket);

		if (!isSlotRetired)
		{
			return false;
		}

		return graph.m_Sockets.m_Node[record.m_Socket.m_Index] == record.m_Node;
	}

	// False, with nothing written, when the record names no live node or no retired socket slot of that node.
	// `knownTail` is the node's current last socket when the caller revives a run of sockets in order (see WriteSocket).
	[[nodiscard]] bool ReviveSocket
	(
		graph::Graph& graph,
		const graph::SocketRecord& record,
		u32 knownTail = graph::INVALID_SLOT_INDEX
	)
	{
		const bool isNodeValid = core::IsHandleValid(graph.m_Nodes.m_Pool, record.m_Node);

		if (!isNodeValid)
		{
			return false;
		}

		const bool isRevivable = IsSocketRecordRevivable(graph, record);

		if (!isRevivable)
		{
			return false;
		}

		const bool isRevived = ReviveHandle(graph.m_Sockets.m_Pool, record.m_Socket);

		if (!isRevived)
		{
			return false;
		}

		WriteSocket(graph, record, knownTail);

		return true;
	}

	// Retires the node and all its sockets, which keep their list order (so a revive finds them as they were). It does
	// not touch links: the caller retires them first (RemoveNodeRows, ApplyGraphChange), or none exist (undo of ADD_NODE).
	void RetireNodeRows(graph::Graph& graph, graph::NodeHandle node)
	{
		for (u32 socketSlot = graph.m_Nodes.m_FirstSocket[node.m_Index]; socketSlot != graph::INVALID_SLOT_INDEX;
			 socketSlot = graph.m_Sockets.m_NextSocket[socketSlot])
		{
			RetireSocket(graph, MakeHandle(graph.m_Sockets.m_Pool, socketSlot), false);
		}

		const bool retired = graph::RetireHandle(graph.m_Nodes.m_Pool, node);
		CORE_ASSERT(retired);
		MARK_UNUSED(retired);
	}

	// True when every row of a node's records can be revived: the node slot is retired, each socket record names this
	// node and a retired socket slot of it, and no socket slot is named twice. Reads only.
	[[nodiscard]] bool AreNodeRecordsRevivable
	(
		const graph::Graph& graph,
		const graph::NodeRecord& nodeRecord,
		std::span<const graph::SocketRecord> socketRecords
	)
	{
		if (!graph::IsHandleRetired(graph.m_Nodes.m_Pool, nodeRecord.m_Node))
		{
			return false;
		}

		std::vector<u32> socketSlots;
		socketSlots.reserve(socketRecords.size());

		for (const graph::SocketRecord& socket : socketRecords)
		{
			if (socket.m_Node != nodeRecord.m_Node)
			{
				return false;
			}

			const bool isRevivable = IsSocketRecordRevivable(graph, socket);

			if (!isRevivable)
			{
				return false;
			}

			socketSlots.push_back(socket.m_Socket.m_Index);
		}

		std::sort(socketSlots.begin(), socketSlots.end());

		return std::adjacent_find(socketSlots.begin(), socketSlots.end()) == socketSlots.end();
	}

	// False, with nothing written, when any record cannot be revived (a damaged change): all are checked first.
	[[nodiscard]] bool ReviveNodeRows
	(
		graph::Graph& graph,
		const graph::NodeRecord& nodeRecord,
		std::span<const graph::SocketRecord> socketRecords
	)
	{
		if (!AreNodeRecordsRevivable(graph, nodeRecord, socketRecords))
		{
			return false;
		}

		const bool isNodeRevived = ReviveHandle(graph.m_Nodes.m_Pool, nodeRecord.m_Node);
		CORE_ASSERT(isNodeRevived);
		MARK_UNUSED(isNodeRevived);
		graph.m_Nodes.m_Type[nodeRecord.m_Node.m_Index] = nodeRecord.m_Type;
		graph.m_Nodes.m_Parameter[nodeRecord.m_Node.m_Index] = nodeRecord.m_Parameter;
		graph.m_Nodes.m_FirstSocket[nodeRecord.m_Node.m_Index] = graph::INVALID_SLOT_INDEX;

		// the sockets come back in their old order, so each is appended after the previous one without a list walk
		u32 tailSocket = graph::INVALID_SLOT_INDEX;

		for (const graph::SocketRecord& socket : socketRecords)
		{
			const bool isSocketRevived = ReviveSocket(graph, socket, tailSocket);
			CORE_ASSERT(isSocketRevived);
			MARK_UNUSED(isSocketRevived);
			tailSocket = socket.m_Socket.m_Index;
		}

		return true;
	}

	// Retires every link threaded on the list headed by `*head` (recording each when asked); RetireLink unthreads the head.
	void RemoveLinksFromList(graph::Graph& graph, u32* head, bool shouldRecord)
	{
		while (*head != graph::INVALID_SLOT_INDEX) // RetireLink unthreads the head, so this loop ends
		{
			const graph::LinkHandle link = MakeHandle(graph.m_Links.m_Pool, *head);

			if (shouldRecord)
			{
				const graph::LinkRecord record =
				{
					.m_Link = link,
					.m_FromSocket = graph.m_Links.m_FromSocket[link.m_Index],
					.m_ToSocket = graph.m_Links.m_ToSocket[link.m_Index],
				};

				RecordGraphChange(graph, graph::GraphOp::REMOVE_LINK, link, "link", BytesOf(record), {});
			}

			RetireLink(graph, link);

			if (!graph.m_ShouldRecordHistory)
			{
				FreeRetiredHandle(graph.m_Links.m_Pool, link);
			}
		}
	}

	// Takes every link off the node's sockets (recording each when history is on), then retires the node and sockets.
	void RemoveNodeRows(graph::Graph& graph, graph::NodeHandle node, bool shouldRecord)
	{
		for (u32 s = graph.m_Nodes.m_FirstSocket[node.m_Index]; s != graph::INVALID_SLOT_INDEX;
			 s = graph.m_Sockets.m_NextSocket[s])
		{
			u32* const lists[2] = { &graph.m_Sockets.m_FirstFromLink[s], &graph.m_Sockets.m_FirstToLink[s] };

			for (u32* head : lists)
			{
				RemoveLinksFromList(graph, head, shouldRecord);
			}
		}

		RetireNodeRows(graph, node);
	}

	// ---- Undo changes --------------------------------------------------------------------------------------------------

	// True when the payload of `change` lies inside the arena and has the size the records of its op need.
	bool IsPayloadValid(const undo::UndoHistory& history, const undo::UndoChange& change)
	{
		const u64 byteCount = history.m_Bytes.size();

		if (static_cast<u64>(change.m_OldBegin) + change.m_OldSize > byteCount ||
			static_cast<u64>(change.m_NewBegin) + change.m_NewSize > byteCount)
		{
			return false;
		}

		const auto isNodePayload = [](size_t size)
		{
			return size >= sizeof(graph::NodeRecord) &&
				(size - sizeof(graph::NodeRecord)) % sizeof(graph::SocketRecord) == 0;
		};

		switch (static_cast<graph::GraphOp>(change.m_Op))
		{
			case graph::GraphOp::ADD_NODE: return isNodePayload(change.m_NewSize);
			case graph::GraphOp::REMOVE_NODE: return isNodePayload(change.m_OldSize);
			case graph::GraphOp::ADD_SOCKET: return change.m_NewSize == sizeof(graph::SocketRecord);
			case graph::GraphOp::ADD_LINK: return change.m_NewSize == sizeof(graph::LinkRecord);
			case graph::GraphOp::REMOVE_LINK: return change.m_OldSize == sizeof(graph::LinkRecord);
			case graph::GraphOp::SET_NODE_DATA:
				return change.m_OldSize == sizeof(graph::NodeRecord) &&
					change.m_NewSize == sizeof(graph::NodeRecord);
			case graph::GraphOp::COUNT: break;
		}

		return false;
	}

	[[nodiscard]] bool HasSocketLinks(const graph::Graph& graph, u32 socketIndex)
	{
		return graph.m_Sockets.m_FirstFromLink[socketIndex] != graph::INVALID_SLOT_INDEX ||
			graph.m_Sockets.m_FirstToLink[socketIndex] != graph::INVALID_SLOT_INDEX;
	}

	[[nodiscard]] bool HasNodeLinks(const graph::Graph& graph, graph::NodeHandle node)
	{
		for (u32 socketSlot = graph.m_Nodes.m_FirstSocket[node.m_Index]; socketSlot != graph::INVALID_SLOT_INDEX;
			 socketSlot = graph.m_Sockets.m_NextSocket[socketSlot])
		{
			if (HasSocketLinks(graph, socketSlot))
			{
				return true;
			}
		}

		return false;
	}

	// ADD_NODE and REMOVE_NODE: revives or retires the node with its sockets.
	undo::UndoError ApplyNodeChange
	(
		graph::Graph& graph,
		const undo::UndoHistory& history,
		const undo::UndoChange& change,
		bool isForward
	)
	{
		const bool isAdd = static_cast<graph::GraphOp>(change.m_Op) == graph::GraphOp::ADD_NODE;
		const std::span<const u8> bytes = isAdd ? undo::NewBytes(history, change) : undo::OldBytes(history, change);

		const graph::NodeRecord node = ReadRecord<graph::NodeRecord>(bytes, 0);

		if (isAdd == isForward)
		{
			std::vector<graph::SocketRecord> sockets(SocketRecordCount(bytes));

			for (size_t i = 0; i < sockets.size(); ++i)
			{
				sockets[i] =
					ReadRecord<graph::SocketRecord>(bytes, sizeof(graph::NodeRecord) + i * sizeof(graph::SocketRecord));
			}

			if (!ReviveNodeRows(graph, node, sockets))
			{
				return undo::UndoError::APPLY_FAILED;
			}
		}
		else
		{
			if (!core::IsHandleValid(graph.m_Nodes.m_Pool, node.m_Node))
			{
				return undo::UndoError::APPLY_FAILED;
			}

			// Its links are separate changes, already retired; a damaged history can leave one on it, which would lose its end.
			if (HasNodeLinks(graph, node.m_Node))
			{
				return undo::UndoError::APPLY_FAILED;
			}

			RetireNodeRows(graph, node.m_Node);
		}

		++graph.m_StructureVersion;

		return undo::UndoError::NONE;
	}

	// ADD_SOCKET: revives the socket going forward, retires it going back.
	undo::UndoError ApplySocketChange
	(
		graph::Graph& graph,
		const undo::UndoHistory& history,
		const undo::UndoChange& change,
		bool isForward
	)
	{
		const graph::SocketRecord socket = ReadRecord<graph::SocketRecord>(undo::NewBytes(history, change), 0);

		if (isForward)
		{
			if (!ReviveSocket(graph, socket))
			{
				return undo::UndoError::APPLY_FAILED;
			}
		}
		else
		{
			// a link still on the socket (a damaged history) would lose its end
			const bool isValid = IsValid(graph, socket.m_Socket);
			const bool isRetirable = isValid && !HasSocketLinks(graph, socket.m_Socket.m_Index);

			if (!isRetirable)
			{
				return undo::UndoError::APPLY_FAILED;
			}

			RetireSocket(graph, socket.m_Socket, true);
		}

		++graph.m_StructureVersion;

		return undo::UndoError::NONE;
	}

	// ADD_LINK and REMOVE_LINK: revives or retires the link.
	undo::UndoError ApplyLinkChange
	(
		graph::Graph& graph,
		const undo::UndoHistory& history,
		const undo::UndoChange& change,
		bool isForward
	)
	{
		const bool isAdd = static_cast<graph::GraphOp>(change.m_Op) == graph::GraphOp::ADD_LINK;
		const graph::LinkRecord link =
			ReadRecord<graph::LinkRecord>(isAdd ? undo::NewBytes(history, change) : undo::OldBytes(history, change), 0);

		if (isAdd == isForward)
		{
			if (!ReviveLink(graph, link))
			{
				return undo::UndoError::APPLY_FAILED;
			}
		}
		else
		{
			if (!core::IsHandleValid(graph.m_Links.m_Pool, link.m_Link))
			{
				return undo::UndoError::APPLY_FAILED;
			}

			RetireLink(graph, link.m_Link);
		}

		++graph.m_StructureVersion;

		return undo::UndoError::NONE;
	}

	// SET_NODE_DATA: writes the type and parameter of the record back; the data version moves, not the structure's.
	undo::UndoError ApplyNodeDataChange
	(
		graph::Graph& graph,
		const undo::UndoHistory& history,
		const undo::UndoChange& change,
		undo::ApplyDirection direction
	)
	{
		const graph::NodeRecord node = ReadRecord<graph::NodeRecord>(undo::BytesToWrite(history, change, direction), 0);

		if (!core::IsHandleValid(graph.m_Nodes.m_Pool, node.m_Node))
		{
			return undo::UndoError::APPLY_FAILED;
		}

		graph.m_Nodes.m_Type[node.m_Node.m_Index] = node.m_Type;
		graph.m_Nodes.m_Parameter[node.m_Node.m_Index] = node.m_Parameter;
		++graph.m_DataVersion;

		return undo::UndoError::NONE;
	}

	// Undo and redo write rows back from the records; the same functions run for the first "do" where possible.
	// ApplyGraphChange is the GRAPH_CHANGES domain's m_Apply: REVERT undoes one change, APPLY redoes it. Both bump
	// m_StructureVersion (or m_DataVersion for SET_NODE_DATA), so the topological order cache notices undo and redo too.
	undo::UndoError ApplyGraphChange
	(
		void* context,
		const undo::UndoHistory& history,
		const undo::UndoChange& change,
		undo::ApplyDirection direction
	)
	{
		graph::Graph& graph = *static_cast<graph::Graph*>(context);

		if (!IsPayloadValid(history, change))
		{
			return undo::UndoError::APPLY_FAILED;
		}

		const bool isForward = direction == undo::ApplyDirection::APPLY;

		switch (static_cast<graph::GraphOp>(change.m_Op))
		{
			case graph::GraphOp::ADD_NODE:
			case graph::GraphOp::REMOVE_NODE: return ApplyNodeChange(graph, history, change, isForward);
			case graph::GraphOp::ADD_SOCKET: return ApplySocketChange(graph, history, change, isForward);
			case graph::GraphOp::ADD_LINK:
			case graph::GraphOp::REMOVE_LINK: return ApplyLinkChange(graph, history, change, isForward);
			case graph::GraphOp::SET_NODE_DATA: return ApplyNodeDataChange(graph, history, change, direction);
			case graph::GraphOp::COUNT: break;
		}

		return undo::UndoError::APPLY_FAILED;
	}

	// The GRAPH_CHANGES domain's m_Release: the history forgets `change`.
	//
	// When it is called:
	//   - ClearHistory, a cancelled group, a drag dropped as unchanged, pruning.
	//
	// What it frees:
	//   - FreeRetiredHandle refuses a live row and a handle of an older generation, so calling it twice is harmless.
	//   - ClearHistory and CancelStep leave nothing that could bring a named row back.
	//   - Pruning keeps later changes, so it frees only what no kept change can revive.
	//   - Those are the rows of an undone add (a dropped branch) and of an applied removal (now permanent).
	void ReleaseGraphChange(void* context, const undo::UndoHistory& history, const undo::UndoChange& change)
	{
		graph::Graph& graph = *static_cast<graph::Graph*>(context);

		if (!IsPayloadValid(history, change))
		{
			return;
		}

		const graph::GraphOp op = static_cast<graph::GraphOp>(change.m_Op);
		const bool isRemoval = op == graph::GraphOp::REMOVE_NODE || op == graph::GraphOp::REMOVE_LINK;

		if (history.m_IsPruning)
		{
			const bool isApplied = undo::IsChangeApplied(history, change);

			if (isRemoval != isApplied)
			{
				return;
			}
		}

		switch (op)
		{
			case graph::GraphOp::ADD_NODE:
			case graph::GraphOp::REMOVE_NODE:
			{
				const std::span<const u8> bytes =
					op == graph::GraphOp::ADD_NODE
						? undo::NewBytes(history, change)
						: undo::OldBytes(history, change);

				for (size_t i = 0; i < SocketRecordCount(bytes); ++i)
				{
					FreeRetiredHandle
					(
						graph.m_Sockets.m_Pool,
						ReadRecord<graph::SocketRecord>(bytes, sizeof(graph::NodeRecord) + i * sizeof(graph::SocketRecord))
							.m_Socket
					);
				}

				FreeRetiredHandle(graph.m_Nodes.m_Pool, ReadRecord<graph::NodeRecord>(bytes, 0).m_Node);
				break;
			}
			case graph::GraphOp::ADD_SOCKET:
				FreeRetiredHandle
				(
					graph.m_Sockets.m_Pool,
					ReadRecord<graph::SocketRecord>(undo::NewBytes(history, change), 0).m_Socket
				);

				break;
			case graph::GraphOp::ADD_LINK:
				FreeRetiredHandle
				(
					graph.m_Links.m_Pool,
					ReadRecord<graph::LinkRecord>(undo::NewBytes(history, change), 0).m_Link
				);

				break;
			case graph::GraphOp::REMOVE_LINK:
				FreeRetiredHandle
				(
					graph.m_Links.m_Pool,
					ReadRecord<graph::LinkRecord>(undo::OldBytes(history, change), 0).m_Link
				);

				break;
			case graph::GraphOp::SET_NODE_DATA:
			case graph::GraphOp::COUNT: break;
		}
	}

	bool IsTypeValid(const graph::Graph& graph, graph::SocketTypeID type)
	{
		return type < graph.m_TypeRules.m_TypeCount;
	}

	// ---- Cycle check and topological order -----------------------------------------------------------------------------

	// Marks and pushes the node a link points at when it is valid and not yet visited.
	void PushUnvisitedLinkTarget(graph::Graph& graph, u32 linkSlot, std::vector<u32>& stack)
	{
		const graph::SocketHandle to = graph.m_Links.m_ToSocket[linkSlot];

		if (!IsValid(graph, to))
		{
			return;
		}

		const u32 next = graph.m_Sockets.m_Node[to.m_Index].m_Index;

		if (graph.m_Nodes.m_VisitStamp[next] == graph.m_VisitEpoch)
		{
			return;
		}

		graph.m_Nodes.m_VisitStamp[next] = graph.m_VisitEpoch;
		stack.push_back(next);
	}

	// Marks and pushes every not-yet-visited node that `node` has a valid outgoing link to.
	void PushUnvisitedSuccessors(graph::Graph& graph, u32 node, std::vector<u32>& stack)
	{
		for (u32 s = graph.m_Nodes.m_FirstSocket[node]; s != graph::INVALID_SLOT_INDEX; s = graph.m_Sockets.m_NextSocket[s])
		{
			for (u32 linkSlot = graph.m_Sockets.m_FirstFromLink[s]; linkSlot != graph::INVALID_SLOT_INDEX;
				 linkSlot = graph.m_Links.m_NextFromLink[linkSlot])
			{
				PushUnvisitedLinkTarget(graph, linkSlot, stack);
			}
		}
	}

	// Called by CanLink to reject a link that would close a cycle.
	// Depth-first walk downstream from `start`; true when it reaches `target`. The visit stamp avoids clearing a visited
	// array per query: a node is visited when its stamp equals the current epoch.
	bool CanReach(graph::Graph& graph, u32 start, u32 target)
	{
		PROFILE_ZONE("graph::CycleCheck");

		if (++graph.m_VisitEpoch == 0)
		{
			std::fill(graph.m_Nodes.m_VisitStamp.begin(), graph.m_Nodes.m_VisitStamp.end(), 0u);
			graph.m_VisitEpoch = 1;
		}

		std::vector<u32>& stack = graph.m_DepthFirstStack;
		stack.clear();
		stack.push_back(start);
		graph.m_Nodes.m_VisitStamp[start] = graph.m_VisitEpoch;

		while (!stack.empty())
		{
			const u32 node = stack.back();
			stack.pop_back();

			if (node == target)
			{
				return true;
			}

			PushUnvisitedSuccessors(graph, node, stack);
		}

		return false;
	}

	// Kahn step for one link: decrements the in-degree of the node the link points at and heaps it when it reaches zero.
	void ReleaseLinkTarget(graph::Graph& graph, u32 link, const std::greater<u32>& minFirst)
	{
		graph::TopologicalOrderCache& topologicalOrder = graph.m_TopologicalOrderCache;
		const graph::SocketHandle to = graph.m_Links.m_ToSocket[link];

		if (!IsValid(graph, to))
		{
			return;
		}

		const u32 next = graph.m_Sockets.m_Node[to.m_Index].m_Index;

		if (--topologicalOrder.m_InDegree[next] != 0)
		{
			return;
		}

		topologicalOrder.m_ReadyHeap.push_back(next);
		std::push_heap(topologicalOrder.m_ReadyHeap.begin(), topologicalOrder.m_ReadyHeap.end(), minFirst);
	}

	// Kahn step: decrements the in-degree of every valid successor of `node` and heaps those that reach zero.
	void ReleaseSuccessors(graph::Graph& graph, u32 node, const std::greater<u32>& minFirst)
	{
		for (u32 s = graph.m_Nodes.m_FirstSocket[node]; s != graph::INVALID_SLOT_INDEX; s = graph.m_Sockets.m_NextSocket[s])
		{
			for (u32 l = graph.m_Sockets.m_FirstFromLink[s]; l != graph::INVALID_SLOT_INDEX;
				 l = graph.m_Links.m_NextFromLink[l])
			{
				ReleaseLinkTarget(graph, l, minFirst);
			}
		}
	}

	// Called by TopologicalOrder when m_BuiltVersion != m_StructureVersion (the version counter is what makes the cache lazy).
	// Kahn's algorithm. Ready nodes wait in a min-heap of slot indices, so the order depends only on which nodes and
	// links exist, never on list order or insertion history (undo then redo yields the same order).
	// Benchmark "topo" and "validate" (GraphBench.cpp) time this function.
	void RebuildTopologicalOrder(graph::Graph& graph)
	{
		PROFILE_ZONE("graph::TopoRebuild");
		graph::TopologicalOrderCache& topologicalOrder = graph.m_TopologicalOrderCache;
		const core::SlotTable& nodeSlots = graph.m_Nodes.m_Pool.m_Slots;
		const core::SlotTable& linkSlots = graph.m_Links.m_Pool.m_Slots;
		const u32 nodeSlotCount = nodeSlots.m_Capacity;
		topologicalOrder.m_InDegree.assign(nodeSlotCount, 0);
		topologicalOrder.m_Order.clear();
		topologicalOrder.m_ReadyHeap.clear();

		// In-degree: one pass over the link table, two dependent loads per link (link -> socket -> node).
		core::ForEachLiveSlot
		(
			linkSlots,
			[&](u32 l)
			{
				const graph::SocketHandle from = graph.m_Links.m_FromSocket[l];
				const graph::SocketHandle to = graph.m_Links.m_ToSocket[l];

				const bool areSocketsValid = IsValid(graph, from) && IsValid(graph, to);

				if (areSocketsValid)
				{
					++topologicalOrder.m_InDegree[graph.m_Sockets.m_Node[to.m_Index].m_Index];
				}
			}
		);

		// ascending slot order: the pushes already form a valid min-heap
		core::ForEachLiveSlot
		(
			nodeSlots,
			[&](u32 nodeSlot)
			{
				if (topologicalOrder.m_InDegree[nodeSlot] == 0)
				{
					topologicalOrder.m_ReadyHeap.push_back(nodeSlot);
				}
			}
		);

		const std::greater<u32> minFirst{};

		while (!topologicalOrder.m_ReadyHeap.empty())
		{
			std::pop_heap(topologicalOrder.m_ReadyHeap.begin(), topologicalOrder.m_ReadyHeap.end(), minFirst);

			const u32 node = topologicalOrder.m_ReadyHeap.back();
			topologicalOrder.m_ReadyHeap.pop_back();
			topologicalOrder.m_Order.push_back(MakeHandle(graph.m_Nodes.m_Pool, node));
			ReleaseSuccessors(graph, node, minFirst);
		}

		topologicalOrder.m_Error =
			topologicalOrder.m_Order.size() == nodeSlots.m_Count
				? graph::Error::NONE
				: graph::Error::CYCLE;

		if (topologicalOrder.m_Error != graph::Error::NONE)
		{
			topologicalOrder.m_Order.clear();
		}

		topologicalOrder.m_BuiltVersion = graph.m_StructureVersion;
		++topologicalOrder.m_RebuildCount;
	}

	// The one place that creates a link row; AddLink (checked) and AddLinkUnchecked (loader path) both end here.
	// Direct writes: allocate the slot, fill the columns, thread it into the lists, record the command.
	graph::Error AddLinkRow(graph::Graph& graph, graph::SocketHandle from, graph::SocketHandle to, graph::LinkHandle* outLink)
	{
		const EditStep step(graph, "Add link");
		const graph::LinkHandle link = AllocateHandleWithGrowth(graph.m_Links.m_Pool);

		if (core::IsNullHandle(link))
		{
			return graph::Error::OUT_OF_MEMORY;
		}

		ResizeLinkColumns(graph.m_Links);
		graph.m_Links.m_FromSocket[link.m_Index] = from;
		graph.m_Links.m_ToSocket[link.m_Index] = to;
		AddLinkToSocketLists(graph, link.m_Index);

		if (graph.m_ShouldRecordHistory)
		{
			const graph::LinkRecord record =
			{
				.m_Link = link,
				.m_FromSocket = from,
				.m_ToSocket = to,
			};

			RecordGraphChange(graph, graph::GraphOp::ADD_LINK, link, "link", {}, BytesOf(record));
		}

		++graph.m_StructureVersion;

		if (outLink)
		{
			*outLink = link;
		}

		return graph::Error::NONE;
	}

	// Shared by SetNodeType and SetNodeParameter: records before and after as two node records (SET_NODE_DATA) and bumps only
	// m_DataVersion, because the topology did not change and the topological-order cache stays valid.
	graph::Error SetNodeData(graph::Graph& graph, graph::NodeHandle node, u32 nodeType, f32 param)
	{
		if (!IsValid(graph, node))
		{
			return graph::Error::STALE_HANDLE;
		}

		// An unchanged write is no edit: no undo step, the redo stack stays. The parameter is compared bit by bit,
		// so the same NaN again changes nothing and minus zero over zero does.
		const bool isUnchanged = graph.m_Nodes.m_Type[node.m_Index] == nodeType &&
			std::bit_cast<u32>(graph.m_Nodes.m_Parameter[node.m_Index]) == std::bit_cast<u32>(param);

		if (isUnchanged)
		{
			return graph::Error::NONE;
		}

		const EditStep step(graph, "Set node data");

		if (graph.m_ShouldRecordHistory)
		{
			const graph::NodeRecord before =
			{
				.m_Node = node,
				.m_Type = graph.m_Nodes.m_Type[node.m_Index],
				.m_Parameter = graph.m_Nodes.m_Parameter[node.m_Index],
			};

			const graph::NodeRecord after =
			{
				.m_Node = node,
				.m_Type = nodeType,
				.m_Parameter = param,
			};

			RecordGraphChange(graph, graph::GraphOp::SET_NODE_DATA, node, "node", BytesOf(before), BytesOf(after));
		}

		graph.m_Nodes.m_Type[node.m_Index] = nodeType;
		graph.m_Nodes.m_Parameter[node.m_Index] = param;
		++graph.m_DataVersion;

		return graph::Error::NONE;
	}

	// True when every socket type is one the graph's type rules know.
	bool AreSocketTypesValid(const graph::Graph& graph, std::span<const graph::SocketTypeID> types)
	{
		for (graph::SocketTypeID type : types)
		{
			if (!IsTypeValid(graph, type))
			{
				return false;
			}
		}

		return true;
	}

	// Allocates and writes one direction's sockets of a new node, in creation order. `tailSocket` is the node's last
	// socket (keeps the appends O(1)) and moves on; the records are appended to `payload` while history is recorded.
	void AddSocketsOfDirection
	(
		graph::Graph& graph,
		graph::NodeHandle node,
		graph::Direction direction,
		std::span<const graph::SocketTypeID> types,
		u32& tailSocket,
		std::vector<u8>& payload
	)
	{
		for (size_t position = 0; position < types.size(); ++position)
		{
			const graph::SocketRecord record =
			{
				.m_Socket = core::AllocateHandle(graph.m_Sockets.m_Pool),
				.m_Node = node,
				.m_Type = types[position],
				.m_Direction = direction,
				.m_Position = static_cast<u16>(position),
			};

			WriteSocket(graph, record, tailSocket);
			tailSocket = record.m_Socket.m_Index;

			if (graph.m_ShouldRecordHistory)
			{
				AppendRecord(payload, record);
			}
		}
	}
} // namespace

namespace
{
	graph::Error ToGraphError(undo::UndoError error)
	{
		switch (error)
		{
			case undo::UndoError::NONE: return graph::Error::NONE;
			case undo::UndoError::NOTHING_TO_UNDO: return graph::Error::NOTHING_TO_UNDO;
			case undo::UndoError::NOTHING_TO_REDO: return graph::Error::NOTHING_TO_REDO;
			default: return graph::Error::INVALID_ARGUMENT;
		}
	}

	// True when a link runs from an output socket to an input socket. Both handles must be valid.
	[[nodiscard]] bool IsLinkDirectionValid(const graph::Graph& graph, graph::SocketHandle from, graph::SocketHandle to)
	{
		const bool isFromOutput = graph.m_Sockets.m_Direction[from.m_Index] == graph::Direction::OUTPUT;
		const bool isToInput = graph.m_Sockets.m_Direction[to.m_Index] == graph::Direction::INPUT;

		return isFromOutput && isToInput;
	}

	// True when the type rules let the type of `from` feed the type of `to`. Both handles must be valid.
	[[nodiscard]] bool AreLinkTypesConnectable(const graph::Graph& graph, graph::SocketHandle from, graph::SocketHandle to)
	{
		const graph::SocketTypeID fromType = graph.m_Sockets.m_Type[from.m_Index];
		const graph::SocketTypeID toType = graph.m_Sockets.m_Type[to.m_Index];

		return graph::CanConnectTypes(graph.m_TypeRules, fromType, toType);
	}
} // namespace

namespace
{
	// Raises the level of the node a link points at to at least `minimumLevel`, when the link target is valid.
	void RaiseLinkTargetLevel(const graph::Graph& graph, u32 link, u32 minimumLevel, std::vector<u32>& level)
	{
		const graph::SocketHandle to = graph.m_Links.m_ToSocket[link];

		if (!IsValid(graph, to))
		{
			return;
		}

		u32& targetLevel = level[graph.m_Sockets.m_Node[to.m_Index].m_Index];
		targetLevel = std::max(targetLevel, minimumLevel);
	}

	// Raises the level of every valid successor of the node in `slot` to at least level[slot] + 1.
	void PushLevelsForward(const graph::Graph& graph, u32 slot, std::vector<u32>& level)
	{
		for (u32 s = graph.m_Nodes.m_FirstSocket[slot]; s != graph::INVALID_SLOT_INDEX; s = graph.m_Sockets.m_NextSocket[s])
		{
			for (u32 l = graph.m_Sockets.m_FirstFromLink[s]; l != graph::INVALID_SLOT_INDEX;
				 l = graph.m_Links.m_NextFromLink[l])
			{
				RaiseLinkTargetLevel(graph, l, level[slot] + 1, level);
			}
		}
	}

	// The slot of the first live node left with a positive in-degree after Kahn's algorithm, or SLOT_INDEX_NONE.
	// Such a node sits on (or downstream of) a cycle.
	u32 FindFirstCycleNodeSlot(const graph::Graph& graph)
	{
		const core::SlotTable& nodeSlots = graph.m_Nodes.m_Pool.m_Slots;

		for (u32 n = core::NextLiveSlot(nodeSlots, 0); n != core::SLOT_INDEX_NONE; n = core::NextLiveSlot(nodeSlots, n + 1))
		{
			if (graph.m_TopologicalOrderCache.m_InDegree[n] > 0)
			{
				return n;
			}
		}

		return core::SLOT_INDEX_NONE;
	}
} // namespace

namespace graph
{
	// ---- Life time -----------------------------------------------------------------------------------------------------

	// Allocates the three pools and sizes the columns. DestroyGraph must be called (the pools own raw memory).
	graph::Graph CreateGraph(const GraphDesc& desc)
	{
		graph::Graph graph;
		graph.m_Nodes.m_Pool = core::CreateHandlePool<NodeTag>(desc.m_NodeCapacity, desc.m_Allocator);

		graph.m_Sockets.m_Pool = core::CreateHandlePool<SocketTag>(desc.m_SocketCapacity, desc.m_Allocator);

		graph.m_Links.m_Pool = core::CreateHandlePool<LinkTag>(desc.m_LinkCapacity, desc.m_Allocator);

		ResizeNodeColumns(graph.m_Nodes);
		ResizeSocketColumns(graph.m_Sockets);
		ResizeLinkColumns(graph.m_Links);
		graph.m_TypeRules = desc.m_TypeRules;
		graph.m_ShouldRecordHistory = desc.m_ShouldRecordHistory;

		return graph;
	}

	void DestroyGraph(graph::Graph& graph)
	{
		core::DestroyHandlePool(graph.m_Nodes.m_Pool);
		core::DestroyHandlePool(graph.m_Sockets.m_Pool);
		core::DestroyHandlePool(graph.m_Links.m_Pool);
		graph = graph::Graph{};
	}

	void SetTypeRules(graph::Graph& graph, const TypeRules& rules)
	{
		graph.m_TypeRules = rules;
	}

	// ---- Edits ---------------------------------------------------------------------------------------------------------

	static bool ReserveNodeAndSockets(graph::Graph& graph, u32 socketCount)
	{
		const bool isNodeReserved = ReserveFreeSlots(graph.m_Nodes.m_Pool, 1);

		if (!isNodeReserved)
		{
			return false;
		}

		const bool areSocketsReserved = ReserveFreeSlots(graph.m_Sockets.m_Pool, socketCount);

		return areSocketsReserved;
	}

	// Atomic: all argument checks and ReserveFreeSlots run BEFORE anything is changed, so the node and its sockets
	// either all exist afterwards or nothing changed (out of memory cannot stop half-way). One ADD_NODE command holds the
	// node row and all socket rows.
	graph::Error AddNode(graph::Graph& graph, const NodeDesc& desc, graph::NodeHandle* outNode)
	{
		constexpr size_t MAX_SOCKETS_PER_DIRECTION = 0xffff; // SocketRecord::m_Position is u16

		const size_t inputCount = desc.m_InputTypes.size();
		const size_t outputCount = desc.m_OutputTypes.size();

		if (inputCount > MAX_SOCKETS_PER_DIRECTION || outputCount > MAX_SOCKETS_PER_DIRECTION)
		{
			return graph::Error::INVALID_ARGUMENT;
		}

		const bool areInputTypesValid = AreSocketTypesValid(graph, desc.m_InputTypes);

		if (!areInputTypesValid)
		{
			return graph::Error::INVALID_ARGUMENT;
		}

		const bool areOutputTypesValid = AreSocketTypesValid(graph, desc.m_OutputTypes);

		if (!areOutputTypesValid)
		{
			return graph::Error::INVALID_ARGUMENT;
		}

		const u32 socketCount = static_cast<u32>(inputCount + outputCount);

		if (!ReserveNodeAndSockets(graph, socketCount))
		{
			return graph::Error::OUT_OF_MEMORY;
		}

		ResizeNodeColumns(graph.m_Nodes);
		ResizeSocketColumns(graph.m_Sockets);
		const EditStep step(graph, "Add node");

		const graph::NodeHandle node = core::AllocateHandle(graph.m_Nodes.m_Pool);
		graph.m_Nodes.m_Type[node.m_Index] = desc.m_Type;
		graph.m_Nodes.m_Parameter[node.m_Index] = desc.m_Parameter;
		graph.m_Nodes.m_FirstSocket[node.m_Index] = graph::INVALID_SLOT_INDEX;
		// NodeRecord, then the SocketRecords (GraphOp::ADD_NODE)
		std::vector<u8>& payload = graph.m_NodePayloadScratch;
		payload.clear();

		if (graph.m_ShouldRecordHistory)
		{
			const graph::NodeRecord record =
			{
				.m_Node = node,
				.m_Type = desc.m_Type,
				.m_Parameter = desc.m_Parameter,
			};

			AppendRecord(payload, record);
		}

		u32 tailSocket = graph::INVALID_SLOT_INDEX; // the new node's last socket: keeps the appends O(1)
		AddSocketsOfDirection(graph, node, graph::Direction::INPUT, desc.m_InputTypes, tailSocket, payload);
		AddSocketsOfDirection(graph, node, graph::Direction::OUTPUT, desc.m_OutputTypes, tailSocket, payload);

		if (graph.m_ShouldRecordHistory)
		{
			RecordGraphChange(graph, graph::GraphOp::ADD_NODE, node, "node", {}, payload);
		}

		++graph.m_StructureVersion;

		if (outNode)
		{
			*outNode = node;
		}

		return graph::Error::NONE;
	}

	graph::Error AddSocket
	(
		graph::Graph& graph,
		graph::NodeHandle node,
		graph::Direction direction,
		graph::SocketTypeID type,
		graph::SocketHandle* outSocket
	)
	{
		if (!IsValid(graph, node))
		{
			return graph::Error::STALE_HANDLE;
		}

		if (!IsTypeValid(graph, type))
		{
			return graph::Error::INVALID_ARGUMENT;
		}

		u32 slot = 0;

		for (u32 s = graph.m_Nodes.m_FirstSocket[node.m_Index]; s != graph::INVALID_SLOT_INDEX;
			 s = graph.m_Sockets.m_NextSocket[s])
		{
			slot += graph.m_Sockets.m_Direction[s] == direction ? 1 : 0;
		}

		if (slot > 0xffff)
		{
			return graph::Error::INVALID_ARGUMENT;
		}

		const bool isSocketReserved = ReserveFreeSlots(graph.m_Sockets.m_Pool, 1);

		if (!isSocketReserved)
		{
			return graph::Error::OUT_OF_MEMORY;
		}

		ResizeSocketColumns(graph.m_Sockets);
		const EditStep step(graph, "Add socket");
		const graph::SocketRecord record =
		{
			.m_Socket = core::AllocateHandle(graph.m_Sockets.m_Pool),
			.m_Node = node,
			.m_Type = type,
			.m_Direction = direction,
			.m_Position = static_cast<u16>(slot),
		};

		WriteSocket(graph, record);

		if (graph.m_ShouldRecordHistory)
		{
			RecordGraphChange(graph, graph::GraphOp::ADD_SOCKET, record.m_Socket, "socket", {}, BytesOf(record));
		}

		++graph.m_StructureVersion;

		if (outSocket)
		{
			*outSocket = record.m_Socket;
		}

		return graph::Error::NONE;
	}

	// Removing a node also removes every link on its sockets. With history the command stores the node row, its sockets
	// and the links it took with it (REMOVE_NODE), and every row is only retired; without history the slots are released
	// at once. Benchmark "delete" times this function.
	graph::Error RemoveNode(graph::Graph& graph, graph::NodeHandle node)
	{
		PROFILE_ZONE("graph::RemoveNode");

		if (!IsValid(graph, node))
		{
			return graph::Error::STALE_HANDLE;
		}

		const EditStep step(graph, "Remove node");
		const bool shouldRecord = graph.m_ShouldRecordHistory;
		// The node row and its sockets are read before anything is retired; the links go first as their own REMOVE_LINK
		// changes (RemoveNodeRows), then the node, so undo revives the node before its links.
		std::vector<u8>& payload = graph.m_NodePayloadScratch;
		payload.clear();

		if (shouldRecord)
		{
			const graph::NodeRecord record =
			{
				.m_Node = node,
				.m_Type = graph.m_Nodes.m_Type[node.m_Index],
				.m_Parameter = graph.m_Nodes.m_Parameter[node.m_Index],
			};

			AppendRecord(payload, record);

			for (u32 s = graph.m_Nodes.m_FirstSocket[node.m_Index]; s != graph::INVALID_SLOT_INDEX;
				 s = graph.m_Sockets.m_NextSocket[s])
			{
				const graph::SocketRecord socket =
				{
					.m_Socket = MakeHandle(graph.m_Sockets.m_Pool, s),
					.m_Node = node,
					.m_Type = graph.m_Sockets.m_Type[s],
					.m_Direction = graph.m_Sockets.m_Direction[s],
					.m_Position = graph.m_Sockets.m_Position[s],
				};

				AppendRecord(payload, socket);
			}
		}

		RemoveNodeRows(graph, node, shouldRecord);

		if (shouldRecord)
		{
			RecordGraphChange(graph, graph::GraphOp::REMOVE_NODE, node, "node", payload, {});
		}

		if (!shouldRecord)
		{
			for (u32 s = graph.m_Nodes.m_FirstSocket[node.m_Index]; s != graph::INVALID_SLOT_INDEX;
				 s = graph.m_Sockets.m_NextSocket[s])
			{
				FreeRetiredHandle(graph.m_Sockets.m_Pool, MakeHandle(graph.m_Sockets.m_Pool, s));
			}

			FreeRetiredHandle(graph.m_Nodes.m_Pool, node);
		}

		++graph.m_StructureVersion;

		return graph::Error::NONE;
	}

	graph::Error SetNodeType(graph::Graph& graph, graph::NodeHandle node, u32 nodeType)
	{
		const bool isNodeValid = IsValid(graph, node);

		if (!isNodeValid)
		{
			return graph::Error::STALE_HANDLE;
		}

		const graph::Error error = SetNodeData(graph, node, nodeType, graph.m_Nodes.m_Parameter[node.m_Index]);

		return error;
	}

	graph::Error SetNodeParameter(graph::Graph& graph, graph::NodeHandle node, f32 param)
	{
		const bool isNodeValid = IsValid(graph, node);

		if (!isNodeValid)
		{
			return graph::Error::STALE_HANDLE;
		}

		const graph::Error error = SetNodeData(graph, node, graph.m_Nodes.m_Type[node.m_Index], param);

		return error;
	}

	// The checks run in the order the header promises, cheapest first, the cycle walk last. Nothing is modified (the cycle
	// check only touches scratch stamps), so a rejected link leaves the graph and its versions untouched.
	graph::Error CanLink(graph::Graph& graph, graph::SocketHandle from, graph::SocketHandle to)
	{
		const bool areSocketsValid = IsValid(graph, from) && IsValid(graph, to);

		if (!areSocketsValid)
		{
			return graph::Error::STALE_HANDLE;
		}

		if (graph.m_Sockets.m_Direction[from.m_Index] != graph::Direction::OUTPUT ||
			graph.m_Sockets.m_Direction[to.m_Index] != graph::Direction::INPUT)
		{
			return graph::Error::DIRECTION_MISMATCH;
		}

		if (!CanConnectTypes(graph.m_TypeRules, graph.m_Sockets.m_Type[from.m_Index], graph.m_Sockets.m_Type[to.m_Index]))
		{
			return graph::Error::TYPE_MISMATCH;
		}

		const u32 firstInputLink = graph.m_Sockets.m_FirstToLink[to.m_Index];

		if (graph.m_TypeRules.m_UsesOneLinkPerInput && firstInputLink != graph::INVALID_SLOT_INDEX)
		{
			return graph::Error::INPUT_OCCUPIED;
		}

		for (u32 l = firstInputLink; l != graph::INVALID_SLOT_INDEX; l = graph.m_Links.m_NextToLink[l])
		{
			if (graph.m_Links.m_FromSocket[l] == from)
			{
				return graph::Error::LINK_EXISTS;
			}
		}

		// from-node -> to-node closes a cycle exactly when from-node is already reachable downstream of to-node.
		const u32 fromNode = graph.m_Sockets.m_Node[from.m_Index].m_Index;
		const u32 toNode = graph.m_Sockets.m_Node[to.m_Index].m_Index;

		if (fromNode == toNode)
		{
			return graph::Error::CYCLE;
		}

		const bool isFromReachable = CanReach(graph, toNode, fromNode);

		if (isFromReachable)
		{
			return graph::Error::CYCLE;
		}

		return graph::Error::NONE;
	}

	// The normal path: CanLink, then AddLinkRow.
	graph::Error AddLink(graph::Graph& graph, graph::SocketHandle from, graph::SocketHandle to, graph::LinkHandle* outLink)
	{
		const graph::Error error = CanLink(graph, from, to);

		return error == graph::Error::NONE ? AddLinkRow(graph, from, to, outLink) : error;
	}

	// For loaders: skips every check (a file may hold a cycle or a dangling end); call Validate afterwards.
	graph::Error AddLinkUnchecked
	(
		graph::Graph& graph,
		graph::SocketHandle from,
		graph::SocketHandle to,
		graph::LinkHandle* outLink
	)
	{
		return AddLinkRow(graph, from, to, outLink);
	}

	graph::Error RemoveLink(graph::Graph& graph, graph::LinkHandle link)
	{
		if (!IsValid(graph, link))
		{
			return graph::Error::STALE_HANDLE;
		}

		const EditStep step(graph, "Remove link");

		if (graph.m_ShouldRecordHistory)
		{
			const graph::LinkRecord record =
			{
				.m_Link = link,
				.m_FromSocket = graph.m_Links.m_FromSocket[link.m_Index],
				.m_ToSocket = graph.m_Links.m_ToSocket[link.m_Index],
			};

			RecordGraphChange(graph, graph::GraphOp::REMOVE_LINK, link, "link", BytesOf(record), {});
		}

		RetireLink(graph, link);

		if (!graph.m_ShouldRecordHistory)
		{
			FreeRetiredHandle(graph.m_Links.m_Pool, link);
		}

		++graph.m_StructureVersion;

		return graph::Error::NONE;
	}

	// ---- History -------------------------------------------------------------------------------------------------------

	const char* const GRAPH_OP_NAMES[] =
	{
		"ADD_NODE",
		"REMOVE_NODE",
		"ADD_SOCKET",
		"ADD_LINK",
		"REMOVE_LINK",
		"SET_NODE_DATA",
	};

	const undo::ChangeDomain GRAPH_CHANGES =
	{
		.m_Name = "graph",
		.m_OpNames = GRAPH_OP_NAMES,
		.m_OpCount = static_cast<u32>(graph::GraphOp::COUNT),
		.m_Apply = &ApplyGraphChange,
		.m_Release = &ReleaseGraphChange,
		.m_Validate = &IsPayloadValid,
	};

	graph::Error Undo(graph::Graph& graph)
	{
		const undo::DomainBinding bindings[] =
		{
			{ .m_Domain = &graph::GRAPH_CHANGES, .m_Context = &graph },
		};

		return ToGraphError(undo::Undo(graph.m_History, bindings));
	}

	graph::Error Redo(graph::Graph& graph)
	{
		const undo::DomainBinding bindings[] =
		{
			{ .m_Domain = &graph::GRAPH_CHANGES, .m_Context = &graph },
		};

		return ToGraphError(undo::Redo(graph.m_History, bindings));
	}

	bool CanUndo(const graph::Graph& graph)
	{
		return undo::CanUndo(graph.m_History);
	}

	bool CanRedo(const graph::Graph& graph)
	{
		return undo::CanRedo(graph.m_History);
	}

	// Forgets the history and releases every row it kept retired (removed rows, and rows of undone adds on any branch);
	// their old handles stay stale forever (the generation was bumped).
	void ClearHistory(graph::Graph& graph)
	{
		const undo::DomainBinding bindings[] =
		{
			{ .m_Domain = &graph::GRAPH_CHANGES, .m_Context = &graph },
		};

		undo::ClearHistory(graph.m_History, bindings);
	}

	void BeginCommandGroup(graph::Graph& graph, const char* label)
	{
		undo::BeginStep(graph.m_History, label);
	}

	graph::Error EndCommandGroup(graph::Graph& graph)
	{
		if (undo::EndStep(graph.m_History) != undo::UndoError::NONE)
		{
			return graph::Error::INVALID_ARGUMENT;
		}

		PruneGraphHistory(graph);

		return graph::Error::NONE;
	}

	graph::Error CancelCommandGroup(graph::Graph& graph)
	{
		const undo::DomainBinding bindings[] =
		{
			{ .m_Domain = &graph::GRAPH_CHANGES, .m_Context = &graph },
		};

		if (undo::CancelStep(graph.m_History, bindings) != undo::UndoError::NONE)
		{
			// An open step would refuse every later undo and redo, so each level of it is ended, changes and all.
			while (undo::IsStepOpen(graph.m_History))
			{
				EndCommandGroup(graph);
			}

			return graph::Error::INVALID_ARGUMENT;
		}

		// A graph without history recorded nothing, so the group's edits are still in the tables.
		return graph.m_ShouldRecordHistory ? graph::Error::NONE : graph::Error::NO_HISTORY;
	}

	// ---- Queries -------------------------------------------------------------------------------------------------------

	bool IsValid(const graph::Graph& graph, graph::NodeHandle node)
	{
		return core::IsHandleValid(graph.m_Nodes.m_Pool, node);
	}

	bool IsValid(const graph::Graph& graph, graph::SocketHandle socket)
	{
		return core::IsHandleValid(graph.m_Sockets.m_Pool, socket);
	}

	bool IsValid(const graph::Graph& graph, graph::LinkHandle link)
	{
		return core::IsHandleValid(graph.m_Links.m_Pool, link);
	}

	u32 NodeCount(const graph::Graph& graph)
	{
		return graph.m_Nodes.m_Pool.m_Slots.m_Count;
	}

	u32 SocketCount(const graph::Graph& graph)
	{
		return graph.m_Sockets.m_Pool.m_Slots.m_Count;
	}

	u32 LinkCount(const graph::Graph& graph)
	{
		return graph.m_Links.m_Pool.m_Slots.m_Count;
	}

	graph::Error FindNodeRecord(const graph::Graph& graph, graph::NodeHandle node, graph::NodeRecord* out)
	{
		if (!IsValid(graph, node))
		{
			return graph::Error::STALE_HANDLE;
		}

		*out =
		{
			.m_Node = node,
			.m_Type = graph.m_Nodes.m_Type[node.m_Index],
			.m_Parameter = graph.m_Nodes.m_Parameter[node.m_Index],
		};

		return graph::Error::NONE;
	}

	graph::Error FindSocketRecord(const graph::Graph& graph, graph::SocketHandle socket, graph::SocketRecord* out)
	{
		if (!IsValid(graph, socket))
		{
			return graph::Error::STALE_HANDLE;
		}

		const u32 socketSlot = socket.m_Index;
		*out =
		{
			.m_Socket = socket,
			.m_Node = graph.m_Sockets.m_Node[socketSlot],
			.m_Type = graph.m_Sockets.m_Type[socketSlot],
			.m_Direction = graph.m_Sockets.m_Direction[socketSlot],
			.m_Position = graph.m_Sockets.m_Position[socketSlot],
		};

		return graph::Error::NONE;
	}

	graph::Error FindLinkRecord(const graph::Graph& graph, graph::LinkHandle link, graph::LinkRecord* out)
	{
		if (!IsValid(graph, link))
		{
			return graph::Error::STALE_HANDLE;
		}

		*out =
		{
			.m_Link = link,
			.m_FromSocket = graph.m_Links.m_FromSocket[link.m_Index],
			.m_ToSocket = graph.m_Links.m_ToSocket[link.m_Index],
		};

		return graph::Error::NONE;
	}

	graph::SocketHandle FindSocket(const graph::Graph& graph, graph::NodeHandle node, graph::Direction direction, u32 slot)
	{
		if (!IsValid(graph, node))
		{
			return graph::SocketHandle{};
		}

		for (u32 s = graph.m_Nodes.m_FirstSocket[node.m_Index]; s != graph::INVALID_SLOT_INDEX;
			 s = graph.m_Sockets.m_NextSocket[s])
		{
			if (graph.m_Sockets.m_Direction[s] == direction &&
				graph.m_Sockets.m_Position[s] == slot)
			{
				return MakeHandle(graph.m_Sockets.m_Pool, s);
			}
		}

		return graph::SocketHandle{};
	}

	// The List* functions visit the live slots in the pool's bitset (removed rows are skipped), so they return handles in
	// ascending slot order.
	void ListNodes(const graph::Graph& graph, std::vector<graph::NodeHandle>& out)
	{
		out.clear();

		core::ForEachLiveSlot
		(
			graph.m_Nodes.m_Pool.m_Slots,
			[&](u32 n)
			{
				out.push_back(MakeHandle(graph.m_Nodes.m_Pool, n));
			}
		);
	}

	void ListSockets(const graph::Graph& graph, std::vector<graph::SocketHandle>& out)
	{
		out.clear();

		core::ForEachLiveSlot
		(
			graph.m_Sockets.m_Pool.m_Slots,
			[&](u32 s)
			{
				out.push_back(MakeHandle(graph.m_Sockets.m_Pool, s));
			}
		);
	}

	void ListLinks(const graph::Graph& graph, std::vector<graph::LinkHandle>& out)
	{
		out.clear();

		core::ForEachLiveSlot
		(
			graph.m_Links.m_Pool.m_Slots,
			[&](u32 l)
			{
				out.push_back(MakeHandle(graph.m_Links.m_Pool, l));
			}
		);
	}

	bool ListLinks(const graph::Graph& graph, core::Array<graph::LinkHandle>& out)
	{
		const graph::LinkTable& links = graph.m_Links;
		const core::SlotTable& linkSlots = links.m_Pool.m_Slots;
		core::Clear(out);

		if (!core::Reserve(out, linkSlots.m_Count))
		{
			return false;
		}

		core::ForEachLiveSlot
		(
			linkSlots,
			[&](u32 l)
			{
				core::PushReserved(out, MakeHandle(graph.m_Links.m_Pool, l));
			}
		);

		return true;
	}

	u64 StructureVersion(const graph::Graph& graph)
	{
		return graph.m_StructureVersion;
	}

	u64 DataVersion(const graph::Graph& graph)
	{
		return graph.m_DataVersion;
	}

	u32 TopologicalOrderRebuildCount(const graph::Graph& graph)
	{
		return graph.m_TopologicalOrderCache.m_RebuildCount;
	}

	// The cache check is one integer compare. The returned span points into the cache and is valid until the next
	// structural edit. A cached call (no structural change) costs nothing measurable.
	graph::Error TopologicalOrder(graph::Graph& graph, std::span<const graph::NodeHandle>* out)
	{
		if (graph.m_TopologicalOrderCache.m_BuiltVersion != graph.m_StructureVersion)
		{
			RebuildTopologicalOrder(graph);
		}

		*out = graph.m_TopologicalOrderCache.m_Order;

		return graph.m_TopologicalOrderCache.m_Error;
	}

	u32 LevelCount(const NodeLevels& levels)
	{
		return levels.m_LevelStart.empty() ? 0 : static_cast<u32>(levels.m_LevelStart.size() - 1);
	}

	// level(node) = 1 + the largest level of a node it takes input from. The topological order visits every node after all its
	// predecessors, so one pass pushing levels forward along the outgoing links is enough. The nodes are then bucketed by level
	// in ascending slot order, which makes the result depend only on which nodes and links exist.
	graph::Error TopologicalLevels(graph::Graph& graph, NodeLevels* out)
	{
		PROFILE_ZONE("graph::TopologicalLevels");
		out->m_Nodes.clear();
		out->m_LevelStart.clear();
		std::span<const graph::NodeHandle> order;
		const graph::Error error = TopologicalOrder(graph, &order);

		const bool isOrderEmpty = order.empty();

		if (error != graph::Error::NONE || isOrderEmpty)
		{
			return error;
		}

		const core::SlotTable& nodeSlots = graph.m_Nodes.m_Pool.m_Slots;
		const u32 nodeSlotCount = nodeSlots.m_Capacity;
		std::vector<u32> level(nodeSlotCount, 0);
		u32 maxLevel = 0;

		for (const graph::NodeHandle node : order)
		{
			const u32 slot = node.m_Index;
			maxLevel = std::max(maxLevel, level[slot]);
			PushLevelsForward(graph, slot, level);
		}

		out->m_LevelStart.assign(maxLevel + 2, 0);

		for (const graph::NodeHandle node : order)
		{
			++out->m_LevelStart[level[node.m_Index] + 1];
		}

		for (u32 k = 0; k <= maxLevel; ++k)
		{
			out->m_LevelStart[k + 1] += out->m_LevelStart[k];
		}

		out->m_Nodes.resize(order.size());
		std::vector<u32> cursor(out->m_LevelStart.begin(), out->m_LevelStart.end() - 1);

		core::ForEachLiveSlot
		(
			nodeSlots,
			[&](u32 slot)
			{
				out->m_Nodes[cursor[level[slot]]++] = MakeHandle(graph.m_Nodes.m_Pool, slot);
			}
		);

		return graph::Error::NONE;
	}

	// Full consistency check. It scans the link table once (dangling, direction, type), the socket table for occupied inputs,
	// and runs TopologicalOrder for cycles. Returns the TOTAL number of issues even when `capacity` is smaller.
	// The benchmark "validate" times it after one isolated node was added, so that time includes the topological-order rebuild.
	u32 Validate(graph::Graph& graph, ValidationIssue* out, u32 capacity)
	{
		PROFILE_ZONE("graph::Validate");
		u32 issueCount = 0;
		const auto report = [&](graph::Error error, graph::LinkHandle link, graph::NodeHandle node)
		{
			if (out && issueCount < capacity)
			{
				out[issueCount] =
				{
					.m_Error = error,
					.m_Link = link,
					.m_Node = node,
				};
			}

			++issueCount;
		};

		core::ForEachLiveSlot
		(
			graph.m_Links.m_Pool.m_Slots,
			[&](u32 l)
			{
				const graph::LinkHandle link = MakeHandle(graph.m_Links.m_Pool, l);
				const graph::SocketHandle from = graph.m_Links.m_FromSocket[l];
				const graph::SocketHandle to = graph.m_Links.m_ToSocket[l];

				const bool areSocketsValid = IsValid(graph, from) && IsValid(graph, to);

				if (!areSocketsValid)
				{
					report(graph::Error::DANGLING_LINK, link, graph::NodeHandle{});
				}
				else if (!IsLinkDirectionValid(graph, from, to))
				{
					report(graph::Error::DIRECTION_MISMATCH, link, graph::NodeHandle{});
				}
				else if (!AreLinkTypesConnectable(graph, from, to))
				{
					report(graph::Error::TYPE_MISMATCH, link, graph::NodeHandle{});
				}
			}
		);

		if (graph.m_TypeRules.m_UsesOneLinkPerInput)
		{
			core::ForEachLiveSlot
			(
				graph.m_Sockets.m_Pool.m_Slots,
				[&](u32 s)
				{
					const u32 firstInputLink = graph.m_Sockets.m_FirstToLink[s];

					if (firstInputLink != graph::INVALID_SLOT_INDEX &&
						graph.m_Links.m_NextToLink[firstInputLink] != graph::INVALID_SLOT_INDEX)
					{
						report
						(
							graph::Error::INPUT_OCCUPIED,
							MakeHandle(graph.m_Links.m_Pool, firstInputLink),
							graph.m_Sockets.m_Node[s]
						);
					}
				}
			);
		}

		std::span<const graph::NodeHandle> order;

		if (TopologicalOrder(graph, &order) != graph::Error::CYCLE)
		{
			return issueCount;
		}

		// Kahn leaves a positive in-degree exactly on the nodes that sit on (or downstream of) a cycle.
		// only the first node on a cycle is reported
		const u32 cycleNode = FindFirstCycleNodeSlot(graph);

		if (cycleNode != core::SLOT_INDEX_NONE)
		{
			report(graph::Error::CYCLE, graph::LinkHandle{}, MakeHandle(graph.m_Nodes.m_Pool, cycleNode));
		}

		return issueCount;
	}
} // namespace graph
