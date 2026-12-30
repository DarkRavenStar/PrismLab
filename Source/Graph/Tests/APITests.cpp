// Source/Graph/Tests/APITests.cpp
// Graph API tests: plain functions over snapshots (vectors of records), no classes.
//
// What they pin:
//   - Handle validity and stale detection, type and one-link rules, cycle rejection, node removal taking its links.
//   - A topological order that is valid / cached / deterministic.
//   - Undo and redo restoring the exact state (same handles, same values), groups, redo clearing.
//   - Validate for each error kind, slot reuse without history, and table growth.

#include <algorithm>
#include <cstring>
#include <functional>
#include <iterator>
#include <limits>
#include <queue>
#include <vector>

#include "doctest/doctest.h"

#include "Graph/Graph.h"
#include "Graph/HandlePoolLifecycle.h"
#include "Undo/UndoFile.h"

namespace
{

	constexpr graph::SocketTypeID FLOAT = 0;
	constexpr graph::SocketTypeID VEC3 = 1;
	constexpr graph::SocketTypeID COLOR = 2;
	constexpr u32 TYPE_COUNT = 3;

	constexpr graph::SocketTypeID ONE_FLOAT[] = { FLOAT };
	constexpr graph::SocketTypeID TWO_FLOATS[] = { FLOAT, FLOAT };
	constexpr graph::SocketTypeID THREE_FLOATS[] = { FLOAT, FLOAT, FLOAT };

	graph::TypeRules MakeTypeRules(bool oneLinkPerInput = true)
	{
		graph::TypeRules rules = graph::MakeTypeRules(TYPE_COUNT, oneLinkPerInput);
		graph::AllowTypeConversion(rules, FLOAT, VEC3); // broadcast a scalar
		graph::AllowTypeConversion(rules, COLOR, VEC3);

		return rules;
	}

	graph::Graph MakeGraph(bool oneLinkPerInput = true, bool recordHistory = true, u32 capacity = 8)
	{
		graph::GraphDesc desc;
		desc.m_NodeCapacity = capacity;
		desc.m_SocketCapacity = capacity;
		desc.m_LinkCapacity = capacity;
		desc.m_TypeRules = MakeTypeRules(oneLinkPerInput);
		desc.m_ShouldRecordHistory = recordHistory;

		return graph::CreateGraph(desc);
	}

	// Frees the graph at the end of the test, also when a REQUIRE stops it early (the pools own raw memory, so a failed
	// test would leak it and add leak noise to the failure). DestroyGraph on an already destroyed graph does nothing.
	struct GraphGuard
	{
		explicit GraphGuard(graph::Graph& target)
			: m_Graph(target) {}

		~GraphGuard()
		{
			graph::DestroyGraph(m_Graph);
		}

		GraphGuard(const GraphGuard&) = delete;
		GraphGuard& operator=(const GraphGuard&) = delete;

		graph::Graph& m_Graph;
	};

	// A "math" node: two float inputs, one float output.
	graph::NodeHandle AddMath(graph::Graph& g, u32 nodeType = 1, f32 param = 0.0f)
	{
		graph::NodeHandle node;
		const graph::NodeDesc desc =
		{
			.m_Type = nodeType,
			.m_Parameter = param,
			.m_InputTypes = TWO_FLOATS,
			.m_OutputTypes = ONE_FLOAT,
		};

		return graph::AddNode(g, desc, &node) == graph::Error::NONE ? node : graph::NodeHandle{};
	}

	graph::SocketHandle Out(const graph::Graph& g, graph::NodeHandle node, u32 slot = 0)
	{
		return graph::FindSocket(g, node, graph::Direction::OUTPUT, slot);
	}

	graph::SocketHandle In(const graph::Graph& g, graph::NodeHandle node, u32 slot = 0)
	{
		return graph::FindSocket(g, node, graph::Direction::INPUT, slot);
	}

	graph::Error Link
	(
		graph::Graph& g,
		graph::NodeHandle from,
		graph::NodeHandle to,
		u32 inputSlot = 0,
		graph::LinkHandle* out = nullptr
	)
	{
		return graph::AddLink(g, Out(g, from), In(g, to, inputSlot), out);
	}

	// Snapshot / Take / Same compare two graph states through the public API only.
	// Full observable state: every live row with its handle and column values, in ascending index order.
	struct Snapshot
	{
		std::vector<graph::NodeRecord> nodes;
		std::vector<graph::SocketRecord> sockets;
		std::vector<graph::LinkRecord> links;
	};

	Snapshot Take(const graph::Graph& g)
	{
		Snapshot snapshot;
		std::vector<graph::NodeHandle> nodes;
		std::vector<graph::SocketHandle> sockets;
		std::vector<graph::LinkHandle> links;
		graph::ListNodes(g, nodes);
		graph::ListSockets(g, sockets);
		graph::ListLinks(g, links);

		for (graph::NodeHandle node : nodes)
		{
			graph::FindNodeRecord(g, node, &snapshot.nodes.emplace_back());
		}

		for (graph::SocketHandle socket : sockets)
		{
			graph::FindSocketRecord(g, socket, &snapshot.sockets.emplace_back());
		}

		for (graph::LinkHandle link : links)
		{
			graph::FindLinkRecord(g, link, &snapshot.links.emplace_back());
		}

		return snapshot;
	}

	bool Same(const Snapshot& a, const Snapshot& b)
	{
		if (a.nodes.size() != b.nodes.size() || a.sockets.size() != b.sockets.size() || a.links.size() != b.links.size())
		{
			return false;
		}

		for (size_t i = 0; i < a.nodes.size(); ++i)
		{
			const graph::NodeRecord& x = a.nodes[i];
			const graph::NodeRecord& y = b.nodes[i];

			if (x.m_Node != y.m_Node || x.m_Type != y.m_Type || x.m_Parameter != y.m_Parameter)
			{
				return false;
			}
		}

		for (size_t i = 0; i < a.sockets.size(); ++i)
		{
			const graph::SocketRecord& x = a.sockets[i];
			const graph::SocketRecord& y = b.sockets[i];

			if (x.m_Socket != y.m_Socket ||
				x.m_Node != y.m_Node ||
				x.m_Type != y.m_Type ||
				x.m_Direction != y.m_Direction ||
				x.m_Position != y.m_Position)
			{
				return false;
			}
		}

		for (size_t i = 0; i < a.links.size(); ++i)
		{
			const graph::LinkRecord& x = a.links[i];
			const graph::LinkRecord& y = b.links[i];

			if (x.m_Link != y.m_Link || x.m_FromSocket != y.m_FromSocket || x.m_ToSocket != y.m_ToSocket)
			{
				return false;
			}
		}

		return true;
	}

	// Every link goes from an earlier to a later node in `order`, and every live node appears exactly once.
	bool IsTopologicalOrder(const graph::Graph& g, std::span<const graph::NodeHandle> order)
	{
		if (order.size() != graph::NodeCount(g))
		{
			return false;
		}

		std::vector<graph::NodeHandle> nodes(order.begin(), order.end());

		// With the right length, live handles that never repeat are every live node once.
		for (auto at = nodes.begin(); at != nodes.end(); ++at)
		{
			if (!graph::IsValid(g, *at) || std::find(at + 1, nodes.end(), *at) != nodes.end())
			{
				return false;
			}
		}

		std::vector<graph::LinkHandle> links;
		graph::ListLinks(g, links);

		for (graph::LinkHandle link : links)
		{
			graph::LinkRecord record;
			graph::SocketRecord from;
			graph::SocketRecord to;
			graph::FindLinkRecord(g, link, &record);

			if (graph::FindSocketRecord(g, record.m_FromSocket, &from) != graph::Error::NONE ||
				graph::FindSocketRecord(g, record.m_ToSocket, &to) != graph::Error::NONE)
			{
				return false;
			}

			const auto fromAt = std::find(nodes.begin(), nodes.end(), from.m_Node);
			const auto toAt = std::find(nodes.begin(), nodes.end(), to.m_Node);

			if (fromAt == nodes.end() || toAt == nodes.end() || fromAt >= toAt)
			{
				return false;
			}
		}

		return true;
	}

	// Seeded xorshift so random graphs are the same on every run and compiler.
	struct Rng
	{
		u32 state = 0x9e3779b9u;
	};

	u32 NextRandom(Rng& rng)
	{
		rng.state ^= rng.state << 13;
		rng.state ^= rng.state >> 17;
		rng.state ^= rng.state << 5;

		return rng.state;
	}

	// Random DAG: node i may take inputs only from nodes before it, so it is acyclic by construction.
	std::vector<graph::NodeHandle> BuildRandomDag(graph::Graph& g, u32 count, u32 seed)
	{
		Rng rng = { seed };
		std::vector<graph::NodeHandle> nodes;

		for (u32 i = 0; i < count; ++i)
		{
			nodes.push_back(AddMath(g, i));

			for (u32 slot = 0; slot < 2 && i > 0; ++slot)
			{
				if (NextRandom(rng) % 3 != 0)
				{
					Link(g, nodes[NextRandom(rng) % i], nodes[i], slot);
				}
			}
		}

		return nodes;
	}

