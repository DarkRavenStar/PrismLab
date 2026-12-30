// Source/Graph/Bench/GraphBench.cpp
// EngineGraphBench: insert, delete, validate and topological sort of layered DAGs (1k/10k/100k nodes) on the graph tables.
//
// Usage: EngineGraphBench [--repeat N] [--sizes 1000,10000,100000] [--only operations|listing|adjacency]
// Each cell is the best of N runs (default 5) on a freshly built graph. Not a CTest test; build it in Release.
// Without --only all three sections run, one after the other.
// What it measures, per size (nodes arranged in layers of LAYER_WIDTH, 2 inputs and 1 output per node):
//   insert   AddNode + two AddLink per node (each AddLink includes its CanLink cycle check), history on.
//   topo     a cold TopologicalOrder (one Kahn rebuild of the cache).
//   validate Validate right after one more node was added, so it pays the Kahn pass itself (no cache read).
//   delete   RemoveNode for DELETE_PERCENT of the nodes, each with its links (seeded shuffle), history on.
// It also checks the results (no validation issues, all nodes ordered) and stops with WRONG RESULT when one is not right.
//
// Section "listing": does listing a graph with many removed rows cost its slot capacity or its live count?
//   - ListNodes / ListSockets / ListLinks visit the live slots through the live bitset (core::ForEachLiveSlot).
//   - A graph that grew to N nodes and lost DEAD_PERCENT of them keeps the capacity of N, so most of its slots are dead.
//
// Listing graphs, each table is listed in both:
//   - "dense": built with only the surviving node count, so capacity is about the live count.
//   - "dead": N nodes created, DEAD_PERCENT removed.
//
// Listing columns, two per table:
//   - "scan" is the library's List function.
//   - "bitset" is a loop over core::NextLiveSlot.
//   - Both skip 64 dead slots per zero word.
//   - ns/live = time of one listing / live rows.
//
// Section "adjacency": what does it cost to follow the intrusive slot-index chains of the links?
//   - It walks every node -> its sockets -> the links leaving each socket (the public columns, as the library does).
//
// Adjacency graphs:
//   - "added": links were added in layer order, so links of a node sit close together in the link table.
//   - "shuffled": links were added in a seeded shuffle, so each hop of a chain lands on a random row.
//   - ns/link = time of one walk / links.
//
// Both sections:
//   - They build with the history off and with AddLinkUnchecked.
//   - So the build is cheap and the link order is exactly the order of the edge list.
//   - Their results are checked (counts, checksum). A wrong one stops the run.

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <span>
#include <utility>
#include <vector>

#include "Core/SlotTable.h"
#include "Graph/Bench/BenchSupport.h"
#include "Graph/Graph.h"

namespace
{
	constexpr u32 LAYER_WIDTH = 100; // nodes per layer; links only go from layer L-1 to layer L
	constexpr u32 DELETE_PERCENT = 10; // share of nodes removed in the delete measurement
	constexpr u32 SEED = 0x2545f491u; // fixed: every run deletes the same nodes
	constexpr u32 DEFAULT_REPEAT = 5;
	constexpr graph::SocketTypeID FLOAT = 0;
	constexpr graph::SocketTypeID INPUTS[] = { FLOAT, FLOAT };
	constexpr graph::SocketTypeID OUTPUTS[] = { FLOAT };

	// The four measured operations; also the column order of the result arrays.
	enum class Operation : u8
	{
		INSERT,
		DELETE,
		VALIDATE,
		TOPO,
		COUNT,
	};

	constexpr const char* OPERATION_NAMES[] = { "insert", "delete", "validate", "topo" };

	using Clock = std::chrono::steady_clock;

	f64 MillisecondsSince(Clock::time_point start)
	{
		return std::chrono::duration<f64, std::milli>(Clock::now() - start).count();
	}

	// xorshift32: a fixed generator, so every run and every compiler deletes the same nodes.
	u32 NextRandom(u32& state)
	{
		state ^= state << 13;
		state ^= state >> 17;
		state ^= state << 5;

		return state;
	}

