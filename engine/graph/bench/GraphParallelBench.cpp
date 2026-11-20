// engine/graph/bench/GraphParallelBench.cpp
// engine_graph_dod_parallel_bench: what a jobs::JobSystem ParallelFor gives the DOD graph's read-only passes (validate, topological sort).
//
// Usage: engine_graph_dod_parallel_bench [--repeat N] [--nodes N] [--width W,W,...]
// Each cell is the best of N runs (default 5) on one graph built with the public API (graph::AddNode / AddLink), 100k nodes by default.
// Paradigm: DOD. Free functions over the public table columns of graph::Graph; the only class used is jobs::JobSystem.
//
// Why this file exists: engine/graph is single-threaded (no thread, atomic or jobs symbol anywhere in engine/graph).
// This bench does NOT change a library function. It re-implements the read-only passes in this file, reading the same public columns,
// so the cost of making them parallel can be measured and compared with the library's own serial functions:
//   validate  the library Validate = (A) a scan of the link table and of the socket table + (B) a cold Kahn pass (RebuildTopologicalOrder).
//             (A) is one independent check per row: ParallelFor with per-chunk issue counters (summed afterwards).
//             (B) is the library's own TopologicalOrder in every row; it is serial because Kahn's order is a chain of dependent steps.
//   topologicalOrder      serial library TopologicalOrder (cold), then two parallel pieces:
//             - the in-degree pass (one atomic increment per link, which is the only piece of Kahn that is a plain map over links);
//             - a level-synchronous Kahn (all nodes whose in-degree reached zero are one "level"; a level is processed with a
//               ParallelFor, and the next level is collected per chunk). It gives a valid order but not the library's
//               "smallest slot first" order, so it could not replace RebuildTopologicalOrder without changing the documented determinism.
//   insert / delete are single-writer by construction (handle pool free list, adjacency lists, command history), measured by engine_graph_bench only.
// Two graph shapes show the limit: 100 nodes per layer (1000 levels: deep and narrow, the engine_graph_bench default) and 10000 nodes
// per layer (10 levels: shallow and wide). The critical path of the dependency chain, not the node count, bounds a parallel topologicalOrder sort.
// The results are checked (same issue count as the library, same node count, every link goes forward in the order), so a fast wrong
// pass cannot print a number. Run with nothing else running. Not a CTest test; build it in Release.
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <span>
#include <vector>

#include <core/HandlePool.h>
#include <graph/Graph.h>
#include <jobs/JobSystem.h>