	template <typename T>
	void AppendSlotRows(const core::HandlePool<T>& pool, std::vector<u32>& out)
	{
		out.push_back(pool.m_Slots.m_Count);

		for (u32 slot = 0; slot < pool.m_Slots.m_Capacity; ++slot)
		{
			out.push_back(pool.m_Slots.m_Rows[slot].m_Generation);
			out.push_back(pool.m_Slots.m_Rows[slot].m_NextFreeOrState);
		}
	}

	// What reviving a node writes, retired rows included (a Snapshot sees live rows only): slot states, socket lists,
	// socket owners and the structure version.
	std::vector<u32> TakeTables(const graph::Graph& g)
	{
		std::vector<u32> tables = { static_cast<u32>(graph::StructureVersion(g)) };
		AppendSlotRows(g.m_Nodes.m_Pool, tables);
		AppendSlotRows(g.m_Sockets.m_Pool, tables);
		AppendSlotRows(g.m_Links.m_Pool, tables);
		tables.insert(tables.end(), g.m_Nodes.m_FirstSocket.begin(), g.m_Nodes.m_FirstSocket.end());
		tables.insert(tables.end(), g.m_Sockets.m_NextSocket.begin(), g.m_Sockets.m_NextSocket.end());

		for (const graph::NodeHandle node : g.m_Sockets.m_Node)
		{
			tables.push_back(node.m_Index);
			tables.push_back(node.m_Generation);
		}

		return tables;
	}

	// Damages the second socket record of the newest change (a node change) in several ways. Each time the change must be
	// refused with the tables as they were. The payload is intact again afterwards.
	void CheckDamagedNodeReviveIsRefused
	(
		graph::Graph& g,
		undo::ApplyDirection direction,
		graph::NodeHandle liveNode,
		graph::SocketHandle foreignSocket
	)
	{
		const undo::UndoChange change = g.m_History.m_Changes.back();
		const u32 payloadBegin = direction == undo::ApplyDirection::APPLY ? change.m_NewBegin : change.m_OldBegin;
		const size_t firstOffset = payloadBegin + sizeof(graph::NodeRecord);
		const size_t secondOffset = firstOffset + sizeof(graph::SocketRecord);
		graph::SocketRecord first;
		graph::SocketRecord intact;
		std::memcpy(&first, g.m_History.m_Bytes.data() + firstOffset, sizeof(first));
		std::memcpy(&intact, g.m_History.m_Bytes.data() + secondOffset, sizeof(intact));

		graph::SocketRecord staleHandle = intact;
		++staleHandle.m_Socket.m_Generation;
		const graph::SocketRecord namedTwice = first;
		graph::SocketRecord wrongNode = intact;
		wrongNode.m_Node = liveNode;
		graph::SocketRecord socketOfAnotherNode = intact;
		socketOfAnotherNode.m_Socket = foreignSocket;

		const std::vector<u32> tables = TakeTables(g);

		for (const graph::SocketRecord& damaged : { staleHandle, namedTwice, wrongNode, socketOfAnotherNode })
		{
			std::memcpy(g.m_History.m_Bytes.data() + secondOffset, &damaged, sizeof(damaged));
			CHECK(graph::GRAPH_CHANGES.m_Apply(&g, g.m_History, change, direction) == undo::UndoError::APPLY_FAILED);

			REQUIRE(TakeTables(g) == tables);
		}

		std::memcpy(g.m_History.m_Bytes.data() + secondOffset, &intact, sizeof(intact));
	}
} // namespace

TEST_CASE("AddNodeAndQuery")
{
	graph::Graph g = MakeGraph();
	const GraphGuard gGuard(g);
	const graph::SocketTypeID inputs[] = { FLOAT, VEC3 };
	const graph::SocketTypeID outputs[] = { COLOR };
	graph::NodeHandle node;
	REQUIRE
	(
		graph::AddNode
		(
			g,
			{
				.m_Type = 7,
				.m_Parameter = 0.5f,
				.m_InputTypes = inputs,
				.m_OutputTypes = outputs,
			},
			&node
		) == graph::Error::NONE
	);

	CHECK(graph::IsValid(g, node));
	CHECK((graph::NodeCount(g) == 1 && graph::SocketCount(g) == 3 && graph::LinkCount(g) == 0));
	graph::NodeRecord record;
	REQUIRE(graph::FindNodeRecord(g, node, &record) == graph::Error::NONE);
	CHECK((record.m_Type == 7 && record.m_Parameter == 0.5f));
	graph::SocketRecord socket;
	REQUIRE(graph::FindSocketRecord(g, In(g, node, 1), &socket) == graph::Error::NONE);
	CHECK
	(
		(socket.m_Node == node &&
			socket.m_Type == VEC3 &&
			socket.m_Direction == graph::Direction::INPUT &&
			socket.m_Position == 1)
	);

	REQUIRE(graph::FindSocketRecord(g, Out(g, node), &socket) == graph::Error::NONE);
	CHECK((socket.m_Type == COLOR && socket.m_Direction == graph::Direction::OUTPUT && socket.m_Position == 0));

	CHECK(core::IsNullHandle(In(g, node, 2)));
	// An unknown socket type is rejected up front.
	const graph::SocketTypeID bad[] = { 9 };
	CHECK(graph::AddNode(g, { .m_InputTypes = bad }, nullptr) == graph::Error::INVALID_ARGUMENT);
	// AddSocket appends with the next slot index of its direction.
	graph::SocketHandle extra;
	REQUIRE(graph::AddSocket(g, node, graph::Direction::INPUT, COLOR, &extra) == graph::Error::NONE);
	CHECK((In(g, node, 2) == extra && graph::SocketCount(g) == 4));
}

TEST_CASE("StaleHandlesAreDetected")
{
	graph::Graph g = MakeGraph();
	const GraphGuard gGuard(g);
	const graph::NodeHandle a = AddMath(g);
	const graph::NodeHandle b = AddMath(g);
	const graph::SocketHandle aOut = Out(g, a);
	graph::LinkHandle link;
	REQUIRE(Link(g, a, b, 0, &link) == graph::Error::NONE);
	REQUIRE(graph::RemoveNode(g, a) == graph::Error::NONE);
	CHECK((!graph::IsValid(g, a) && !graph::IsValid(g, aOut) && !graph::IsValid(g, link)));
	graph::NodeRecord record;
	CHECK(graph::FindNodeRecord(g, a, &record) == graph::Error::STALE_HANDLE);
	CHECK(graph::RemoveNode(g, a) == graph::Error::STALE_HANDLE);
	CHECK(graph::RemoveLink(g, link) == graph::Error::STALE_HANDLE);
	CHECK(graph::SetNodeParameter(g, a, 1.0f) == graph::Error::STALE_HANDLE);
	CHECK(graph::AddLink(g, aOut, In(g, b), nullptr) == graph::Error::STALE_HANDLE);
	CHECK(graph::AddSocket(g, a, graph::Direction::INPUT, FLOAT, nullptr) == graph::Error::STALE_HANDLE);
	CHECK((!graph::IsValid(g, graph::NodeHandle{}) && !graph::IsValid(g, graph::SocketHandle{})));
	// Once the history is gone the slot is reused: the new node must not answer to the old handle.
	graph::ClearHistory(g);
	std::vector<graph::NodeHandle> added;

	for (u32 i = 0; i < 8; ++i)
	{
		added.push_back(AddMath(g));
	}

	CHECK(!graph::IsValid(g, a));

	for (graph::NodeHandle node : added)
	{
		CHECK((node != a && graph::IsValid(g, node)));
	}
}

TEST_CASE("TopologicalOrderCheckRejectsRepeatedAndStaleNodes")
{
	graph::Graph g = MakeGraph();
	const GraphGuard gGuard(g);
	const graph::NodeHandle a = AddMath(g);
	const graph::NodeHandle b = AddMath(g);
	const graph::NodeHandle both[] = { b, a };
	const graph::NodeHandle repeated[] = { a, a };
	const graph::NodeHandle withStale[] = { a, graph::NodeHandle{} };
	CHECK(IsTopologicalOrder(g, both));
	CHECK(!IsTopologicalOrder(g, repeated));
	CHECK(!IsTopologicalOrder(g, withStale));
}