	// Seeded Fisher-Yates over node positions; the first `count` entries are the nodes to delete.
	std::vector<u32> PickNodesToRemove(u32 nodeCount, u32 count)
	{
		std::vector<u32> positions(nodeCount);

		for (u32 i = 0; i < nodeCount; ++i)
		{
			positions[i] = i;
		}

		u32 state = SEED;

		for (u32 i = nodeCount; i > 1; --i)
		{
			const u32 j = NextRandom(state) % i;
			const u32 swapped = positions[i - 1];
			positions[i - 1] = positions[j];
			positions[j] = swapped;
		}

		positions.resize(count);

		return positions;
	}

	graph::SocketHandle OutputSocket(const graph::Graph& g, graph::NodeHandle n)
	{
		return graph::FindSocket(g, n, graph::Direction::OUTPUT, 0);
	}

	graph::SocketHandle InputSocket(const graph::Graph& g, graph::NodeHandle n, u32 position)
	{
		return graph::FindSocket(g, n, graph::Direction::INPUT, position);
	}

	// One run of the four measurements.
	void RunOnce(u32 nodeCount, f64 (&ms)[static_cast<u32>(Operation::COUNT)])
	{
		graph::GraphDesc desc;
		desc.m_TypeRules = graph::MakeTypeRules(1);
		graph::Graph g = graph::CreateGraph(desc);
		std::vector<graph::NodeHandle> nodes(nodeCount);

		// Insert: nodes layer by layer, each input linked to a node of the previous layer (about 2 links per node).
		Clock::time_point start = Clock::now();

		for (u32 i = 0; i < nodeCount; ++i)
		{
			graph::AddNode
			(
				g,
				{
					.m_Type = i,
					.m_InputTypes = INPUTS,
					.m_OutputTypes = OUTPUTS,
				},
				&nodes[i]
			);

			if (i >= LAYER_WIDTH)
			{
				const u32 layerStart = i - i % LAYER_WIDTH;
				const u32 column = i % LAYER_WIDTH;
				const u32 firstSource = layerStart - LAYER_WIDTH + column;
				const u32 secondSource = layerStart - LAYER_WIDTH + (column * 7 + 3) % LAYER_WIDTH;
				graph::AddLink(g, OutputSocket(g, nodes[firstSource]), InputSocket(g, nodes[i], 0), nullptr);

				graph::AddLink(g, OutputSocket(g, nodes[secondSource]), InputSocket(g, nodes[i], 1), nullptr);
			}
		}

		ms[static_cast<u32>(Operation::INSERT)] = MillisecondsSince(start);

		// Topo first: a cold rebuild of the cache. Then one isolated node bumps the structure version, so Validate pays
		// for its own cycle check (it runs the same Kahn pass) instead of reading the cache just built.
		start = Clock::now();
		std::span<const graph::NodeHandle> order;
		graph::TopologicalOrder(g, &order);
		const u32 orderedCount = static_cast<u32>(order.size());
		ms[static_cast<u32>(Operation::TOPO)] = MillisecondsSince(start);

		graph::NodeHandle isolated;
		graph::AddNode(g, { .m_Type = nodeCount, .m_OutputTypes = OUTPUTS }, &isolated);
		start = Clock::now();
		const u32 issueCount = graph::Validate(g, nullptr, 0);
		ms[static_cast<u32>(Operation::VALIDATE)] = MillisecondsSince(start);

		if (issueCount != 0 || orderedCount != nodeCount)
		{
			std::fprintf
			(
				stderr,
				"EngineGraphBench: unexpected result (issues %u, ordered %u of %u)\n",
				issueCount,
				orderedCount,
				nodeCount
			);

			std::exit(1);
		}

		const std::vector<u32> removedPositions = PickNodesToRemove(nodeCount, nodeCount * DELETE_PERCENT / 100);

		start = Clock::now();

		for (u32 position : removedPositions)
		{
			graph::RemoveNode(g, nodes[position]);
		}

		ms[static_cast<u32>(Operation::DELETE)] = MillisecondsSince(start);
		graph::DestroyGraph(g);
	}

	// Best of `repeat` runs per operation; each run builds a fresh graph, so no run profits from another's warm tables.
	void Measure(u32 nodeCount, u32 repeat, f64 (&best)[static_cast<u32>(Operation::COUNT)])
	{
		for (f64& cell : best)
		{
			cell = 1e30;
		}

		for (u32 run = 0; run < repeat; ++run)
		{
			f64 ms[static_cast<u32>(Operation::COUNT)] = {};
			RunOnce(nodeCount, ms);

			for (u32 op = 0; op < static_cast<u32>(Operation::COUNT); ++op)
			{
				best[op] = ms[op] < best[op] ? ms[op] : best[op];
			}
		}
	}

