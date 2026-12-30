// Source/Graph/Bench/GraphLevelBench.cpp
// EngineGraphLevelBench: when does running a graph level by level on the job system (GraphJobs.h) win against a serial loop?
//
// Usage: EngineGraphLevelBench [--repeat N] [--nodes N] [--work 1,64,1024] [--min-items 1,1024]
//
// Runs:
//   - Each cell is the best of N runs (default 5) over one graph of 100000 nodes (default) built with the public API.
//   - Not a CTest test. Build it in Release, run it with nothing else running.
//
// Level shapes:
//   - There are three, with the same node count. Only the dependency structure differs.
//   - Node i takes its input from node i - width.
//   - wide: one level holding every node (no links), the best case for a ParallelFor.
//   - chain: one node per level, as many levels as nodes. Every level waits for the one before, nothing to run in parallel.
//   - layered: levels of LAYERED_WIDTH nodes (1000 levels at the default node count), a medium graph with real depth.
//
// Work per node:
//   - A chain of `work` dependent integer mixing steps (about 2 ns per step).
//   - It starts from the node's slot and the result of the node it is linked from, and writes the node's own slot.
//   - So `--work` sets how much one node costs: 1 is nearly nothing (memory bound), 1024 is a few microseconds.
//   - A result depends on the input's result, so a pass that runs a node before its input gives other numbers.
//
// Ways to run the same levels, per worker count (0 = inline mode, the calling thread only):
//   - serial: a plain loop over the nodes of all levels, no job system call at all.
//   - parallel: graph::ForEachNodeByLevel as it is, one jobs::ParallelFor per level, with `--min-items` nodes per job at least.
//   - hybrid: bench code only. A level with fewer than two jobs' worth of nodes runs inline, wider levels use ParallelFor.
//
// Results:
//   - "x" is serial ms over that run's ms (above 1 = faster than serial).
//   - Every result is checked, node by node, against a reference computed in graph::TopologicalOrder.
//   - A wrong one stops the run.

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <span>
#include <vector>

#include "Core/SlotTable.h"
#include "Graph/Bench/BenchSupport.h"
#include "Graph/Graph.h"
#include "Graph/GraphJobs.h"
#include "Jobs/JobSystem.h"

namespace
{
	constexpr u32 DEFAULT_NODE_COUNT = 100000;
	constexpr u32 DEFAULT_REPEAT = 5;
	constexpr u32 DEFAULT_WORK_ROUNDS[] = { 1, 64, 1024 };
	constexpr u32 DEFAULT_MINIMUM_ITEMS[] = { 1, 1024 };
	constexpr u32 WORKER_COUNTS[] = { 0, 2, 4, 8, 16 };
	constexpr u32 LAYERED_WIDTH = 100; // nodes per level of the "layered" shape
	// A level takes the job system in the hybrid run only when it holds at least this many jobs' worth of nodes.
	constexpr u32 HYBRID_MINIMUM_JOBS = 2;
	constexpr u32 MIXING_SEED_BITS = 1; // keeps the xorshift state non-zero
	// spreads the input node's result over the start state (the 32-bit golden ratio constant)
	constexpr u32 INPUT_MIX_MULTIPLIER = 0x9e3779b1u;
	constexpr u32 NO_INPUT = graph::INVALID_SLOT_INDEX; // a node with no incoming link
	constexpr f64 NO_RESULT_MS = 1e30;
	constexpr graph::SocketTypeID FLOAT = 0;
	constexpr graph::SocketTypeID INPUTS[] = { FLOAT };
	constexpr graph::SocketTypeID OUTPUTS[] = { FLOAT };

	using Clock = std::chrono::steady_clock;

	f64 MillisecondsSince(Clock::time_point start)
	{
		return std::chrono::duration<f64, std::milli>(Clock::now() - start).count();
	}

	void Fail(const char* what)
	{
		std::fprintf(stderr, "EngineGraphLevelBench: WRONG RESULT in %s\n", what);
		std::exit(1);
	}

