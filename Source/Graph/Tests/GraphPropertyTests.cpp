// Source/Graph/Tests/GraphPropertyTests.cpp
// Property-based invariants of the graph.
//
// How it works:
//   - A seeded generator drives random AddNode, RemoveNode, AddSocket, AddLink, RemoveLink, Undo / Redo and TopologicalLevels.
//   - A small step limit makes the history prune as well.
//   - Same seeds, same run.
//
// Checked after every step:
//   - The graph is a strict DAG: a cycle-forming link is refused and changes nothing.
//   - No handle dangles.
//   - Every live link joins an OUTPUT socket to an INPUT socket of live nodes.
//   - Every link goes from a lower level to a higher one.
//   - The live counts of the tables equal what the slot bookkeeping and the list queries say.

#include <vector>

#include "doctest/doctest.h"

#include "Core/SlotTable.h"
#include "Graph/Graph.h"

namespace
{

	constexpr u32 SEQUENCE_COUNT = 1000;
	constexpr u32 OPERATIONS_PER_SEQUENCE = 40;
	constexpr u64 SEED_BASE = 0x9e3779b97f4a7c15ull;
	constexpr u32 TYPE_COUNT = 2;
	constexpr u32 SOCKETS_PER_NODE_LIMIT = 3;
	constexpr u32 NODE_LIMIT = 10; // nodes stay few so the per-step checks stay cheap
	constexpr u32 OPERATION_TYPE_COUNT = 10;
	constexpr u32 PRUNING_STEP_LIMIT = 6;
	constexpr u32 UNDO_ONE_IN_N = 4; // of the undo / redo operations, one in four redoes

	// splitmix64: one seed, the same sequence on every platform.
	struct SplitMix
	{
		u64 m_State = 0;

		u64 Next()
		{
			m_State += SEED_BASE;
			u64 mixed = m_State;
			mixed = (mixed ^ (mixed >> 30)) * 0xbf58476d1ce4e5b9ull;
			mixed = (mixed ^ (mixed >> 27)) * 0x94d049bb133111ebull;

			return mixed ^ (mixed >> 31);
		}

		u32 Below(u32 limit)
		{
			return static_cast<u32>(Next() % limit);
		}
	};

	// One sequence: the graph, the generator and how often each outcome happened.
	struct Fixture
	{
		graph::Graph m_Graph;
		SplitMix m_Random;
		u32 m_CycleRefusals = 0;
		u32 m_LinksMade = 0;
	};

	u32 CountInUse(const core::SlotTable& slots)
	{
		u32 count = 0;

		for (u32 slot = 0; slot < slots.m_Capacity; ++slot)
		{
			count += core::IsSlotInUse(slots, slot) ? 1 : 0;
		}

		return count;
	}

	// The live counts agree: the slot bookkeeping, the Count queries and the List queries.
	void CheckCounts(graph::Graph& g)
	{
		std::vector<graph::NodeHandle> nodes;
		std::vector<graph::SocketHandle> sockets;
		std::vector<graph::LinkHandle> links;
		graph::ListNodes(g, nodes);
		graph::ListSockets(g, sockets);
		graph::ListLinks(g, links);
		CHECK(nodes.size() == graph::NodeCount(g));
		CHECK(sockets.size() == graph::SocketCount(g));
		CHECK(links.size() == graph::LinkCount(g));
		CHECK(graph::NodeCount(g) == CountInUse(g.m_Nodes.m_Pool.m_Slots));
		CHECK(graph::SocketCount(g) == CountInUse(g.m_Sockets.m_Pool.m_Slots));
		CHECK(graph::LinkCount(g) == CountInUse(g.m_Links.m_Pool.m_Slots));
	}

	// Every live socket sits on a live node, and every live link joins live sockets of the right directions.
	void CheckHandles(graph::Graph& g)
	{
		std::vector<graph::SocketHandle> sockets;
		std::vector<graph::LinkHandle> links;
		graph::ListSockets(g, sockets);
		graph::ListLinks(g, links);

		for (const graph::SocketHandle socket : sockets)
		{
			graph::SocketRecord record;
			REQUIRE(graph::FindSocketRecord(g, socket, &record) == graph::Error::NONE);
			CHECK(graph::IsValid(g, record.m_Node));
		}

		for (const graph::LinkHandle link : links)
		{
			graph::LinkRecord record;
			graph::SocketRecord from;
			graph::SocketRecord to;
			REQUIRE(graph::FindLinkRecord(g, link, &record) == graph::Error::NONE);
			REQUIRE(graph::FindSocketRecord(g, record.m_FromSocket, &from) == graph::Error::NONE);
			REQUIRE(graph::FindSocketRecord(g, record.m_ToSocket, &to) == graph::Error::NONE);
			CHECK(from.m_Direction == graph::Direction::OUTPUT);
			CHECK(to.m_Direction == graph::Direction::INPUT);
			CHECK(graph::IsValid(g, from.m_Node));
			CHECK(graph::IsValid(g, to.m_Node));
		}
	}