	// ---------------------------------------------------------------------------------------------------------------------
	// Sections "listing" and "adjacency".
	// ---------------------------------------------------------------------------------------------------------------------

	constexpr u32 DEAD_PERCENT = 90; // share of the created nodes removed before the "dead" graph is listed
	constexpr u32 PERCENT_TOTAL = 100;
	// the second input of a node comes from column (column * SECOND_SOURCE_STRIDE + SECOND_SOURCE_OFFSET) of the layer before
	constexpr u32 SECOND_SOURCE_STRIDE = 7;
	constexpr u32 SECOND_SOURCE_OFFSET = 3;
	// One timed run repeats the listing or the walk this many times: a listing of a thousand rows is shorter than the
	// resolution of the clock.
	constexpr u32 SECTION_ROUNDS = 20;
	constexpr f64 NANOSECONDS_PER_MILLISECOND = 1e6;
	constexpr f64 NO_RESULT_MS = 1e30;

	void Fail(const char* what)
	{
		std::fprintf(stderr, "EngineGraphBench: WRONG RESULT in %s\n", what);
		std::exit(1);
	}

	// Best of `repeat` runs of `body`, in milliseconds.
	template <typename Body>
	f64 BestMilliseconds(u32 repeat, Body&& body)
	{
		f64 best = NO_RESULT_MS;

		for (u32 run = 0; run < repeat; ++run)
		{
			const Clock::time_point start = Clock::now();
			body();
			best = std::min(best, MillisecondsSince(start));
		}

		return best;
	}

	// One link of the layered DAG: output 0 of node m_FromNode feeds input m_InputPosition of node m_ToNode (node positions).
	struct Edge
	{
		u32 m_FromNode = 0;
		u32 m_ToNode = 0;
		u32 m_InputPosition = 0;
	};

	// The links of the layered DAG of RunOnce, in the order RunOnce adds them (grouped by the node they enter).
	std::vector<Edge> MakeLayeredEdges(u32 nodeCount)
	{
		std::vector<Edge> edges;

		for (u32 i = LAYER_WIDTH; i < nodeCount; ++i)
		{
			const u32 layerStart = i - i % LAYER_WIDTH;
			const u32 column = i % LAYER_WIDTH;
			const u32 secondColumn = (column * SECOND_SOURCE_STRIDE + SECOND_SOURCE_OFFSET) % LAYER_WIDTH;
			edges.push_back
			(
				{
					.m_FromNode = layerStart - LAYER_WIDTH + column,
					.m_ToNode = i,
					.m_InputPosition = 0,
				}
			);

			edges.push_back
			(
				{
					.m_FromNode = layerStart - LAYER_WIDTH + secondColumn,
					.m_ToNode = i,
					.m_InputPosition = 1,
				}
			);
		}

		return edges;
	}

	// Seeded Fisher-Yates: the same shuffled order on every run and every compiler.
	void ShuffleEdges(std::vector<Edge>& edges)
	{
		u32 state = SEED;

		for (u32 i = static_cast<u32>(edges.size()); i > 1; --i)
		{
			std::swap(edges[i - 1], edges[NextRandom(state) % i]);
		}
	}

	struct BuiltGraph
	{
		graph::Graph m_Graph;
		std::vector<graph::NodeHandle> m_Nodes;
	};