TEST_CASE("TypeRulesAndInputRule")
{
	graph::Graph g = MakeGraph();
	const GraphGuard gGuard(g);
	const graph::SocketTypeID floatOut[] = { FLOAT };
	const graph::SocketTypeID vec3Out[] = { VEC3 };
	const graph::SocketTypeID vec3In[] = { VEC3 };
	const graph::SocketTypeID floatIn[] = { FLOAT };
	graph::NodeHandle f, v, sinkVec, sinkFloat;
	graph::AddNode(g, { .m_OutputTypes = floatOut }, &f);
	graph::AddNode(g, { .m_OutputTypes = vec3Out }, &v);
	graph::AddNode(g, { .m_InputTypes = vec3In }, &sinkVec);
	graph::AddNode(g, { .m_InputTypes = floatIn }, &sinkFloat);
	CHECK((graph::CanConnectTypes(g.m_TypeRules, FLOAT, VEC3) &&
		!graph::CanConnectTypes(g.m_TypeRules, VEC3, FLOAT)));

	// no narrowing
	CHECK(graph::AddLink(g, Out(g, v), In(g, sinkFloat), nullptr) == graph::Error::TYPE_MISMATCH);

	CHECK(graph::AddLink(g, In(g, sinkFloat), Out(g, f), nullptr) == graph::Error::DIRECTION_MISMATCH);
	// allowed conversion
	CHECK(graph::AddLink(g, Out(g, f), In(g, sinkVec), nullptr) == graph::Error::NONE);

	CHECK(graph::AddLink(g, Out(g, v), In(g, sinkVec), nullptr) == graph::Error::INPUT_OCCUPIED);
	CHECK(graph::LinkCount(g) == 1);

	// Multi-input rule: a second link is fine, the same pair twice is not.
	graph::Graph multi = MakeGraph(false);
	const GraphGuard multiGuard(multi);
	graph::AddNode(multi, { .m_OutputTypes = floatOut }, &f);
	graph::AddNode(multi, { .m_OutputTypes = vec3Out }, &v);
	graph::AddNode(multi, { .m_InputTypes = vec3In }, &sinkVec);
	CHECK(graph::AddLink(multi, Out(multi, f), In(multi, sinkVec), nullptr) == graph::Error::NONE);
	CHECK(graph::AddLink(multi, Out(multi, v), In(multi, sinkVec), nullptr) == graph::Error::NONE);
	CHECK(graph::AddLink(multi, Out(multi, f), In(multi, sinkVec), nullptr) == graph::Error::LINK_EXISTS);
	CHECK(graph::LinkCount(multi) == 2);
}

TEST_CASE("CyclesAreRejected")
{
	graph::Graph g = MakeGraph();
	const GraphGuard gGuard(g);
	const graph::NodeHandle a = AddMath(g);
	const graph::NodeHandle b = AddMath(g);
	const graph::NodeHandle c = AddMath(g);
	REQUIRE(Link(g, a, b) == graph::Error::NONE);
	REQUIRE(Link(g, b, c) == graph::Error::NONE);
	const u64 version = graph::StructureVersion(g);
	CHECK(Link(g, c, a) == graph::Error::CYCLE); // closes a -> b -> c -> a
	CHECK(Link(g, b, b, 1) == graph::Error::CYCLE); // self loop
	CHECK(Link(g, a, c, 1) == graph::Error::NONE); // a shortcut is still acyclic
	CHECK(graph::CanLink(g, Out(g, c), In(g, a, 1)) == graph::Error::CYCLE);
	// rejected links changed nothing
	CHECK((graph::LinkCount(g) == 3 && graph::StructureVersion(g) == version + 1));
}

TEST_CASE("RemoveNodeRemovesItsLinks")
{
	graph::Graph g = MakeGraph();
	const GraphGuard gGuard(g);
	const graph::NodeHandle a = AddMath(g);
	const graph::NodeHandle b = AddMath(g);
	const graph::NodeHandle c = AddMath(g);
	graph::LinkHandle ab, bc, ac;
	Link(g, a, b, 0, &ab);
	Link(g, b, c, 0, &bc);
	Link(g, a, c, 1, &ac);
	REQUIRE(graph::RemoveNode(g, b) == graph::Error::NONE);
	CHECK((!graph::IsValid(g, ab) && !graph::IsValid(g, bc) && graph::IsValid(g, ac)));
	CHECK((graph::NodeCount(g) == 2 && graph::SocketCount(g) == 6 && graph::LinkCount(g) == 1));
	// The freed input of c accepts a new link (its list no longer holds the removed one).
	CHECK(Link(g, a, c, 0) == graph::Error::NONE);
	CHECK(graph::Validate(g, nullptr, 0) == 0);
}

// The record bytes of an add or a remove are built in one scratch buffer of the graph: a node with fewer sockets after
// one with more must not keep the older records, and undo / redo must bring back each node with its own sockets.
TEST_CASE("NodeEditsOfDifferentSizesUndoAndRedoWithTheirOwnSockets")
{
	graph::Graph g = MakeGraph();
	const GraphGuard gGuard(g);
	const graph::NodeHandle wide = AddMath(g);
	graph::NodeHandle narrow;
	const graph::NodeDesc narrowDesc =
	{
		.m_Type = 2,
		.m_OutputTypes = ONE_FLOAT,
	};

	REQUIRE(graph::AddNode(g, narrowDesc, &narrow) == graph::Error::NONE);
	const Snapshot both = Take(g);
	CHECK(both.sockets.size() == 4);

	REQUIRE(graph::RemoveNode(g, wide) == graph::Error::NONE);
	const Snapshot onlyNarrow = Take(g);
	REQUIRE(graph::RemoveNode(g, narrow) == graph::Error::NONE);
	CHECK(graph::SocketCount(g) == 0);

	REQUIRE(graph::Undo(g) == graph::Error::NONE);
	CHECK(Same(Take(g), onlyNarrow));
	REQUIRE(graph::Undo(g) == graph::Error::NONE);
	CHECK(Same(Take(g), both));
	REQUIRE(graph::Redo(g) == graph::Error::NONE);
	CHECK(Same(Take(g), onlyNarrow));
	REQUIRE(graph::Redo(g) == graph::Error::NONE);
	CHECK(graph::NodeCount(g) == 0);
	CHECK(graph::Validate(g, nullptr, 0) == 0);
}

// The sockets of a revived node are appended after the previous one without walking the list. A wrong tail leaves a socket
// out of the node's list, which a snapshot (the rows in slot order) cannot see: FindSocket walks that list, so every input
// and output of a node with five sockets must be found again, with its link, after undo and again after redo and undo.
TEST_CASE("AnUndoneNodeRemovalKeepsEverySocketOfAWideNodeInItsList")
{
	graph::Graph g = MakeGraph();
	const GraphGuard gGuard(g);
	const graph::NodeHandle first = AddMath(g, 1);
	const graph::NodeHandle second = AddMath(g, 2);
	const graph::NodeHandle consumer = AddMath(g, 3);
	graph::NodeHandle wide;
	const graph::NodeDesc wideDesc =
	{
		.m_Type = 4,
		.m_InputTypes = THREE_FLOATS,
		.m_OutputTypes = TWO_FLOATS,
	};

	REQUIRE(graph::AddNode(g, wideDesc, &wide) == graph::Error::NONE);
	REQUIRE(graph::AddLink(g, Out(g, first), In(g, wide, 0), nullptr) == graph::Error::NONE);
	REQUIRE(graph::AddLink(g, Out(g, second), In(g, wide, 2), nullptr) == graph::Error::NONE);
	REQUIRE(graph::AddLink(g, Out(g, wide, 0), In(g, consumer, 0), nullptr) == graph::Error::NONE);
	REQUIRE(graph::AddLink(g, Out(g, wide, 1), In(g, consumer, 1), nullptr) == graph::Error::NONE);
	const graph::SocketHandle inputs[] = { In(g, wide, 0), In(g, wide, 1), In(g, wide, 2) };
	const graph::SocketHandle outputs[] = { Out(g, wide, 0), Out(g, wide, 1) };

	for (const graph::SocketHandle socket : inputs)
	{
		REQUIRE(socket != graph::SocketHandle{});
	}

	for (const graph::SocketHandle socket : outputs)
	{
		REQUIRE(socket != graph::SocketHandle{});
	}

	const Snapshot linked = Take(g);
	REQUIRE(linked.links.size() == 4);
	REQUIRE(graph::RemoveNode(g, wide) == graph::Error::NONE);
	CHECK(graph::LinkCount(g) == 0);

	for (int round = 0; round < 2; ++round)
	{
		REQUIRE(graph::Undo(g) == graph::Error::NONE);
		CHECK(Same(Take(g), linked));

		for (u32 slot = 0; slot < 3; ++slot)
		{
			CHECK(In(g, wide, slot) == inputs[slot]);
		}

		for (u32 slot = 0; slot < 2; ++slot)
		{
			CHECK(Out(g, wide, slot) == outputs[slot]);
		}

		CHECK(graph::Validate(g, nullptr, 0) == 0);

		// redo removes the node again, so the second round revives it a second time
		REQUIRE(graph::Redo(g) == graph::Error::NONE);
		CHECK(graph::LinkCount(g) == 0);
	}
}