	// Fills the level of every listed node by slot index; each live handle must appear exactly once (no repeat, no stale one).
	void CollectLevels(graph::Graph& g, const graph::NodeLevels& levels, std::vector<u32>& levelOfSlot)
	{
		for (u32 level = 0; level < graph::LevelCount(levels); ++level)
		{
			for (u32 i = levels.m_LevelStart[level]; i < levels.m_LevelStart[level + 1]; ++i)
			{
				const graph::NodeHandle node = levels.m_Nodes[i];
				CHECK(graph::IsValid(g, node));
				REQUIRE(node.m_Index < levelOfSlot.size());
				CHECK(levelOfSlot[node.m_Index] == ~0u); // not listed twice
				levelOfSlot[node.m_Index] = level;
			}
		}

		std::vector<graph::NodeHandle> live;
		graph::ListNodes(g, live);

		for (const graph::NodeHandle node : live)
		{
			CHECK(levelOfSlot[node.m_Index] != ~0u); // not omitted
		}
	}

	// The level of every live node by slot index; every link goes to a strictly higher level.
	void CheckLevels(graph::Graph& g)
	{
		graph::NodeLevels levels;
		REQUIRE(graph::TopologicalLevels(g, &levels) == graph::Error::NONE); // NONE: no cycle
		std::vector<u32> levelOfSlot(g.m_Nodes.m_Pool.m_Slots.m_Capacity, ~0u);
		CollectLevels(g, levels, levelOfSlot);
		CHECK(levels.m_Nodes.size() == graph::NodeCount(g));
		std::vector<graph::LinkHandle> links;
		graph::ListLinks(g, links);

		for (const graph::LinkHandle link : links)
		{
			graph::LinkRecord record;
			graph::SocketRecord from;
			graph::SocketRecord to;
			REQUIRE(graph::FindLinkRecord(g, link, &record) == graph::Error::NONE);
			REQUIRE(graph::FindSocketRecord(g, record.m_FromSocket, &from) == graph::Error::NONE);
			REQUIRE(graph::FindSocketRecord(g, record.m_ToSocket, &to) == graph::Error::NONE);
			CHECK(levelOfSlot[from.m_Node.m_Index] < levelOfSlot[to.m_Node.m_Index]);
		}
	}

	void CheckInvariants(graph::Graph& g)
	{
		// dangling, direction, type, input and cycle issues
		CHECK(graph::Validate(g, nullptr, 0) == 0);

		CheckCounts(g);
		CheckHandles(g);
		CheckLevels(g);
	}

	void AddRandomNode(Fixture& fixture)
	{
		graph::Graph& g = fixture.m_Graph;

		if (graph::NodeCount(g) >= NODE_LIMIT)
		{
			return;
		}

		graph::SocketTypeID inputs[SOCKETS_PER_NODE_LIMIT] = {};
		graph::SocketTypeID outputs[SOCKETS_PER_NODE_LIMIT] = {};
		const u32 inputCount = fixture.m_Random.Below(SOCKETS_PER_NODE_LIMIT);
		const u32 outputCount = fixture.m_Random.Below(SOCKETS_PER_NODE_LIMIT);

		for (u32 i = 0; i < SOCKETS_PER_NODE_LIMIT; ++i)
		{
			inputs[i] = static_cast<graph::SocketTypeID>(fixture.m_Random.Below(TYPE_COUNT));
			outputs[i] = static_cast<graph::SocketTypeID>(fixture.m_Random.Below(TYPE_COUNT));
		}

		const graph::NodeDesc desc =
		{
			.m_Type = fixture.m_Random.Below(TYPE_COUNT),
			.m_Parameter = 0.0f,
			.m_InputTypes = { inputs, inputCount },
			.m_OutputTypes = { outputs, outputCount },
		};

		graph::NodeHandle node;
		REQUIRE(graph::AddNode(g, desc, &node) == graph::Error::NONE);
		CHECK(graph::IsValid(g, node));
	}

	void RemoveRandomNode(Fixture& fixture)
	{
		std::vector<graph::NodeHandle> nodes;
		graph::ListNodes(fixture.m_Graph, nodes);

		if (nodes.empty())
		{
			return;
		}

		const graph::NodeHandle node = nodes[fixture.m_Random.Below(static_cast<u32>(nodes.size()))];
		REQUIRE(graph::RemoveNode(fixture.m_Graph, node) == graph::Error::NONE);
		CHECK(!graph::IsValid(fixture.m_Graph, node)); // the handle is stale for good
		CHECK(graph::RemoveNode(fixture.m_Graph, node) == graph::Error::STALE_HANDLE);
	}

	void AddRandomSocket(Fixture& fixture)
	{
		std::vector<graph::NodeHandle> nodes;
		graph::ListNodes(fixture.m_Graph, nodes);

		if (nodes.empty())
		{
			return;
		}

		const graph::NodeHandle node = nodes[fixture.m_Random.Below(static_cast<u32>(nodes.size()))];
		const graph::Direction direction = fixture.m_Random.Below(2) == 0 ? graph::Direction::INPUT : graph::Direction::OUTPUT;
		const auto type = static_cast<graph::SocketTypeID>(fixture.m_Random.Below(TYPE_COUNT));
		graph::SocketHandle socket;
		REQUIRE(graph::AddSocket(fixture.m_Graph, node, direction, type, &socket) == graph::Error::NONE);
		CHECK(graph::IsValid(fixture.m_Graph, socket));
	}