	// `nodeCount` nodes (2 inputs, 1 output) and the layered links, added in edge-list order, or in a seeded shuffle of it.
	BuiltGraph BuildLayeredGraph(u32 nodeCount, bool areLinksShuffled)
	{
		graph::GraphDesc desc;
		desc.m_TypeRules = graph::MakeTypeRules(1);
		// no undo rows: a removed row frees its slot at once (the listing case needs dead slots) and the build stays cheap
		desc.m_ShouldRecordHistory = false;
		BuiltGraph built;
		built.m_Graph = graph::CreateGraph(desc);
		built.m_Nodes.resize(nodeCount);

		for (u32 i = 0; i < nodeCount; ++i)
		{
			graph::AddNode
			(
				built.m_Graph,
				{
					.m_Type = i,
					.m_InputTypes = INPUTS,
					.m_OutputTypes = OUTPUTS,
				},
				&built.m_Nodes[i]
			);
		}

		std::vector<Edge> edges = MakeLayeredEdges(nodeCount);

		if (areLinksShuffled)
		{
			ShuffleEdges(edges);
		}

		for (const Edge& edge : edges)
		{
			graph::AddLinkUnchecked
			(
				built.m_Graph,
				OutputSocket(built.m_Graph, built.m_Nodes[edge.m_FromNode]),
				InputSocket(built.m_Graph, built.m_Nodes[edge.m_ToNode], edge.m_InputPosition),
				nullptr
			);
		}

		const bool areNodesComplete = graph::NodeCount(built.m_Graph) == nodeCount;
		const bool areLinksComplete = graph::LinkCount(built.m_Graph) == edges.size();

		if (!areNodesComplete || !areLinksComplete)
		{
			Fail("graph build");
		}

		return built;
	}

	// Handles of the live slots, found with core::NextLiveSlot instead of the library's List function.
	template <typename Item>
	void ListLiveSlots(const core::SlotTable& slots, std::vector<Item>& out)
	{
		out.clear();

		for (u32 slot = core::NextLiveSlot(slots, 0); slot != core::SLOT_INDEX_NONE; slot = core::NextLiveSlot(slots, slot + 1))
		{
			out.push_back(Item{ .m_Index = slot, .m_Generation = core::GetSlotGeneration(slots, slot) });
		}
	}

	// One listing, in milliseconds: the library's List function (m_ScanMs) and the loop over core::NextLiveSlot (m_LiveSlotMs).
	struct ListingRow
	{
		u32 m_SlotCount = 0;
		u32 m_LiveCount = 0;
		f64 m_ScanMs = 0.0;
		f64 m_LiveSlotMs = 0.0;
	};

	template <typename Item, typename LibraryList>
	ListingRow MeasureListing(const core::SlotTable& slots, u32 repeat, LibraryList&& libraryList)
	{
		std::vector<Item> scanned;
		std::vector<Item> traversed;
		ListingRow row = { .m_SlotCount = slots.m_Capacity, .m_LiveCount = slots.m_Count };
		const auto scanRounds = [&]()
		{
			for (u32 round = 0; round < SECTION_ROUNDS; ++round)
			{
				libraryList(scanned);
			}
		};

		const auto liveSlotRounds = [&]()
		{
			for (u32 round = 0; round < SECTION_ROUNDS; ++round)
			{
				ListLiveSlots(slots, traversed);
			}
		};

		row.m_ScanMs = BestMilliseconds(repeat, scanRounds) / SECTION_ROUNDS;
		row.m_LiveSlotMs = BestMilliseconds(repeat, liveSlotRounds) / SECTION_ROUNDS;

		const bool isTraversalEqual = scanned == traversed;
		const bool isCountEqual = scanned.size() == slots.m_Count;

		if (!isTraversalEqual || !isCountEqual)
		{
			Fail("listing");
		}

		return row;
	}

	void PrintListingRow(const char* caseName, const char* tableName, const ListingRow& row)
	{
		const f64 liveCount = row.m_LiveCount ? row.m_LiveCount : 1;
		std::printf
		(
			"%-6s %-8s %9u %9u | %10.4f %10.2f | %10.4f %10.2f\n",
			caseName,
			tableName,
			row.m_SlotCount,
			row.m_LiveCount,
			row.m_ScanMs,
			row.m_ScanMs * NANOSECONDS_PER_MILLISECOND / liveCount,
			row.m_LiveSlotMs,
			row.m_LiveSlotMs * NANOSECONDS_PER_MILLISECOND / liveCount
		);
	}

	void PrintListings(const char* caseName, const graph::Graph& g, u32 repeat)
	{
		PrintListingRow
		(
			caseName,
			"nodes",
			MeasureListing<graph::NodeHandle>
			(
				g.m_Nodes.m_Pool.m_Slots,
				repeat,
				[&](std::vector<graph::NodeHandle>& out)
				{
					graph::ListNodes(g, out);
				}
			)
		);

		PrintListingRow
		(
			caseName,
			"sockets",
			MeasureListing<graph::SocketHandle>
			(
				g.m_Sockets.m_Pool.m_Slots,
				repeat,
				[&](std::vector<graph::SocketHandle>& out)
				{
					graph::ListSockets(g, out);
				}
			)
		);

		PrintListingRow
		(
			caseName,
			"links",
			MeasureListing<graph::LinkHandle>
			(
				g.m_Links.m_Pool.m_Slots,
				repeat,
				[&](std::vector<graph::LinkHandle>& out)
				{
					graph::ListLinks(g, out);
				}
			)
		);
	}