	struct Shape
	{
		const char* m_Name;
		u32 m_Width; // nodes per level; a node takes its input from the node one width before it
	};

	// Best of `repeat` runs of `body`, in milliseconds; `prepare` runs before each, outside the timing.
	template <typename Prepare, typename Body>
	f64 BestOf(u32 repeat, Prepare&& prepare, Body&& body)
	{
		f64 best = NO_RESULT_MS;

		for (u32 run = 0; run < repeat; ++run)
		{
			prepare();
			const Clock::time_point start = Clock::now();
			body();
			best = std::min(best, MillisecondsSince(start));
		}

		return best;
	}

	// The work of one node: `rounds` dependent xorshift steps from the node's slot and the result of its input node (0 when it
	// has none). Pure, so any thread gives the same value; only the order of the nodes can change it. A computed result is
	// never 0 (the state starts non-zero and a xorshift step keeps it so), so a node that reads an input not yet computed
	// gets another value than one that reads the finished input.
	u32 NodeWork(u32 slot, u32 rounds, u32 inputValue)
	{
		u32 state = (slot ^ (inputValue * INPUT_MIX_MULTIPLIER)) | MIXING_SEED_BITS;

		for (u32 round = 0; round < rounds; ++round)
		{
			state ^= state << 13;
			state ^= state >> 17;
			state ^= state << 5;
		}

		return state;
	}

	// By node slot: the slot of the node that feeds it through a link, or NO_INPUT. Read from the graph's links, so the
	// dependency the passes must respect is the graph's own.
	std::vector<u32> BuildInputTable(const graph::Graph& g)
	{
		std::vector<u32> inputOf(g.m_Nodes.m_Pool.m_Slots.m_Capacity, NO_INPUT);
		const core::SlotTable& linkSlots = g.m_Links.m_Pool.m_Slots;

		for (u32 link = 0; link < linkSlots.m_Capacity; ++link)
		{
			if (!core::IsSlotInUse(linkSlots, link))
			{
				continue;
			}

			const u32 fromNode = g.m_Sockets.m_Node[g.m_Links.m_FromSocket[link].m_Index].m_Index;
			const u32 toNode = g.m_Sockets.m_Node[g.m_Links.m_ToSocket[link].m_Index].m_Index;
			inputOf[toNode] = fromNode;
		}

		return inputOf;
	}

	// Computes one node into `values`, reading its input node's finished result from the same array.
	void RunNode(const std::vector<u32>& inputOf, std::vector<u32>& values, u32 slot, u32 rounds)
	{
		const u32 inputSlot = inputOf[slot];
		const u32 inputValue = inputSlot == NO_INPUT ? 0 : values[inputSlot];
		values[slot] = NodeWork(slot, rounds, inputValue);
	}

	// The expected result of every node: one thread, in the graph's topological order.
	std::vector<u32> BuildReference(graph::Graph& g, const std::vector<u32>& inputOf, u32 rounds)
	{
		std::span<const graph::NodeHandle> order;

		if (graph::TopologicalOrder(g, &order) != graph::Error::NONE)
		{
			Fail("topological order");
		}

		std::vector<u32> reference(inputOf.size(), 0);

		for (const graph::NodeHandle node : order)
		{
			RunNode(inputOf, reference, node.m_Index, rounds);
		}

		return reference;
	}

	// `nodeCount` nodes in levels of `width`: node i (from `width` on) takes its only input from node i - width.
	graph::Graph BuildShape(u32 nodeCount, u32 width)
	{
		graph::GraphDesc desc;
		desc.m_TypeRules = graph::MakeTypeRules(1);
		desc.m_ShouldRecordHistory = false; // the passes under test never read the history; keeps the build cheap
		graph::Graph g = graph::CreateGraph(desc);
		std::vector<graph::NodeHandle> nodes(nodeCount);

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

			if (i >= width)
			{
				graph::AddLinkUnchecked
				(
					g,
					graph::FindSocket(g, nodes[i - width], graph::Direction::OUTPUT, 0),
					graph::FindSocket(g, nodes[i], graph::Direction::INPUT, 0),
					nullptr
				);
			}
		}