	// Links two random sockets (any directions and types, so refusals happen too). A refusal changes nothing, and the
	// answer of AddLink is the one CanLink gave.
	void ConnectRandomly(Fixture& fixture)
	{
		graph::Graph& g = fixture.m_Graph;
		std::vector<graph::SocketHandle> sockets;
		graph::ListSockets(g, sockets);

		if (sockets.empty())
		{
			return;
		}

		const graph::SocketHandle from = sockets[fixture.m_Random.Below(static_cast<u32>(sockets.size()))];
		const graph::SocketHandle to = sockets[fixture.m_Random.Below(static_cast<u32>(sockets.size()))];
		const u32 linksBefore = graph::LinkCount(g);
		const graph::Error expected = graph::CanLink(g, from, to);
		graph::LinkHandle link;
		const graph::Error result = graph::AddLink(g, from, to, &link);
		CHECK(result == expected);
		fixture.m_CycleRefusals += result == graph::Error::CYCLE ? 1 : 0;
		fixture.m_LinksMade += result == graph::Error::NONE ? 1 : 0;
		CHECK(graph::LinkCount(g) == linksBefore + (result == graph::Error::NONE ? 1 : 0));
	}

	void DisconnectRandomly(Fixture& fixture)
	{
		std::vector<graph::LinkHandle> links;
		graph::ListLinks(fixture.m_Graph, links);

		if (links.empty())
		{
			return;
		}

		const graph::LinkHandle link = links[fixture.m_Random.Below(static_cast<u32>(links.size()))];
		REQUIRE(graph::RemoveLink(fixture.m_Graph, link) == graph::Error::NONE);
		CHECK(!graph::IsValid(fixture.m_Graph, link));
	}

	// Undo or redo: either the step is there and the call works, or the error names why not.
	void WalkHistory(Fixture& fixture)
	{
		graph::Graph& g = fixture.m_Graph;
		const bool isRedo = fixture.m_Random.Below(UNDO_ONE_IN_N) == 0;
		const bool isPossible = isRedo ? graph::CanRedo(g) : graph::CanUndo(g);
		const graph::Error empty = isRedo ? graph::Error::NOTHING_TO_REDO : graph::Error::NOTHING_TO_UNDO;
		const graph::Error result = isRedo ? graph::Redo(g) : graph::Undo(g);
		CHECK(result == (isPossible ? graph::Error::NONE : empty));
	}

	void Step(Fixture& fixture)
	{
		switch (fixture.m_Random.Below(OPERATION_TYPE_COUNT))
		{
			case 0:
			case 1: AddRandomNode(fixture); break;
			case 2: RemoveRandomNode(fixture); break;
			case 3: AddRandomSocket(fixture); break;
			case 4:
			case 5:
			case 6: ConnectRandomly(fixture); break;
			case 7: DisconnectRandomly(fixture); break;
			case 8: WalkHistory(fixture); break;
			default: break; // only the levels check below
		}

		CheckInvariants(fixture.m_Graph);
	}

	// Runs one sequence and adds its outcome counts to the totals.
	void RunSequence(u32 sequence, u32& cycleRefusals, u32& linksMade)
	{
		graph::GraphDesc desc;
		desc.m_NodeCapacity = 4;
		desc.m_SocketCapacity = 4;
		desc.m_LinkCapacity = 4;
		desc.m_TypeRules = graph::MakeTypeRules(TYPE_COUNT, true);
		Fixture fixture =
		{
			.m_Graph = graph::CreateGraph(desc),
			.m_Random = {},
			.m_CycleRefusals = 0,
			.m_LinksMade = 0,
		};

		fixture.m_Random.m_State = SEED_BASE * (sequence + 1);
		undo::SetStepLimit(fixture.m_Graph.m_History, PRUNING_STEP_LIMIT);

		for (u32 operation = 0; operation < OPERATIONS_PER_SEQUENCE; ++operation)
		{
			Step(fixture);
		}

		cycleRefusals += fixture.m_CycleRefusals;
		linksMade += fixture.m_LinksMade;
		graph::DestroyGraph(fixture.m_Graph);
	}
} // namespace

TEST_CASE("RandomGraphEditsKeepTheGraphAnAcyclicConsistentDag")
{
	u32 cycleRefusals = 0;
	u32 linksMade = 0;

	for (u32 sequence = 0; sequence < SEQUENCE_COUNT; ++sequence)
	{
		RunSequence(sequence, cycleRefusals, linksMade);
	}

	// the generator reaches the cases the invariants guard: links get made, and cycle-forming ones get refused
	CHECK(linksMade > 0);
	CHECK(cycleRefusals > 0);
}