	void RunListingSection(const std::vector<u32>& sizes, u32 repeat)
	{
		std::printf
		(
			"\nlisting: dense = only the surviving nodes built; dead = N nodes built, %u%% removed (same live nodes)\n",
			DEAD_PERCENT
		);

		std::printf
		(
			"%-6s %-8s %9s %9s | %10s %10s | %10s %10s\n",
			"case",
			"table",
			"slots",
			"live",
			"scan ms",
			"ns/live",
			"bitset ms",
			"ns/live"
		);

		for (const u32 nodeCount : sizes)
		{
			const u32 removedCount = nodeCount * DEAD_PERCENT / PERCENT_TOTAL;
			const u32 survivorCount = nodeCount - removedCount;
			std::printf("N = %u created, %u live\n", nodeCount, survivorCount);
			BuiltGraph dense = BuildLayeredGraph(survivorCount ? survivorCount : 1, false);
			BuiltGraph dead = BuildLayeredGraph(nodeCount, false);

			for (const u32 position : PickNodesToRemove(nodeCount, removedCount))
			{
				graph::RemoveNode(dead.m_Graph, dead.m_Nodes[position]);
			}

			if (graph::NodeCount(dead.m_Graph) != survivorCount)
			{
				Fail("node removal");
			}

			PrintListings("dense", dense.m_Graph, repeat);
			PrintListings("dead", dead.m_Graph, repeat);
			graph::DestroyGraph(dense.m_Graph);
			graph::DestroyGraph(dead.m_Graph);
		}
	}

	// What a walk over all out-links saw: how many links, and a sum of the slot indices of their target sockets.
	struct WalkResult
	{
		u32 m_LinkCount = 0;
		u64 m_Checksum = 0;
	};

	// Every node -> its sockets (m_FirstSocket / m_NextSocket) -> the links leaving each socket (m_FirstFromLink /
	// m_NextFromLink), reading the target socket of each. `salt` changes the checksum per round so a compiler cannot reuse
	// one walk for the next.
	WalkResult WalkOutLinks(const graph::Graph& g, u32 salt)
	{
		WalkResult result;
		const core::SlotTable& nodeSlots = g.m_Nodes.m_Pool.m_Slots;

		for (u32 node = 0; node < nodeSlots.m_Capacity; ++node)
		{
			if (!core::IsSlotInUse(nodeSlots, node))
			{
				continue;
			}

			for (u32 socket = g.m_Nodes.m_FirstSocket[node]; socket != graph::INVALID_SLOT_INDEX;
				 socket = g.m_Sockets.m_NextSocket[socket])
			{
				for (u32 link = g.m_Sockets.m_FirstFromLink[socket]; link != graph::INVALID_SLOT_INDEX;
					 link = g.m_Links.m_NextFromLink[link])
				{
					result.m_Checksum += g.m_Links.m_ToSocket[link].m_Index + salt;
					++result.m_LinkCount;
				}
			}
		}

		return result;
	}