namespace
{
constexpr u32 DEFAULT_NODE_COUNT = 100000;
constexpr u32 DEFAULT_REPEAT = 5;
constexpr u32 DEFAULT_WIDTHS[] = { 100, 10000 };
constexpr u32 WORKER_COUNTS[] = { 0, 2, 4, 8, 16 };
// Chunks per thread for a flat loop: enough that a slow chunk does not stall the end, few enough that hand-out stays cheap.
constexpr u32 CHUNKS_PER_THREAD = 4;
// A chunk smaller than this is not worth a job (about the cost of waking a worker and handing out one chunk).
constexpr u32 MINIMUM_ITEMS_PER_JOB = 1024;
// Per-chunk counters sit one cache line apart so two chunks never write the same line (false sharing).
constexpr u32 COUNTER_STRIDE = 16;
constexpr u32 MAX_CHUNKS = 256;
constexpr graph::SocketTypeId FLOAT = 0;
constexpr graph::SocketTypeId INPUTS[] = { FLOAT, FLOAT };
constexpr graph::SocketTypeId OUTPUTS[] = { FLOAT };

using Clock = std::chrono::steady_clock;

f64 MillisecondsSince(Clock::time_point start)
{
    return std::chrono::duration<f64, std::milli>(Clock::now() - start).count();
}

u32 ChooseMinimumItemsPerJob(u32 count, u32 threadCount, u32 minimumItemsPerJobFloor)
{
    const u32 chunks = threadCount * CHUNKS_PER_THREAD;
    return std::max(minimumItemsPerJobFloor, (count + chunks - 1) / chunks);
}

// Layered DAG exactly like engine_graph_bench: layers of `width` nodes, each node's two inputs fed from the previous layer.
struct BuiltGraph
{
    graph::Graph m_Graph;
    std::vector<graph::NodeHandle> m_Nodes;
};

BuiltGraph BuildLayeredGraph(u32 nodeCount, u32 width)
{
    graph::GraphDesc desc;
    desc.m_TypeRules = graph::MakeTypeRules(1);
    desc.m_ShouldRecordHistory = false;  // the passes under test never read the history; keeps the build cheap
    BuiltGraph built;
    built.m_Graph = graph::CreateGraph(desc);
    built.m_Nodes.resize(nodeCount);
    for (u32 i = 0; i < nodeCount; ++i)
    {
        graph::AddNode
        (
            built.m_Graph,
            { .m_Type = i, .m_InputTypes = INPUTS, .m_OutputTypes = OUTPUTS },
            &built.m_Nodes[i]
        );
        if (i >= width)
        {
            const u32 layerStart = i - i % width;
            const u32 column = i % width;
            const u32 a = layerStart - width + column;
            const u32 b = layerStart - width + (column * 7 + 3) % width;
            graph::AddLink
            (
                built.m_Graph,
                graph::FindSocket(built.m_Graph, built.m_Nodes[a], graph::Direction::OUTPUT, 0),
                graph::FindSocket(built.m_Graph, built.m_Nodes[i], graph::Direction::INPUT, 0),
                nullptr
            );
            graph::AddLink
            (
                built.m_Graph,
                graph::FindSocket(built.m_Graph, built.m_Nodes[b], graph::Direction::OUTPUT, 0),
                graph::FindSocket(built.m_Graph, built.m_Nodes[i], graph::Direction::INPUT, 1),
                nullptr
            );
        }
    }
    return built;
}

// ---------------------------------------------------------------------------------------------------------------------
// Validate, part (A): one independent check per link row and one per socket row. Same checks as graph::Validate, issues counted only.
// ---------------------------------------------------------------------------------------------------------------------

// Checks link rows [begin, end); returns the number of issues. Reads only; safe to run on any number of threads.
u32 CountLinkIssues(const graph::Graph& g, u32 begin, u32 end)
{
    u32 issues = 0;
    for (u32 l = begin; l < end; ++l)
    {
        if (!core::IsSlotInUse(g.m_Links.m_Pool.m_Slots, l))
        {
            continue;
        }
        const graph::SocketHandle from = g.m_Links.m_FromSocket[l];
        const graph::SocketHandle to = g.m_Links.m_ToSocket[l];
        if (!core::IsHandleValid(g.m_Sockets.m_Pool, from) || !core::IsHandleValid(g.m_Sockets.m_Pool, to))
        {
            ++issues;
        }
        else if (g.m_Sockets.m_Direction[from.m_Index] != graph::Direction::OUTPUT ||
                 g.m_Sockets.m_Direction[to.m_Index] != graph::Direction::INPUT)
        {
            ++issues;
        }
        else if (!graph::CanConnectTypes
                 (
                     g.m_TypeRules,
                     g.m_Sockets.m_Type[from.m_Index],
                     g.m_Sockets.m_Type[to.m_Index]
                 ))
        {
            ++issues;
        }
    }
    return issues;
}

// Checks socket rows [begin, end) for the one-link-per-input rule.
u32 CountSocketIssues(const graph::Graph& g, u32 begin, u32 end)
{
    u32 issues = 0;
    if (!g.m_TypeRules.m_UsesOneLinkPerInput)
    {
        return 0;
    }
    for (u32 s = begin; s < end; ++s)
    {
        const u32 first = g.m_Sockets.m_FirstToLink[s];
        if (core::IsSlotInUse(g.m_Sockets.m_Pool.m_Slots, s) && first != graph::INVALID_SLOT_INDEX &&
            g.m_Links.m_NextToLink[first] != graph::INVALID_SLOT_INDEX)
        {
            ++issues;
        }
    }
    return issues;
}

u32 CountIssuesSerial(const graph::Graph& g)
{
    return CountLinkIssues(g, 0, g.m_Links.m_Pool.m_Slots.m_Capacity) + CountSocketIssues(g, 0, g.m_Sockets.m_Pool.m_Slots.m_Capacity);
}

u32 CountIssuesParallel(jobs::JobSystem& system, const graph::Graph& g)
{
    alignas(64) u32 chunkIssueCounts[MAX_CHUNKS * COUNTER_STRIDE] = {};
    const u32 threadCount = jobs::ThreadCount(system);
    jobs::ParallelFor
    (
        system,
        "graph.scan.links",
        g.m_Links.m_Pool.m_Slots.m_Capacity,
        ChooseMinimumItemsPerJob(g.m_Links.m_Pool.m_Slots.m_Capacity, threadCount, MINIMUM_ITEMS_PER_JOB),
        [&](u32 begin, u32 end, u32 chunk)
        {
            chunkIssueCounts[chunk * COUNTER_STRIDE] = CountLinkIssues(g, begin, end);
        }
    );
    u32 total = 0;
    for (u32 c = 0; c < MAX_CHUNKS; ++c)
    {
        total += chunkIssueCounts[c * COUNTER_STRIDE];
        chunkIssueCounts[c * COUNTER_STRIDE] = 0;
    }
    jobs::ParallelFor
    (
        system,
        "graph.scan.sockets",
        g.m_Sockets.m_Pool.m_Slots.m_Capacity,
        ChooseMinimumItemsPerJob(g.m_Sockets.m_Pool.m_Slots.m_Capacity, threadCount, MINIMUM_ITEMS_PER_JOB),
        [&](u32 begin, u32 end, u32 chunk)
        {
            chunkIssueCounts[chunk * COUNTER_STRIDE] = CountSocketIssues(g, begin, end);
        }
    );
    for (u32 c = 0; c < MAX_CHUNKS; ++c)
    {
        total += chunkIssueCounts[c * COUNTER_STRIDE];
    }
    return total;
}

// ---------------------------------------------------------------------------------------------------------------------
// Topological sort pieces.
// ---------------------------------------------------------------------------------------------------------------------

// The node a link points into, or INVALID_SLOT_INDEX when an end is stale (same rule as RebuildTopologicalOrder).
u32 LinkTargetNode(const graph::Graph& g, u32 link)
{
    const graph::SocketHandle to = g.m_Links.m_ToSocket[link];
    return core::IsHandleValid(g.m_Sockets.m_Pool, to) ? g.m_Sockets.m_Node[to.m_Index].m_Index
                                                       : graph::INVALID_SLOT_INDEX;
}

void ComputeInDegreeSerial(const graph::Graph& g, std::vector<u32>& inDegree)
{
    inDegree.assign(g.m_Nodes.m_Pool.m_Slots.m_Capacity, 0);
    for (u32 l = 0; l < g.m_Links.m_Pool.m_Slots.m_Capacity; ++l)
    {
        if (core::IsSlotInUse(g.m_Links.m_Pool.m_Slots, l) && core::IsHandleValid(g.m_Sockets.m_Pool, g.m_Links.m_FromSocket[l]))
        {
            const u32 node = LinkTargetNode(g, l);
            if (node != graph::INVALID_SLOT_INDEX)
            {
                ++inDegree[node];
            }
        }
    }
}

// Many links point at one node, so two chunks can hit the same counter: the increment is atomic (relaxed: only the final
// value after the join matters, and the join is an acquire/release fence).
void ComputeInDegreeParallel(jobs::JobSystem& system, const graph::Graph& g, std::vector<u32>& inDegree)
{
    inDegree.assign(g.m_Nodes.m_Pool.m_Slots.m_Capacity, 0);
    jobs::ParallelFor
    (
        system,
        "graph.indegree",
        g.m_Links.m_Pool.m_Slots.m_Capacity,
        ChooseMinimumItemsPerJob(g.m_Links.m_Pool.m_Slots.m_Capacity, jobs::ThreadCount(system), MINIMUM_ITEMS_PER_JOB),
        [&](u32 begin, u32 end, u32)
        {
            for (u32 l = begin; l < end; ++l)
            {
                if (core::IsSlotInUse(g.m_Links.m_Pool.m_Slots, l) && core::IsHandleValid(g.m_Sockets.m_Pool, g.m_Links.m_FromSocket[l]))
                {
                    const u32 node = LinkTargetNode(g, l);
                    if (node != graph::INVALID_SLOT_INDEX)
                    {
                        std::atomic_ref<u32>(inDegree[node]).fetch_add(1, std::memory_order_relaxed);
                    }
                }
            }
        }
    );
}

// Scratch for the level-synchronous Kahn, kept between runs so a run allocates nothing once warm.
struct LevelScratch
{
    std::vector<u32> m_InDegree;
    std::vector<u32> m_Order;  // node slots in the order found
    std::vector<u32> m_Frontier;
    std::vector<u32> m_NextFrontier;
    std::vector<std::vector<u32>> m_ChunkNextFrontiers;
    u32 m_LevelCount = 0;
};

// Node slots whose in-degree is zero and that are alive, ascending.
void CollectSources(const graph::Graph& g, const std::vector<u32>& inDegree, std::vector<u32>& out)
{
    out.clear();
    for (u32 n = 0; n < g.m_Nodes.m_Pool.m_Slots.m_Capacity; ++n)
    {
        if (core::IsSlotInUse(g.m_Nodes.m_Pool.m_Slots, n) && inDegree[n] == 0)
        {
            out.push_back(n);
        }
    }
}

// Level-synchronous Kahn. Per level: ParallelFor over the frontier; each node decrements its successors' in-degree atomically
// and the thread that brings one to zero owns it (pushes it to its chunk's list). A small frontier is not split (minimumItemsPerJob >= minimum),
// so a deep narrow graph degrades to a serial loop plus one ParallelFor call per level.
void SortKahnByLevels(
    jobs::JobSystem& system,
    const graph::Graph& g,
    LevelScratch& scratch,
    bool usesParallelInDegree,
    u32 minimumFrontierItemsPerJob
)
{
    if (usesParallelInDegree)
    {
        ComputeInDegreeParallel(system, g, scratch.m_InDegree);
    }
    else
    {
        ComputeInDegreeSerial(g, scratch.m_InDegree);
    }
    scratch.m_Order.clear();
    scratch.m_LevelCount = 0;
    CollectSources(g, scratch.m_InDegree, scratch.m_Frontier);
    if (scratch.m_ChunkNextFrontiers.size() < MAX_CHUNKS)
    {
        scratch.m_ChunkNextFrontiers.resize(MAX_CHUNKS);
    }
    const u32 threads = jobs::ThreadCount(system);
    while (!scratch.m_Frontier.empty())
    {
        ++scratch.m_LevelCount;
        scratch.m_Order.insert(scratch.m_Order.end(), scratch.m_Frontier.begin(), scratch.m_Frontier.end());
        const u32 frontierCount = static_cast<u32>(scratch.m_Frontier.size());
        const u32 minimumItemsPerJob = ChooseMinimumItemsPerJob(frontierCount, threads, minimumFrontierItemsPerJob);
        const u32 chunkCount = (frontierCount + minimumItemsPerJob - 1) / minimumItemsPerJob;
        for (u32 c = 0; c < chunkCount; ++c)
        {
            scratch.m_ChunkNextFrontiers[c].clear();
        }
        jobs::ParallelFor
        (
            system,
            "graph.kahn.level",
            frontierCount,
            minimumItemsPerJob,
            [&](u32 begin, u32 end, u32 chunk)
            {
                std::vector<u32>& next = scratch.m_ChunkNextFrontiers[chunk];
                for (u32 i = begin; i < end; ++i)
                {
                    const u32 node = scratch.m_Frontier[i];
                    for (u32 s = g.m_Nodes.m_FirstSocket[node]; s != graph::INVALID_SLOT_INDEX;
                         s = g.m_Sockets.m_NextSocket[s])
                    {
                        for (u32 l = g.m_Sockets.m_FirstFromLink[s]; l != graph::INVALID_SLOT_INDEX;
                             l = g.m_Links.m_NextFromLink[l])
                        {
                            const u32 target = LinkTargetNode(g, l);
                            if (target != graph::INVALID_SLOT_INDEX &&
                                std::atomic_ref<u32>(scratch.m_InDegree[target])
                                        .fetch_sub(1, std::memory_order_acq_rel) == 1)
                            {
                                next.push_back(target);
                            }
                        }
                    }
                }
            }
        );
        scratch.m_NextFrontier.clear();
        for (u32 c = 0; c < chunkCount; ++c)
        {
            scratch.m_NextFrontier.insert
            (
                scratch.m_NextFrontier.end(),
                scratch.m_ChunkNextFrontiers[c].begin(),
                scratch.m_ChunkNextFrontiers[c].end()
            );
        }
        scratch.m_Frontier.swap(scratch.m_NextFrontier);
    }
}

// True when every node is ordered once and every valid link goes from an earlier to a later node.
bool IsTopologicalOrder(const graph::Graph& g, const std::vector<u32>& order)
{
    if (order.size() != g.m_Nodes.m_Pool.m_Slots.m_Count)
    {
        return false;
    }
    std::vector<u32> position(g.m_Nodes.m_Pool.m_Slots.m_Capacity, graph::INVALID_SLOT_INDEX);
    for (u32 i = 0; i < order.size(); ++i)
    {
        position[order[i]] = i;
    }
    for (u32 l = 0; l < g.m_Links.m_Pool.m_Slots.m_Capacity; ++l)
    {
        if (!core::IsSlotInUse(g.m_Links.m_Pool.m_Slots, l))
        {
            continue;
        }
        const graph::SocketHandle from = g.m_Links.m_FromSocket[l];
        const u32 target = LinkTargetNode(g, l);
        if (target != graph::INVALID_SLOT_INDEX &&
            position[g.m_Sockets.m_Node[from.m_Index].m_Index] >= position[target])
        {
            return false;
        }
    }
    return true;
}

// ---------------------------------------------------------------------------------------------------------------------
// Driver.
// ---------------------------------------------------------------------------------------------------------------------

// Best of `repeat` runs. `prepare` runs before each timed call and is not timed (it bumps the structure version).
template <typename Prepare, typename Body>
f64 BestOf(u32 repeat, Prepare&& prepare, Body&& body)
{
    f64 best = 1e30;
    for (u32 r = 0; r < repeat; ++r)
    {
        prepare();
        const Clock::time_point start = Clock::now();
        body();
        best = std::min(best, MillisecondsSince(start));
    }
    return best;
}

void Fail(const char* what)
{
    std::fprintf(stderr, "engine_graph_dod_parallel_bench: WRONG RESULT in %s\n", what);
    std::exit(1);
}

void RunShape(u32 nodeCount, u32 width, u32 repeat)
{
    BuiltGraph built = BuildLayeredGraph(nodeCount, width);
    graph::Graph& g = built.m_Graph;
    u32 isolatedType = nodeCount;
    // One isolated node bumps the structure version, so the next TopologicalOrder is a cold Kahn rebuild.
    const auto bump = [&]()
    {
        graph::NodeHandle isolated;
        graph::AddNode(g, { .m_Type = isolatedType++, .m_OutputTypes = OUTPUTS }, &isolated);
    };
    const auto doNothing = []()
    {
    };

    std::printf
    (
        "\n== %u nodes, %u per layer (%u levels), %u links; best of %u, ms ==\n",
        nodeCount,
        width,
        nodeCount / width,
        graph::LinkCount(g),
        repeat
    );

    // ---- serial library functions (the baseline) ----
    const f64 libraryTopo = BestOf
    (
        repeat,
        bump,
        [&]()
        {
            std::span<const graph::NodeHandle> order;
            if (graph::TopologicalOrder(g, &order) != graph::Error::NONE || order.size() != graph::NodeCount(g))
            {
                Fail("library topo");
            }
        }
    );
    const f64 libraryValidate = BestOf
    (
        repeat,
        bump,
        [&]()
        {
            if (graph::Validate(g, nullptr, 0) != 0)
            {
                Fail("library validate");
            }
        }
    );
    u32 scanIssues = 0;
    const f64 scanSerialMs = BestOf
    (
        repeat,
        doNothing,
        [&]()
        {
            scanIssues = CountIssuesSerial(g);
        }
    );
    if (scanIssues != 0)
    {
        Fail("serial scan");
    }
    std::vector<u32> inDegree;
    const f64 inDegreeSerialMs = BestOf
    (
        repeat,
        doNothing,
        [&]()
        {
            ComputeInDegreeSerial(g, inDegree);
        }
    );
    std::printf
    (
        "library (serial)   validate %8.3f   topo %8.3f   | validate scan only %8.3f   in-degree pass only %8.3f\n",
        libraryValidate,
        libraryTopo,
        scanSerialMs,
        inDegreeSerialMs
    );
    std::printf
    (
        "so Kahn without the in-degree pass = topo - in-degree = %.3f ms; validate - scan = %.3f ms (the Kahn part)\n",
        libraryTopo - inDegreeSerialMs,
        libraryValidate - scanSerialMs
    );

    // ---- parallel variants ----
    std::printf("\nworkers | scan (A) | validate = scan(A)+Kahn | speed-up | in-degree | speed-up | Kahn levels (par "
                "indeg) | vs serial | levels\n");
    for (const u32 workerCount : WORKER_COUNTS)
    {
        jobs::JobSystem system(workerCount);
        const f64 scanMs = BestOf
        (
            repeat,
            doNothing,
            [&]()
            {
                if (CountIssuesParallel(system, g) != 0)
                {
                    Fail("parallel scan");
                }
            }
        );
        // Validate with a parallel scan + the library's cold TopologicalOrder (the Kahn part cannot be split cheaply).
        const f64 validateMs = BestOf
        (
            repeat,
            bump,
            [&]()
            {
                if (CountIssuesParallel(system, g) != 0)
                {
                    Fail("parallel validate scan");
                }
                std::span<const graph::NodeHandle> order;
                if (graph::TopologicalOrder(g, &order) != graph::Error::NONE)
                {
                    Fail("parallel validate topo");
                }
            }
        );
        const f64 inDegreeMs = BestOf
        (
            repeat,
            doNothing,
            [&]()
            {
                ComputeInDegreeParallel(system, g, inDegree);
            }
        );
        // Check the in-degree pass against the serial one.
        std::vector<u32> reference;
        ComputeInDegreeSerial(g, reference);
        if (reference != inDegree)
        {
            Fail("parallel in-degree");
        }
        LevelScratch scratch;
        const f64 levelsMs = BestOf
        (
            repeat,
            doNothing,
            [&]()
            {
                SortKahnByLevels(system, g, scratch, true, MINIMUM_ITEMS_PER_JOB);
            }
        );
        if (!IsTopologicalOrder(g, scratch.m_Order))
        {
            Fail("level Kahn order");
        }
        std::printf
        (
            "%7u | %8.3f | %23.3f | %8.2f | %9.3f | %8.2f | %23.3f | %9.2f | %u\n",
            workerCount,
            scanMs,
            validateMs,
            libraryValidate / validateMs,
            inDegreeMs,
            inDegreeSerialMs / inDegreeMs,
            levelsMs,
            libraryTopo / levelsMs,
            scratch.m_LevelCount
        );
    }
    graph::DestroyGraph(g);
}
}  // namespace

int main(int argc, char** argv)
{
    u32 repeat = DEFAULT_REPEAT;
    u32 nodeCount = DEFAULT_NODE_COUNT;
    std::vector<u32> widths(std::begin(DEFAULT_WIDTHS), std::end(DEFAULT_WIDTHS));
    for (int i = 1; i < argc; ++i)
    {
        if (std::strcmp(argv[i], "--repeat") == 0 && i + 1 < argc)
        {
            repeat = static_cast<u32>(std::atoi(argv[++i]));
        }
        else if (std::strcmp(argv[i], "--nodes") == 0 && i + 1 < argc)
        {
            nodeCount = static_cast<u32>(std::atoi(argv[++i]));
        }
        else if (std::strcmp(argv[i], "--width") == 0 && i + 1 < argc)
        {
            widths.clear();
            for (const char* cursor = argv[++i]; *cursor;)
            {
                widths.push_back(static_cast<u32>(std::strtoul(cursor, const_cast<char**>(&cursor), 10)));
                if (*cursor == ',')
                {
                    ++cursor;
                }
            }
        }
    }
    for (const u32 width : widths)
    {
        RunShape(nodeCount, width, repeat);
    }
    return 0;
}