		return g;
	}

	void RunSerial(const graph::NodeLevels& levels, const std::vector<u32>& inputOf, u32 rounds, std::vector<u32>& out)
	{
		for (const graph::NodeHandle node : levels.m_Nodes)
		{
			RunNode(inputOf, out, node.m_Index, rounds);
		}
	}

	void RunParallel
	(
		jobs::JobSystem& system,
		const graph::NodeLevels& levels,
		const std::vector<u32>& inputOf,
		u32 minimumItemsPerJob,
		u32 rounds,
		std::vector<u32>& out
	)
	{
		graph::ForEachNodeByLevel
		(
			system,
			levels,
			minimumItemsPerJob,
			[&](graph::NodeHandle node, u32)
			{
				RunNode(inputOf, out, node.m_Index, rounds);
			}
		);
	}

	// Same levels as ForEachNodeByLevel, but a level that is too narrow to fill two jobs runs here without a ParallelFor call.
	void RunHybrid
	(
		jobs::JobSystem& system,
		const graph::NodeLevels& levels,
		const std::vector<u32>& inputOf,
		u32 minimumItemsPerJob,
		u32 rounds,
		std::vector<u32>& out
	)
	{
		const u32 levelCount = graph::LevelCount(levels);

		for (u32 level = 0; level < levelCount; ++level)
		{
			const u32 first = levels.m_LevelStart[level];
			const u32 count = levels.m_LevelStart[level + 1] - first;

			if (count < HYBRID_MINIMUM_JOBS * minimumItemsPerJob)
			{
				for (u32 i = 0; i < count; ++i)
				{
					RunNode(inputOf, out, levels.m_Nodes[first + i].m_Index, rounds);
				}

				continue;
			}

			jobs::ParallelFor
			(
				system,
				"graph::Level",
				count,
				minimumItemsPerJob,
				[&](u32 begin, u32 end, u32)
				{
					for (u32 i = begin; i < end; ++i)
					{
						RunNode(inputOf, out, levels.m_Nodes[first + i].m_Index, rounds);
					}
				}
			);
		}
	}

	void RunShape
	(
		const Shape& shape,
		u32 nodeCount,
		u32 repeat,
		std::span<const u32> workRounds,
		std::span<const u32> minimumItems
	)
	{
		graph::Graph g = BuildShape(nodeCount, shape.m_Width);
		graph::NodeLevels levels;
		const Clock::time_point start = Clock::now();

		if (graph::TopologicalLevels(g, &levels) != graph::Error::NONE)
		{
			Fail("levels build");
		}

		const f64 levelsMs = MillisecondsSince(start);
		const u32 expectedLevels = (nodeCount + shape.m_Width - 1) / shape.m_Width;

		const bool isLevelCountRight = graph::LevelCount(levels) == expectedLevels;
		const bool isNodeCountRight = levels.m_Nodes.size() == nodeCount;

		if (!isLevelCountRight || !isNodeCountRight)
		{
			Fail("level shape");
		}

		std::printf
		(
			"\nshape %s: %u nodes, %u levels of up to %u nodes (TopologicalLevels cold: %.3f ms)\n",
			shape.m_Name,
			nodeCount,
			expectedLevels,
			shape.m_Width,
			levelsMs
		);

		std::printf
		(
			"%5s %9s %7s | %10s | %10s %7s | %10s %7s\n",
			"work",
			"min items",
			"workers",
			"serial ms",
			"parallel ms",
			"x",
			"hybrid ms",
			"x"
		);

		std::vector<u32> out(g.m_Nodes.m_Pool.m_Slots.m_Capacity, 0);
		const std::vector<u32> inputOf = BuildInputTable(g);
		const auto clear = [&]()
		{
			std::fill(out.begin(), out.end(), 0u);
		};

		for (const u32 rounds : workRounds)
		{
			// computed outside every timed region, in the topological order and not in the order of the levels
			const std::vector<u32> reference = BuildReference(g, inputOf, rounds);

			const f64 serialMs = BestOf
			(
				repeat,
				clear,
				[&]()
				{
					RunSerial(levels, inputOf, rounds, out);
				}
			);

			if (out != reference)
			{
				Fail("serial levels");
			}

			for (const u32 minimumItemsPerJob : minimumItems)
			{
				for (const u32 workerCount : WORKER_COUNTS)
				{
					jobs::JobSystem system(workerCount);
					const f64 parallelMs = BestOf
					(
						repeat,
						clear,
						[&]()
						{
							RunParallel(system, levels, inputOf, minimumItemsPerJob, rounds, out);
						}
					);

					if (out != reference)
					{
						Fail("parallel levels");
					}

					const f64 hybridMs = BestOf
					(
						repeat,
						clear,
						[&]()
						{
							RunHybrid(system, levels, inputOf, minimumItemsPerJob, rounds, out);
						}
					);

					if (out != reference)
					{
						Fail("hybrid levels");
					}

					std::printf
					(
						"%5u %9u %7u | %10.3f | %10.3f %7.2f | %10.3f %7.2f\n",
						rounds,
						minimumItemsPerJob,
						workerCount,
						serialMs,
						parallelMs,
						serialMs / parallelMs,
						hybridMs,
						serialMs / hybridMs
					);
				}
			}
		}

		graph::DestroyGraph(g);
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
	u32 nodeCount = DEFAULT_NODE_COUNT;
	std::vector<u32> workRounds(std::begin(DEFAULT_WORK_ROUNDS), std::end(DEFAULT_WORK_ROUNDS));
	std::vector<u32> minimumItems(std::begin(DEFAULT_MINIMUM_ITEMS), std::end(DEFAULT_MINIMUM_ITEMS));

	for (int i = 1; i + 1 < argc; i += 2)
	{
		if (std::strcmp(argv[i], "--repeat") == 0)
		{
			repeat = static_cast<u32>(std::strtoul(argv[i + 1], nullptr, 10));

			continue;
		}

		if (std::strcmp(argv[i], "--nodes") == 0)
		{
			nodeCount = static_cast<u32>(std::strtoul(argv[i + 1], nullptr, 10));

			continue;
		}

		if (std::strcmp(argv[i], "--work") == 0)
		{
			if (!graph::bench::ParseCountList(argv[i + 1], workRounds))
			{
				std::fprintf(stderr, "EngineGraphLevelBench: --work takes counts above 0 like 1,64,1024: %s\n", argv[i + 1]);

				return 1;
			}

			continue;
		}

		if (std::strcmp(argv[i], "--min-items") == 0)
		{
			if (!graph::bench::ParseCountList(argv[i + 1], minimumItems))
			{
				std::fprintf(stderr, "EngineGraphLevelBench: --min-items takes counts above 0 like 1,1024: %s\n", argv[i + 1]);

				return 1;
			}
		}
	}

	repeat = repeat ? repeat : 1;
	nodeCount = nodeCount ? nodeCount : 1;
	std::printf
	(
		"EngineGraphLevelBench: %s, best of %u, %u nodes, work = xorshift steps per node (~2 ns each)\n",
		BuildConfig(),
		repeat,
		nodeCount
	);

	const Shape shapes[] =
	{
		{ .m_Name = "wide", .m_Width = nodeCount },
		{ .m_Name = "chain", .m_Width = 1 },
		{ .m_Name = "layered", .m_Width = LAYERED_WIDTH },
	};

	for (const Shape& shape : shapes)
	{
		RunShape(shape, nodeCount, repeat, workRounds, minimumItems);
	}

	return 0;
}