	void RunAdjacencySection(const std::vector<u32>& sizes, u32 repeat)
	{
		std::printf
		(
			"\nadjacency: all out-links of every node; added = links in layer order, shuffled = seeded random link order\n"
		);

		std::printf("%-9s %8s %9s | %10s %10s\n", "links", "nodes", "count", "walk ms", "ns/link");

		for (const u32 nodeCount : sizes)
		{
			WalkResult firstResult;

			for (const bool areLinksShuffled : { false, true })
			{
				BuiltGraph built = BuildLayeredGraph(nodeCount, areLinksShuffled);
				const WalkResult reference = WalkOutLinks(built.m_Graph, 0);

				const bool isLinkCountRight = reference.m_LinkCount == graph::LinkCount(built.m_Graph);
				const bool isChecksumRight = !areLinksShuffled || reference.m_Checksum == firstResult.m_Checksum;

				if (!isLinkCountRight || !isChecksumRight)
				{
					Fail("adjacency walk");
				}

				firstResult = reference;
				u64 sink = 0; // read below, so the walks cannot be removed
				const auto walkRounds = [&]()
				{
					for (u32 round = 0; round < SECTION_ROUNDS; ++round)
					{
						sink += WalkOutLinks(built.m_Graph, round).m_Checksum;
					}
				};

				const f64 walkMs = BestMilliseconds(repeat, walkRounds) / SECTION_ROUNDS;

				if (sink == 0 && reference.m_LinkCount != 0)
				{
					Fail("adjacency sink");
				}

				const f64 linkCount = reference.m_LinkCount ? reference.m_LinkCount : 1;
				std::printf
				(
					"%-9s %8u %9u | %10.4f %10.2f\n",
					areLinksShuffled ? "shuffled" : "added",
					nodeCount,
					reference.m_LinkCount,
					walkMs,
					walkMs * NANOSECONDS_PER_MILLISECOND / linkCount
				);

				graph::DestroyGraph(built.m_Graph);
			}
		}
	}

	// The bench is only meaningful in an optimised build; the header line says which one this binary is.
	const char* BuildConfig()
	{
#if defined(NDEBUG)
		return "optimised (NDEBUG)";
#else
		return "debug (asserts on)";
#endif
	}
} // namespace

int main(int argc, char** argv)
{
	u32 repeat = DEFAULT_REPEAT;
	std::vector<u32> sizes = { 1000, 10000, 100000 };
	const char* only = nullptr; // null: every section

	for (int i = 1; i + 1 < argc; i += 2)
	{
		if (std::strcmp(argv[i], "--repeat") == 0)
		{
			repeat = static_cast<u32>(std::strtoul(argv[i + 1], nullptr, 10));
		}
		else if (std::strcmp(argv[i], "--only") == 0)
		{
			only = argv[i + 1];
		}
		else if (std::strcmp(argv[i], "--sizes") == 0 &&
			!graph::bench::ParseCountList(argv[i + 1], sizes))
		{
			std::fprintf(stderr, "EngineGraphBench: --sizes takes counts above 0 like 1000,10000: %s\n", argv[i + 1]);

			return 1;
		}
	}

	const bool isOnlyValid = !only ||
		std::strcmp(only, "operations") == 0 ||
		std::strcmp(only, "listing") == 0 ||
		std::strcmp(only, "adjacency") == 0;

	if (!isOnlyValid)
	{
		std::fprintf(stderr, "EngineGraphBench: --only takes operations, listing or adjacency: %s\n", only);

		return 1;
	}

	const bool shouldRunOperations = !only || std::strcmp(only, "operations") == 0;
	const bool shouldRunListing = !only || std::strcmp(only, "listing") == 0;
	const bool shouldRunAdjacency = !only || std::strcmp(only, "adjacency") == 0;
	repeat = repeat ? repeat : 1;
	std::printf
	(
		"EngineGraphBench: %s, best of %u, layered DAG width %u, 2 links/node, delete %u%% (seeded)\n",
		BuildConfig(),
		repeat,
		LAYER_WIDTH,
		DELETE_PERCENT
	);

	if (shouldRunOperations)
	{
		std::printf("%-9s %8s | %10s %10s\n", "op", "nodes", "ms", "ns/n");
	}

	for (u32 nodeCount : sizes)
	{
		if (!shouldRunOperations)
		{
			break;
		}

		f64 best[static_cast<u32>(Operation::COUNT)];
		Measure(nodeCount, repeat, best);

		for (u32 op = 0; op < static_cast<u32>(Operation::COUNT); ++op)
		{
			// ns per node of the graph; delete: per removed node (each removal also takes its links)
			const u32 perCount = op == static_cast<u32>(Operation::DELETE) ? nodeCount * DELETE_PERCENT / 100 : nodeCount;
			const f64 toNs = 1e6 / (perCount ? perCount : 1);
			std::printf("%-9s %8u | %10.3f %10.1f\n", OPERATION_NAMES[op], nodeCount, best[op], best[op] * toNs);
		}
	}

	if (shouldRunListing)
	{
		RunListingSection(sizes, repeat);
	}

	if (shouldRunAdjacency)
	{
		RunAdjacencySection(sizes, repeat);
	}

	return 0;
}