// Version-counter test: no structural change means no rebuild (TopologicalOrderRebuildCount stays), a data edit bumps only
// DataVersion, a structural edit rebuilds exactly once.
TEST_CASE("TopoOrderIsValidCachedAndDeterministic")
{
	graph::Graph g = MakeGraph(true, true, 4);
	const GraphGuard gGuard(g);
	BuildRandomDag(g, 300, 12345);
	std::span<const graph::NodeHandle> order;
	REQUIRE(graph::TopologicalOrder(g, &order) == graph::Error::NONE);
	CHECK(IsTopologicalOrder(g, order));
	CHECK(graph::TopologicalOrderRebuildCount(g) == 1);
	const std::vector<graph::NodeHandle> first(order.begin(), order.end());

	// Cached: no structural change, no rebuild. A parameter edit bumps only the data version.
	REQUIRE(graph::TopologicalOrder(g, &order) == graph::Error::NONE);
	const u64 structure = graph::StructureVersion(g);
	const u64 data = graph::DataVersion(g);
	REQUIRE(graph::SetNodeParameter(g, first[10], 3.0f) == graph::Error::NONE);
	CHECK((graph::StructureVersion(g) == structure && graph::DataVersion(g) == data + 1));
	REQUIRE(graph::TopologicalOrder(g, &order) == graph::Error::NONE);
	CHECK(graph::TopologicalOrderRebuildCount(g) == 1);

	// A structural edit invalidates the cache; the next query rebuilds once.
	const graph::NodeHandle extra = AddMath(g);
	CHECK(graph::StructureVersion(g) == structure + 1);
	REQUIRE(graph::TopologicalOrder(g, &order) == graph::Error::NONE);
	CHECK((graph::TopologicalOrderRebuildCount(g) == 2 && order.size() == first.size() + 1));
	CHECK(IsTopologicalOrder(g, order));
	REQUIRE(graph::TopologicalOrder(g, &order) == graph::Error::NONE);
	CHECK(graph::TopologicalOrderRebuildCount(g) == 2);

	// Undoing that edit gives back exactly the first order (order depends on content, not history).
	REQUIRE(graph::Undo(g) == graph::Error::NONE);
	CHECK(!graph::IsValid(g, extra));
	REQUIRE(graph::TopologicalOrder(g, &order) == graph::Error::NONE);
	CHECK(std::equal(order.begin(), order.end(), first.begin(), first.end()));

	// The same construction in a second graph yields the same order.
	graph::Graph twin = MakeGraph(true, true, 4);
	const GraphGuard twinGuard(twin);
	BuildRandomDag(twin, 300, 12345);
	std::span<const graph::NodeHandle> twinOrder;
	REQUIRE(graph::TopologicalOrder(twin, &twinOrder) == graph::Error::NONE);
	CHECK(std::equal(twinOrder.begin(), twinOrder.end(), first.begin(), first.end()));
}

// The key undo test: after every command type, undo restores the previous state exactly and redo the next one; the
// retired-row machinery is what keeps the handles identical.
TEST_CASE("UndoRedoRestoresExactState")
{
	graph::Graph g = MakeGraph(true, true, 2);
	const GraphGuard gGuard(g);
	std::vector<graph::NodeHandle> nodes = BuildRandomDag(g, 40, 777);
	std::vector<Snapshot> states = { Take(g) };
	const size_t base = states.size();
	const u32 baseStep = g.m_History.m_Current;

	// A mix of every command type, snapshot after each.
	REQUIRE(graph::RemoveNode(g, nodes[5]) == graph::Error::NONE);
	states.push_back(Take(g));
	REQUIRE(graph::SetNodeType(g, nodes[6], 99) == graph::Error::NONE);
	states.push_back(Take(g));
	REQUIRE(graph::SetNodeParameter(g, nodes[6], -2.5f) == graph::Error::NONE);
	states.push_back(Take(g));
	const graph::NodeHandle added = AddMath(g, 42);
	states.push_back(Take(g));
	REQUIRE(Link(g, nodes[39], added, 1) == graph::Error::NONE);
	states.push_back(Take(g));
	std::vector<graph::LinkHandle> links;
	graph::ListLinks(g, links);
	REQUIRE(graph::RemoveLink(g, links[links.size() / 2]) == graph::Error::NONE);
	states.push_back(Take(g));
	REQUIRE(graph::AddSocket(g, added, graph::Direction::OUTPUT, VEC3, nullptr) == graph::Error::NONE);
	states.push_back(Take(g));
	REQUIRE(graph::RemoveNode(g, nodes[0]) == graph::Error::NONE);
	states.push_back(Take(g));
	REQUIRE(graph::RemoveNode(g, added) == graph::Error::NONE);
	states.push_back(Take(g));

	for (size_t i = states.size() - 1; i >= base; --i)
	{
		REQUIRE(graph::Undo(g) == graph::Error::NONE);
		CHECK_MESSAGE(Same(Take(g), states[i - 1]), "undo must restore the previous state exactly");
	}

	CHECK(g.m_History.m_Current == baseStep);

	for (size_t i = base; i < states.size(); ++i)
	{
		REQUIRE(graph::Redo(g) == graph::Error::NONE);
		CHECK_MESSAGE(Same(Take(g), states[i]), "redo must restore the next state exactly");
	}

	CHECK(graph::Redo(g) == graph::Error::NOTHING_TO_REDO);
	CHECK(graph::Validate(g, nullptr, 0) == 0);

	// Undo everything, including the construction: the graph is empty, and redo brings back the same handles.
	while (graph::CanUndo(g))
	{
		graph::Undo(g);
	}

	CHECK((graph::NodeCount(g) == 0 && graph::SocketCount(g) == 0 && graph::LinkCount(g) == 0));
	CHECK(graph::Undo(g) == graph::Error::NOTHING_TO_UNDO);

	while (graph::CanRedo(g))
	{
		graph::Redo(g);
	}

	CHECK(Same(Take(g), states.back()));
}

TEST_CASE("NewCommandClearsRedo")
{
	graph::Graph g = MakeGraph();
	const GraphGuard gGuard(g);
	const graph::NodeHandle a = AddMath(g);
	const graph::NodeHandle b = AddMath(g);
	REQUIRE(graph::Undo(g) == graph::Error::NONE);
	CHECK((!graph::IsValid(g, b) && graph::CanRedo(g)));
	const graph::NodeHandle c = AddMath(g);
	CHECK((!graph::CanRedo(g) && graph::Redo(g) == graph::Error::NOTHING_TO_REDO));
	CHECK((graph::IsValid(g, a) && graph::IsValid(g, c) && !graph::IsValid(g, b) && c != b));
	CHECK(graph::NodeCount(g) == 2);
}

TEST_CASE("BranchSwitchRestoresTheSameHandles")
{
	// Undo then edit keeps the undone branch (undo tree): jumping back to it brings back the very same handles.
	graph::Graph g = MakeGraph();
	const GraphGuard gGuard(g);
	const graph::NodeHandle a = AddMath(g);
	const graph::NodeHandle b = AddMath(g);
	graph::LinkHandle ab;
	REQUIRE(Link(g, a, b, 0, &ab) == graph::Error::NONE);
	const u32 linkedStep = g.m_History.m_Current;
	const Snapshot linked = Take(g);
	REQUIRE(graph::Undo(g) == graph::Error::NONE); // the link is undone
	const graph::NodeHandle c = AddMath(g); // a new branch from "a and b"
	CHECK(graph::IsValid(g, c));
	CHECK(!graph::IsValid(g, ab));
	const u32 otherStep = g.m_History.m_Current;
	const undo::DomainBinding bindings[] =
	{
		{ .m_Domain = &graph::GRAPH_CHANGES, .m_Context = &g },
	};

	REQUIRE(undo::JumpToStep(g.m_History, bindings, linkedStep) == undo::UndoError::NONE);
	CHECK(Same(Take(g), linked));
	CHECK((graph::IsValid(g, ab) && !graph::IsValid(g, c)));
	REQUIRE(undo::JumpToStep(g.m_History, bindings, otherStep) == undo::UndoError::NONE);
	CHECK((graph::IsValid(g, c) && !graph::IsValid(g, ab)));
	CHECK(graph::Validate(g, nullptr, 0) == 0);
}

TEST_CASE("ClearHistoryReleasesTheRowsOfEveryBranch")
{
	graph::Graph g = MakeGraph();
	const GraphGuard gGuard(g);
	const graph::NodeHandle a = AddMath(g);
	const graph::NodeHandle b = AddMath(g);
	REQUIRE(graph::Undo(g) == graph::Error::NONE); // b retired, kept for redo
	const graph::NodeHandle c = AddMath(g); // branch: b stays retired on the old branch
	REQUIRE(graph::RemoveNode(g, a) == graph::Error::NONE); // a retired by a removal
	const u32 freeBefore = g.m_Nodes.m_Pool.m_Slots.m_Capacity - g.m_Nodes.m_Pool.m_Slots.m_Count;
	graph::ClearHistory(g);
	CHECK(!graph::CanUndo(g));
	// a and b are released: both handles stay stale, and both slots are reused by the next two nodes.
	const graph::NodeHandle d = AddMath(g);
	const graph::NodeHandle e = AddMath(g);
	CHECK((!graph::IsValid(g, a) && !graph::IsValid(g, b) && graph::IsValid(g, c)));
	CHECK(((d.m_Index == a.m_Index || d.m_Index == b.m_Index) &&
		(e.m_Index == a.m_Index || e.m_Index == b.m_Index)));

	CHECK(g.m_Nodes.m_Pool.m_Slots.m_Capacity - g.m_Nodes.m_Pool.m_Slots.m_Count == freeBefore - 2);
}

TEST_CASE("CancelCommandGroupLeavesNoStepAndKeepsTheState")
{
	graph::Graph g = MakeGraph();
	const GraphGuard gGuard(g);
	const graph::NodeHandle a = AddMath(g);
	const graph::NodeHandle b = AddMath(g);
	graph::LinkHandle old;
	REQUIRE(Link(g, a, b, 0, &old) == graph::Error::NONE);
	const Snapshot before = Take(g);
	const bool couldUndoBefore = graph::CanUndo(g);
	// "Replace the link into b" where the second half fails: remove, add, give up.
	graph::BeginCommandGroup(g);
	REQUIRE(graph::RemoveLink(g, old) == graph::Error::NONE);
	CHECK(graph::CancelCommandGroup(g) == graph::Error::NONE);
	CHECK(Same(Take(g), before)); // the removed link is back, same handle
	CHECK(graph::IsValid(g, old));
	CHECK(graph::CanUndo(g) == couldUndoBefore);
	CHECK(!graph::CanRedo(g));
	// The next undo takes the step before the group, not a stray "remove link" step.
	REQUIRE(graph::Undo(g) == graph::Error::NONE);
	CHECK(!graph::IsValid(g, old));
	REQUIRE(graph::Redo(g) == graph::Error::NONE);
	CHECK(graph::IsValid(g, old));
	CHECK(graph::EndCommandGroup(g) == graph::Error::INVALID_ARGUMENT); // the cancel closed the group
	CHECK(graph::CancelCommandGroup(g) == graph::Error::INVALID_ARGUMENT); // nothing open
}

TEST_CASE("CancelCommandGroupRevertsAddsAndRemovesAndFreesTheRows")
{
	graph::Graph g = MakeGraph();
	const GraphGuard gGuard(g);
	const graph::NodeHandle a = AddMath(g);
	const graph::NodeHandle b = AddMath(g);
	const Snapshot before = Take(g);
	graph::BeginCommandGroup(g);
	const graph::NodeHandle c = AddMath(g);
	const graph::SocketHandle cSockets[] = { In(g, c, 0), In(g, c, 1), Out(g, c) };
	graph::LinkHandle added;
	REQUIRE(Link(g, a, c, 0, &added) == graph::Error::NONE);
	REQUIRE(graph::RemoveNode(g, b) == graph::Error::NONE);
	CHECK(graph::CancelCommandGroup(g) == graph::Error::NONE);
	CHECK(Same(Take(g), before));
	CHECK(!graph::IsValid(g, c));
	// Released, not only hidden: a retired slot reads as invalid too, but nothing could ever use it again.
	CHECK(!graph::IsHandleRetired(g.m_Nodes.m_Pool, c));
	CHECK(!graph::IsHandleRetired(g.m_Links.m_Pool, added));

	for (const graph::SocketHandle socket : cSockets)
	{
		CHECK(!graph::IsHandleRetired(g.m_Sockets.m_Pool, socket));
	}

	// The next adds take exactly the freed slots, each in a new generation, and the history still works.
	const graph::NodeHandle d = AddMath(g);
	CHECK((d.m_Index == c.m_Index && d.m_Generation == c.m_Generation + 1));

	for (const graph::SocketHandle socket : { In(g, d, 0), In(g, d, 1), Out(g, d) })
	{
		const auto freedAt = std::find_if
		(
			std::begin(cSockets),
			std::end(cSockets),
			[socket](graph::SocketHandle freed)
			{
				return freed.m_Index == socket.m_Index && freed.m_Generation + 1 == socket.m_Generation;
			}
		);

		CHECK(freedAt != std::end(cSockets));
	}

	graph::LinkHandle again;
	REQUIRE(Link(g, a, d, 0, &again) == graph::Error::NONE);
	CHECK((again.m_Index == added.m_Index && again.m_Generation == added.m_Generation + 1));
	REQUIRE(graph::Undo(g) == graph::Error::NONE);
	REQUIRE(graph::Undo(g) == graph::Error::NONE);
	CHECK(Same(Take(g), before));
}

TEST_CASE("CancelCommandGroupOnAGraphWithoutHistoryReportsThatTheEditsStay")
{
	graph::Graph g = MakeGraph(true, false);
	const GraphGuard gGuard(g);
	const graph::NodeHandle a = AddMath(g);
	graph::BeginCommandGroup(g);
	const graph::NodeHandle b = AddMath(g);
	CHECK(graph::CancelCommandGroup(g) == graph::Error::NO_HISTORY);
	CHECK((graph::IsValid(g, a) && graph::IsValid(g, b) && graph::NodeCount(g) == 2));
	CHECK(graph::EndCommandGroup(g) == graph::Error::INVALID_ARGUMENT); // the group is closed all the same
	CHECK(graph::CancelCommandGroup(g) == graph::Error::INVALID_ARGUMENT); // nothing open
}

// A change of a domain the graph does not bind, as a document records its own, cannot be reverted here.
TEST_CASE("CancelCommandGroupThatCannotRevertClosesTheGroupAsAStep")
{
	graph::Graph g = MakeGraph();
	const GraphGuard gGuard(g);
	const u32 oldValue = 0;
	u32 documentValue = 1;
	undo::ChangeDesc desc;
	desc.m_Domain = &undo::OBJECT_FIELDS;
	graph::BeginCommandGroup(g);
	graph::BeginCommandGroup(g); // nested: both levels close
	const graph::NodeHandle a = AddMath(g);
	undo::RecordChange
	(
		g.m_History,
		desc,
		{ reinterpret_cast<const u8*>(&oldValue), sizeof(u32) },
		{ reinterpret_cast<const u8*>(&documentValue), sizeof(u32) }
	);

	CHECK(graph::CancelCommandGroup(g) == graph::Error::INVALID_ARGUMENT);
	CHECK(!undo::IsStepOpen(g.m_History));
	CHECK(graph::IsValid(g, a)); // nothing was reverted
	// The step is a normal one: with every domain bound it undoes and redoes.
	const undo::DomainBinding bindings[] =
	{
		{ .m_Domain = &graph::GRAPH_CHANGES, .m_Context = &g },
		undo::BindObject(&undo::OBJECT_FIELDS, documentValue),
	};

	REQUIRE(undo::Undo(g.m_History, bindings) == undo::UndoError::NONE);
	CHECK(!graph::IsValid(g, a));
	CHECK(documentValue == 0u);
	REQUIRE(undo::Redo(g.m_History, bindings) == undo::UndoError::NONE);
	CHECK(graph::IsValid(g, a));
	CHECK(documentValue == 1u);
}

TEST_CASE("SettingAnUnchangedNodeValueRecordsNoStep")
{
	graph::Graph g = MakeGraph();
	const GraphGuard gGuard(g);
	const graph::NodeHandle a = AddMath(g, 1, 0.0f);
	AddMath(g);
	REQUIRE(graph::Undo(g) == graph::Error::NONE);
	const u32 step = g.m_History.m_Current;
	const u64 data = graph::DataVersion(g);
	CHECK(graph::SetNodeType(g, a, 1) == graph::Error::NONE);
	CHECK(graph::SetNodeParameter(g, a, 0.0f) == graph::Error::NONE);
	CHECK((g.m_History.m_Current == step && graph::DataVersion(g) == data));
	CHECK(graph::CanRedo(g));
	// Compared bit by bit: minus zero over zero is a change, the same NaN written twice is one change.
	CHECK(graph::SetNodeParameter(g, a, -0.0f) == graph::Error::NONE);
	CHECK(graph::DataVersion(g) == data + 1);
	const f32 notANumber = std::numeric_limits<f32>::quiet_NaN();
	CHECK(graph::SetNodeParameter(g, a, notANumber) == graph::Error::NONE);
	CHECK(graph::SetNodeParameter(g, a, notANumber) == graph::Error::NONE);
	CHECK(graph::DataVersion(g) == data + 2);
}

TEST_CASE("DamagedGraphChangesAreRefused")
{
	graph::Graph g = MakeGraph();
	const GraphGuard gGuard(g);
	AddMath(g);
	const u32 nodeCount = g.m_Nodes.m_Pool.m_Slots.m_Count;
	undo::UndoHistory history;
	undo::UndoChange change;
	change.m_Domain = &graph::GRAPH_CHANGES;
	change.m_Op = static_cast<u16>(graph::GraphOp::ADD_NODE);
	// A payload shorter than one record: the socket count would wrap to a huge number.
	history.m_Bytes.assign(1, 0);
	change.m_NewSize = 1;
	CHECK(graph::GRAPH_CHANGES.m_Apply(&g, history, change, undo::ApplyDirection::APPLY) == undo::UndoError::APPLY_FAILED);

	graph::GRAPH_CHANGES.m_Release(&g, history, change);
	// A whole record whose handle names a slot the table does not have.
	graph::NodeRecord record{};
	record.m_Node.m_Index = 0x7fffffffu;
	record.m_Node.m_Generation = 1;
	history.m_Bytes.assign(sizeof(record), 0);
	std::memcpy(history.m_Bytes.data(), &record, sizeof(record));
	change.m_NewSize = static_cast<u32>(sizeof(record));

	for (const graph::GraphOp op : { graph::GraphOp::ADD_NODE, graph::GraphOp::SET_NODE_DATA })
	{
		change.m_Op = static_cast<u16>(op);
		change.m_OldSize = op == graph::GraphOp::SET_NODE_DATA ? change.m_NewSize : 0;

		for (const undo::ApplyDirection direction : { undo::ApplyDirection::APPLY, undo::ApplyDirection::REVERT })
		{
			CHECK(graph::GRAPH_CHANGES.m_Apply(&g, history, change, direction) == undo::UndoError::APPLY_FAILED);
		}
	}

	CHECK(g.m_Nodes.m_Pool.m_Slots.m_Count == nodeCount);
}

// A history file whose graph change has a payload of the wrong size, in the same step as a valid change, is refused whole
// when it is read: the GRAPH_CHANGES domain's m_Validate runs for every change, so no step is half replayed later.
TEST_CASE("UndoFileWithAMalformedGraphChangeIsRefusedOnLoad")
{
	graph::Graph g = MakeGraph();
	const GraphGuard gGuard(g);
	graph::BeginCommandGroup(g);
	const graph::NodeHandle a = AddMath(g); // a valid ADD_NODE change
	const u8 shortPayload[1] = { 7 };
	undo::ChangeDesc desc;
	desc.m_Domain = &graph::GRAPH_CHANGES;
	desc.m_Op = static_cast<u16>(graph::GraphOp::ADD_LINK); // needs a whole LinkRecord
	undo::RecordChange(g.m_History, desc, {}, shortPayload);
	REQUIRE(graph::EndCommandGroup(g) == graph::Error::NONE);
	CHECK(graph::IsValid(g, a));

	const undo::ChangeDomain* const domains[] = { &graph::GRAPH_CHANGES };
	const undo::UndoFileContext context = { .m_Domains = domains, .m_DocumentHash = 11 };
	std::vector<u8> bytes;
	REQUIRE(undo::WriteHistory(g.m_History, context, bytes) == undo::UndoFileStatus::OK);

	undo::UndoHistory loaded = undo::CreateHistory();
	CHECK(undo::ReadHistory(bytes, context, loaded) == undo::UndoFileStatus::MALFORMED);
	CHECK(undo::StepCount(loaded) == 1); // untouched: only the root
	CHECK(graph::IsValid(g, a)); // reading never touches the graph
	CHECK(graph::NodeCount(g) == 1);
	CHECK(graph::Validate(g, nullptr, 0) == 0);
}

// A damaged history can undo the add of a node or socket that still carries a link. The rows must not go: the link would
// be left with a dead end.
TEST_CASE("UndoOfANodeOrSocketThatStillHasALinkIsRefused")
{
	graph::Graph g = MakeGraph();
	const GraphGuard gGuard(g);
	const graph::NodeHandle a = AddMath(g);
	const undo::UndoChange addNode = g.m_History.m_Changes.back();
	const graph::NodeHandle b = AddMath(g);
	graph::SocketHandle extra;
	REQUIRE(graph::AddSocket(g, b, graph::Direction::INPUT, FLOAT, &extra) == graph::Error::NONE);
	const undo::UndoChange addSocket = g.m_History.m_Changes.back();
	REQUIRE(graph::AddLink(g, Out(g, a), extra, nullptr) == graph::Error::NONE);
	const Snapshot before = Take(g);

	for (const undo::UndoChange& change : { addNode, addSocket })
	{
		CHECK
		(
			graph::GRAPH_CHANGES.m_Apply(&g, g.m_History, change, undo::ApplyDirection::REVERT) == undo::UndoError::APPLY_FAILED
		);

		CHECK(graph::Validate(g, nullptr, 0) == 0);
		REQUIRE(Same(Take(g), before));
	}
}

TEST_CASE("RefusedNodeReviveLeavesTheGraphUnchanged")
{
	graph::Graph g = MakeGraph();
	const GraphGuard gGuard(g);
	const graph::NodeHandle a = AddMath(g);
	const graph::NodeHandle b = AddMath(g);
	const graph::NodeHandle c = AddMath(g);
	REQUIRE(Link(g, a, b) == graph::Error::NONE);
	const graph::SocketHandle foreignSocket = Out(g, c);
	REQUIRE(graph::RemoveNode(g, c) == graph::Error::NONE); // a retired socket that is not a's or d's
	const Snapshot before = Take(g);

	// Undo of a node removal.
	REQUIRE(graph::RemoveNode(g, a) == graph::Error::NONE);
	CheckDamagedNodeReviveIsRefused(g, undo::ApplyDirection::REVERT, b, foreignSocket);
	REQUIRE(graph::Undo(g) == graph::Error::NONE); // the intact payload still applies
	CHECK(Same(Take(g), before));

	// Redo of a node add.
	AddMath(g);
	const Snapshot added = Take(g);
	REQUIRE(graph::Undo(g) == graph::Error::NONE);
	CheckDamagedNodeReviveIsRefused(g, undo::ApplyDirection::APPLY, b, foreignSocket);
	REQUIRE(graph::Redo(g) == graph::Error::NONE);
	CHECK(Same(Take(g), added));
}

TEST_CASE("CommandGroupUndoesAsOneStep")
{
	graph::Graph g = MakeGraph();
	const GraphGuard gGuard(g);
	const graph::NodeHandle a = AddMath(g);
	const graph::NodeHandle b = AddMath(g);
	graph::LinkHandle old;
	REQUIRE(Link(g, a, b, 0, &old) == graph::Error::NONE);
	const Snapshot before = Take(g);
	// "Replace the link into b": remove + add, one undo step.
	const graph::NodeHandle c = AddMath(g);
	graph::BeginCommandGroup(g);
	REQUIRE(graph::RemoveLink(g, old) == graph::Error::NONE);
	REQUIRE(Link(g, c, b) == graph::Error::NONE);
	CHECK(graph::EndCommandGroup(g) == graph::Error::NONE);
	CHECK(graph::EndCommandGroup(g) == graph::Error::INVALID_ARGUMENT);
	REQUIRE(graph::Undo(g) == graph::Error::NONE); // the group
	CHECK((graph::IsValid(g, old) && graph::IsValid(g, c) && graph::LinkCount(g) == 1));
	REQUIRE(graph::Undo(g) == graph::Error::NONE); // AddMath(c)
	CHECK(Same(Take(g), before));
}

// Validate counts every issue but writes only as many as the caller has room for.
TEST_CASE("ValidateNeverWritesPastTheRoomItIsGiven")
{
	graph::Graph g = MakeGraph();
	const GraphGuard gGuard(g);
	const graph::NodeHandle a = AddMath(g);
	const graph::NodeHandle b = AddMath(g);
	graph::LinkHandle link;

	// one good link into the input, then three more into the occupied one
	for (u32 i = 0; i < 4; ++i)
	{
		REQUIRE(graph::AddLinkUnchecked(g, Out(g, a), In(g, b), &link) == graph::Error::NONE);
	}

	const u32 total = graph::Validate(g, nullptr, 0);
	REQUIRE(total >= 1);
	std::vector<graph::ValidationIssue> issues(total + 1);

	for (u32 capacity = 0; capacity <= total; ++capacity)
	{
		CAPTURE(capacity);

		for (graph::ValidationIssue& issue : issues)
		{
			issue = { .m_Error = graph::Error::NO_HISTORY };
		}

		CHECK(graph::Validate(g, issues.data(), capacity) == total);
		CHECK(issues[capacity].m_Error == graph::Error::NO_HISTORY);
		CHECK((capacity == 0 || issues[capacity - 1].m_Error != graph::Error::NO_HISTORY));
	}
}

// The History panel and a merged step tell changes apart by the row they name.
TEST_CASE("ARecordedGraphChangeNamesItsRow")
{
	graph::Graph g = MakeGraph();
	const GraphGuard gGuard(g);
	const graph::NodeHandle first = AddMath(g);
	const graph::NodeHandle second = AddMath(g);
	const undo::UndoHistory& history = g.m_History;
	REQUIRE(history.m_Changes.size() == 2);
	CHECK((history.m_Changes[0].m_TargetIndex == first.m_Index &&
		history.m_Changes[0].m_TargetGeneration == first.m_Generation)
	);

	CHECK
	(
		(history.m_Changes[1].m_TargetIndex == second.m_Index &&
			history.m_Changes[1].m_TargetGeneration == second.m_Generation)
	);

	REQUIRE(graph::RemoveNode(g, first) == graph::Error::NONE);
	CHECK
	(
		(history.m_Changes.back().m_TargetIndex == first.m_Index &&
			history.m_Changes.back().m_TargetGeneration == first.m_Generation)
	);
}

TEST_CASE("ValidateReportsEachError")
{
	graph::Graph g = MakeGraph();
	const GraphGuard gGuard(g);
	const graph::NodeHandle a = AddMath(g);
	const graph::NodeHandle b = AddMath(g);
	REQUIRE(Link(g, a, b) == graph::Error::NONE);
	CHECK(graph::Validate(g, nullptr, 0) == 0);

	// The loader path skips the checks; Validate finds what it let through.
	graph::ValidationIssue issues[8];
	graph::LinkHandle back;
	// b -> a closes a cycle
	REQUIRE(graph::AddLinkUnchecked(g, Out(g, b), In(g, a), &back) == graph::Error::NONE);

	std::span<const graph::NodeHandle> order;
	CHECK((graph::TopologicalOrder(g, &order) == graph::Error::CYCLE && order.empty()));
	u32 count = graph::Validate(g, issues, 8);
	REQUIRE(count == 1);
	CHECK((issues[0].m_Error == graph::Error::CYCLE && (issues[0].m_Node == a || issues[0].m_Node == b)));
	REQUIRE(graph::RemoveLink(g, back) == graph::Error::NONE);
	CHECK(graph::Validate(g, nullptr, 0) == 0);

	// Dangling: the far end is a socket of a removed node.
	const graph::NodeHandle gone = AddMath(g);
	const graph::SocketHandle goneIn = In(g, gone);
	graph::RemoveNode(g, gone);
	graph::LinkHandle dangling;
	graph::AddLinkUnchecked(g, Out(g, b), goneIn, &dangling);
	// Reversed direction, and a second link into an occupied input.
	graph::LinkHandle reversed, second;
	const graph::NodeHandle c = AddMath(g);
	graph::AddLinkUnchecked(g, In(g, c, 1), Out(g, a), &reversed);
	graph::AddLinkUnchecked(g, Out(g, a), In(g, b), &second);
	count = graph::Validate(g, issues, 8);
	REQUIRE(count == 3);
	bool sawDangling = false, sawReversed = false, sawOccupied = false;

	for (u32 i = 0; i < count; ++i)
	{
		sawDangling |= issues[i].m_Error == graph::Error::DANGLING_LINK && issues[i].m_Link == dangling;
		sawReversed |= issues[i].m_Error == graph::Error::DIRECTION_MISMATCH && issues[i].m_Link == reversed;
		sawOccupied |= issues[i].m_Error == graph::Error::INPUT_OCCUPIED && issues[i].m_Node == b;
	}

	CHECK((sawDangling && sawReversed && sawOccupied));
	// Capacity smaller than the issue count: the count is still the total.
	CHECK(graph::Validate(g, issues, 1) == 3);
	graph::RemoveLink(g, dangling);
	graph::RemoveLink(g, reversed);
	graph::RemoveLink(g, second);
	CHECK(graph::Validate(g, nullptr, 0) == 0);

	// Tightened type rules turn an existing link into a type mismatch.
	const graph::SocketTypeID colorOut[] = { COLOR };
	const graph::SocketTypeID vec3In[] = { VEC3 };
	graph::NodeHandle colorNode, vecNode;
	graph::AddNode(g, { .m_OutputTypes = colorOut }, &colorNode);
	graph::AddNode(g, { .m_InputTypes = vec3In }, &vecNode);
	REQUIRE(graph::AddLink(g, Out(g, colorNode), In(g, vecNode), nullptr) == graph::Error::NONE);
	graph::SetTypeRules(g, graph::MakeTypeRules(TYPE_COUNT));
	count = graph::Validate(g, issues, 8);
	CHECK((count == 1 && issues[0].m_Error == graph::Error::TYPE_MISMATCH));
}

TEST_CASE("WithoutHistorySlotsAreReusedAtOnce")
{
	graph::Graph g = MakeGraph(true, false);
	const GraphGuard gGuard(g);
	const graph::NodeHandle a = AddMath(g);
	const graph::NodeHandle b = AddMath(g);
	REQUIRE(Link(g, a, b) == graph::Error::NONE);
	CHECK((!graph::CanUndo(g) && graph::Undo(g) == graph::Error::NOTHING_TO_UNDO));
	REQUIRE(graph::RemoveNode(g, a) == graph::Error::NONE);
	CHECK((graph::LinkCount(g) == 0 && graph::NodeCount(g) == 1));
	const graph::NodeHandle again = AddMath(g);
	CHECK((graph::IsValid(g, again) && !graph::IsValid(g, a) && again != a));
}

TEST_CASE("TablesGrowAndKeepHandles")
{
	graph::Graph g = MakeGraph(true, true, 1);
	const GraphGuard gGuard(g);
	std::vector<graph::NodeHandle> nodes = BuildRandomDag(g, 2000, 99);
	CHECK((graph::NodeCount(g) == 2000 && graph::SocketCount(g) == 6000));

	for (u32 i = 0; i < nodes.size(); i += 97)
	{
		graph::NodeRecord record;
		CHECK((graph::FindNodeRecord(g, nodes[i], &record) == graph::Error::NONE && record.m_Type == i));
	}

	std::span<const graph::NodeHandle> order;
	REQUIRE(graph::TopologicalOrder(g, &order) == graph::Error::NONE);
	CHECK(IsTopologicalOrder(g, order));
	CHECK(graph::Validate(g, nullptr, 0) == 0);
}

TEST_CASE("AddNodeWithManySocketsKeepsCreationOrder")
{
	// A node with thousands of sockets must append them in O(1) each, in creation order (inputs, then outputs).
	constexpr u32 SOCKETS_PER_DIRECTION = 3000;
	graph::Graph g = MakeGraph(true, true, 1);
	const GraphGuard gGuard(g);
	const std::vector<graph::SocketTypeID> inputs(SOCKETS_PER_DIRECTION, FLOAT);
	const std::vector<graph::SocketTypeID> outputs(SOCKETS_PER_DIRECTION, VEC3);
	graph::NodeHandle node;
	const graph::NodeDesc desc =
	{
		.m_Type = 1,
		.m_InputTypes = inputs,
		.m_OutputTypes = outputs,
	};

	REQUIRE(graph::AddNode(g, desc, &node) == graph::Error::NONE);
	CHECK(graph::SocketCount(g) == SOCKETS_PER_DIRECTION * 2);

	for (const u32 position : { 0u, 1u, 1499u, SOCKETS_PER_DIRECTION - 1 })
	{
		graph::SocketRecord record;
		const graph::SocketHandle in = graph::FindSocket(g, node, graph::Direction::INPUT, position);
		REQUIRE(graph::FindSocketRecord(g, in, &record) == graph::Error::NONE);
		CHECK((record.m_Type == FLOAT && record.m_Position == position));
		const graph::SocketHandle out = graph::FindSocket(g, node, graph::Direction::OUTPUT, position);
		REQUIRE(graph::FindSocketRecord(g, out, &record) == graph::Error::NONE);
		CHECK((record.m_Type == VEC3 && record.m_Position == position));
	}

	// The per-node list is still consistent after an undo / redo round trip.
	const auto checkOrder = [&](bool isPresent)
	{
		CHECK(graph::NodeCount(g) == (isPresent ? 1u : 0u));
		CHECK(graph::SocketCount(g) == (isPresent ? SOCKETS_PER_DIRECTION * 2 : 0u));
		CHECK(graph::Validate(g, nullptr, 0) == 0);

		if (!isPresent)
		{
			return;
		}

		for (const graph::Direction direction : { graph::Direction::INPUT, graph::Direction::OUTPUT })
		{
			for (u32 position = 0; position < SOCKETS_PER_DIRECTION; ++position)
			{
				graph::SocketRecord record;
				const graph::SocketHandle socket = graph::FindSocket(g, node, direction, position);
				REQUIRE(graph::FindSocketRecord(g, socket, &record) == graph::Error::NONE);
				REQUIRE(record.m_Position == position);
				REQUIRE(record.m_Type == (direction == graph::Direction::INPUT ? FLOAT : VEC3));
			}
		}
	};

	checkOrder(true);
	REQUIRE(graph::Undo(g) == graph::Error::NONE);
	checkOrder(false);
	REQUIRE(graph::Redo(g) == graph::Error::NONE);
	checkOrder(true);
}

// What a graph that lost rows must still answer. A graph that lost rows (nodes with their sockets and links, then single
// links) keeps holes in its tables, and the List queries, the topological order and Validate walk only the rows in use. Each
// answer is checked against a plain walk over every slot, written here from the public columns.
namespace
{
	// A plain walk: the slots of a table that are in use, ascending.
	std::vector<u32> LiveSlotsByScan(const core::SlotTable& slots)
	{
		std::vector<u32> result;

		for (u32 slot = 0; slot < slots.m_Capacity; ++slot)
		{
			if (core::IsSlotInUse(slots, slot))
			{
				result.push_back(slot);
			}
		}

		return result;
	}

	template <typename Handles>
	std::vector<u32> SlotsOf(const Handles& handles)
	{
		std::vector<u32> result;

		for (const auto handle : handles)
		{
			result.push_back(handle.m_Index);
		}

		return result;
	}

	// Kahn's algorithm over the live rows with the ready nodes taken smallest slot first: the order the library documents.
	std::vector<u32> ReferenceTopologicalOrder
	(
		const graph::Graph& g,
		const std::vector<u32>& nodeSlots,
		const std::vector<u32>& linkSlots
	)
	{
		std::vector<std::vector<u32>> successors(g.m_Nodes.m_Pool.m_Slots.m_Capacity);
		std::vector<u32> inDegree(g.m_Nodes.m_Pool.m_Slots.m_Capacity, 0);

		for (const u32 link : linkSlots)
		{
			const u32 fromNode = g.m_Sockets.m_Node[g.m_Links.m_FromSocket[link].m_Index].m_Index;
			const u32 toNode = g.m_Sockets.m_Node[g.m_Links.m_ToSocket[link].m_Index].m_Index;
			successors[fromNode].push_back(toNode);
			++inDegree[toNode];
		}

		std::priority_queue<u32, std::vector<u32>, std::greater<u32>> ready;

		for (const u32 node : nodeSlots)
		{
			if (inDegree[node] == 0)
			{
				ready.push(node);
			}
		}

		std::vector<u32> order;

		while (!ready.empty())
		{
			const u32 node = ready.top();
			ready.pop();
			order.push_back(node);

			for (const u32 next : successors[node])
			{
				if (--inDegree[next] == 0)
				{
					ready.push(next);
				}
			}
		}

		return order;
	}

	struct ExpectedIssue
	{
		graph::Error m_Error;
		u32 m_Index; // a link slot for DIRECTION_MISMATCH, a node slot for INPUT_OCCUPIED
	};

	// Validate reports the wrong-direction links by link slot, then the inputs that hold two links by socket slot.
	std::vector<ExpectedIssue> ReferenceIssues
	(
		const graph::Graph& g,
		const std::vector<u32>& socketSlots,
		const std::vector<u32>& linkSlots
	)
	{
		std::vector<ExpectedIssue> issues;
		std::vector<u32> linksIntoSocket(g.m_Sockets.m_Pool.m_Slots.m_Capacity, 0);

		for (const u32 link : linkSlots)
		{
			const u32 from = g.m_Links.m_FromSocket[link].m_Index;
			const u32 to = g.m_Links.m_ToSocket[link].m_Index;
			++linksIntoSocket[to];

			if (g.m_Sockets.m_Direction[from] != graph::Direction::OUTPUT ||
				g.m_Sockets.m_Direction[to] != graph::Direction::INPUT)
			{
				issues.push_back({ .m_Error = graph::Error::DIRECTION_MISMATCH, .m_Index = link });
			}
		}

		for (const u32 socket : socketSlots)
		{
			if (linksIntoSocket[socket] > 1)
			{
				issues.push_back({ .m_Error = graph::Error::INPUT_OCCUPIED, .m_Index = g.m_Sockets.m_Node[socket].m_Index });
			}
		}

		return issues;
	}

	void CheckQueriesOnAHoledGraph(u32 nodeCount)
	{
		constexpr u32 NODE_REMOVE_STEP = 3; // every third node goes
		constexpr u32 LINK_REMOVE_STEP = 4; // then every fourth link of the rest
		constexpr u32 DEFECT_SPAN = 2; // a defect joins two nodes with the removed one between them
		constexpr u32 FIRST_SOURCE_BACK = 1; // sources of the two links into the crowded input: nodes that stay (not 0 mod 3)
		constexpr u32 SECOND_SOURCE_BACK = 4;
		constexpr u32 DEFECT_GAP = 9; // the node whose input two links share lies this far after the first
		constexpr u32 LOW_DEFECT_NODE = 11; // a node that stays: 11 % 3 == 2, and node 12 goes
		constexpr u32 HIGH_DEFECT_DISTANCE = 30; // from the end of the chain

		// tables of exactly nodeCount slots: the last bitset word is partial
		graph::Graph g = MakeGraph(true, false, nodeCount);

		const GraphGuard gGuard(g);
		std::vector<graph::NodeHandle> nodes;

		for (u32 i = 0; i < nodeCount; ++i)
		{
			nodes.push_back(AddMath(g));
			REQUIRE(graph::IsValid(g, nodes.back()));

			if (i > 0)
			{
				REQUIRE(Link(g, nodes[i - 1], nodes[i]) == graph::Error::NONE);
			}
		}

		// Defects that Validate must report, one set in the low slots and one in the high slots (past slot 4096 in a big
		// graph). Both sit on nodes that stay, between two nodes with a removed one between them, so no cycle appears.
		std::vector<graph::LinkHandle> defects;
		u32 highDefectNode = nodeCount - HIGH_DEFECT_DISTANCE;

		while (highDefectNode % NODE_REMOVE_STEP != 2)
		{
			++highDefectNode;
		}

		for (const u32 first : { LOW_DEFECT_NODE, highDefectNode })
		{
			REQUIRE(first + DEFECT_GAP < nodeCount);
			graph::LinkHandle link;
			// a link from an input socket to an output socket: wrong direction
			REQUIRE
			(
				graph::AddLinkUnchecked(g, In(g, nodes[first + DEFECT_SPAN], 1), Out(g, nodes[first]), &link) ==
				graph::Error::NONE
			);

			defects.push_back(link);
			// two links into one input
			const graph::SocketHandle crowdedInput = In(g, nodes[first + DEFECT_GAP], 1);
			REQUIRE
			(
				graph::AddLinkUnchecked(g, Out(g, nodes[first + DEFECT_GAP - FIRST_SOURCE_BACK]), crowdedInput, &link) ==
				graph::Error::NONE
			);

			defects.push_back(link);
			REQUIRE
			(
				graph::AddLinkUnchecked(g, Out(g, nodes[first + DEFECT_GAP - SECOND_SOURCE_BACK]), crowdedInput, &link) ==
				graph::Error::NONE
			);

			defects.push_back(link);
		}

		for (u32 i = 0; i < nodeCount; i += NODE_REMOVE_STEP)
		{
			REQUIRE(graph::RemoveNode(g, nodes[i]) == graph::Error::NONE);
		}

		std::vector<graph::LinkHandle> links;
		graph::ListLinks(g, links);

		for (size_t i = 0; i < links.size(); i += LINK_REMOVE_STEP)
		{
			if (std::find(defects.begin(), defects.end(), links[i]) == defects.end())
			{
				REQUIRE(graph::RemoveLink(g, links[i]) == graph::Error::NONE);
			}
		}

		std::vector<graph::NodeHandle> listedNodes;
		std::vector<graph::SocketHandle> listedSockets;
		std::vector<graph::LinkHandle> listedLinks;
		graph::ListNodes(g, listedNodes);
		graph::ListSockets(g, listedSockets);
		graph::ListLinks(g, listedLinks);
		core::Array<graph::LinkHandle> listedLinkArray(core::CrtHeapAllocator());
		REQUIRE(graph::ListLinks(g, listedLinkArray));

		const std::vector<u32> nodeSlots = LiveSlotsByScan(g.m_Nodes.m_Pool.m_Slots);
		const std::vector<u32> socketSlots = LiveSlotsByScan(g.m_Sockets.m_Pool.m_Slots);
		const std::vector<u32> linkSlots = LiveSlotsByScan(g.m_Links.m_Pool.m_Slots);
		CHECK(nodeSlots.size() < g.m_Nodes.m_Pool.m_Slots.m_Capacity); // there are holes
		CHECK(linkSlots.size() < g.m_Links.m_Pool.m_Slots.m_Capacity);
		CHECK(SlotsOf(listedNodes) == nodeSlots);
		CHECK(SlotsOf(listedSockets) == socketSlots);
		CHECK(SlotsOf(listedLinks) == linkSlots);
		CHECK(SlotsOf(std::span<const graph::LinkHandle>(core::AsSpan(listedLinkArray))) == linkSlots);

		// the topological order is the reference order, node by node
		std::span<const graph::NodeHandle> order;
		CHECK(graph::TopologicalOrder(g, &order) == graph::Error::NONE);
		CHECK(SlotsOf(order) == ReferenceTopologicalOrder(g, nodeSlots, linkSlots));

		// Validate finds the defects, in the order of the walk: wrong-direction links by link slot, crowded inputs by socket
		// slot
		const std::vector<ExpectedIssue> expected = ReferenceIssues(g, socketSlots, linkSlots);
		constexpr u32 EXPECTED_ISSUE_COUNT = 4; // two defect sets, each one wrong direction and one crowded input
		REQUIRE(expected.size() == EXPECTED_ISSUE_COUNT);
		std::vector<graph::ValidationIssue> issues(EXPECTED_ISSUE_COUNT + 2);
		const u32 issueCount = graph::Validate(g, issues.data(), static_cast<u32>(issues.size()));
		REQUIRE(issueCount == EXPECTED_ISSUE_COUNT);

		for (u32 i = 0; i < issueCount; ++i)
		{
			CAPTURE(i);
			CHECK(issues[i].m_Error == expected[i].m_Error);
			const u32 reported =
				expected[i].m_Error == graph::Error::DIRECTION_MISMATCH ? issues[i].m_Link.m_Index : issues[i].m_Node.m_Index;
			CHECK(reported == expected[i].m_Index);
		}
	}
} // namespace

TEST_CASE("ListQueriesSkipHolesInAscendingSlotOrder")
{
	CheckQueriesOnAHoledGraph(200);
}

// Past slot 4096 the live bitset has a second summary word, and 4300 slots end in a partial word of 12 bits.
TEST_CASE("ListQueriesSkipHolesAcrossTheSummaryWordBoundary")
{
	constexpr u32 NODE_COUNT = 4300; // 4300 = 67 * 64 + 12
	CheckQueriesOnAHoledGraph(NODE_COUNT);
}
