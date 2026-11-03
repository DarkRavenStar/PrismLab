// engine/graph/bench/GraphBench.cpp
// graph_bench: insert, delete, validate and topological sort of layered DAGs (1k/10k/100k nodes) on the graph tables.
//
// Usage: graph_bench [--repeat N] [--sizes 1000,10000,100000]
// Each cell is the best of N runs (default 5) on a freshly built graph. Not a CTest test; build it in Release.
// What it measures, per size (nodes arranged in layers of LAYER_WIDTH, 2 inputs and 1 output per node):
//   insert   AddNode + two AddLink per node (each AddLink includes its CanLink cycle check), history on.
//   topo     a cold TopologicalOrder (one Kahn rebuild of the cache).
//   validate Validate right after one more node was added, so it pays the Kahn pass itself (no cache read).
//   delete   RemoveNode for DELETE_PERCENT of the nodes, each with its links (seeded shuffle), history on.
// It also checks the results (no validation issues, all nodes ordered), so a wrong graph cannot produce a good-looking
// number.
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <span>
#include <vector>

#include <graph/Graph.h>

namespace
{
constexpr u32 LAYER_WIDTH = 100;  // nodes per layer; links only go from layer L-1 to layer L
constexpr u32 DELETE_PERCENT = 10;  // share of nodes removed in the delete measurement
constexpr u32 SEED = 0x2545f491u;  // fixed: every run deletes the same nodes
constexpr u32 DEFAULT_REPEAT = 5;
constexpr graph::SocketTypeId FLOAT = 0;
constexpr graph::SocketTypeId INPUTS[] = { FLOAT, FLOAT };
constexpr graph::SocketTypeId OUTPUTS[] = { FLOAT };

// The four measured operations; also the column order of the result arrays.
enum class Operation : u8
{
    INSERT,
    DELETE,
    VALIDATE,
    TOPO,
    STRING_COUNT,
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
void RunOnce(u32 nodeCount, f64 (&ms)[static_cast<u32>(Operation::STRING_COUNT)])
{
    graph::GraphDesc desc;
    desc.m_TypeRules = graph::MakeTypeRules(1);
    graph::Graph g = graph::CreateGraph(desc);
    std::vector<graph::NodeHandle> nodes(nodeCount);

    // Insert: nodes layer by layer, each input linked to a node of the previous layer (about 2 links per node).
    Clock::time_point start = Clock::now();
    for (u32 i = 0; i < nodeCount; ++i)
    {
        graph::AddNode(g, { .m_Kind = i, .m_InputTypes = INPUTS, .m_OutputTypes = OUTPUTS }, &nodes[i]);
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
    graph::AddNode(g, { .m_Kind = nodeCount, .m_OutputTypes = OUTPUTS }, &isolated);
    start = Clock::now();
    const u32 issueCount = graph::Validate(g, nullptr, 0);
    ms[static_cast<u32>(Operation::VALIDATE)] = MillisecondsSince(start);
    if (issueCount != 0 || orderedCount != nodeCount)
    {
        std::fprintf
        (
            stderr,
            "graph_bench: unexpected result (issues %u, ordered %u of %u)\n",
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
void Measure(u32 nodeCount, u32 repeat, f64 (&best)[static_cast<u32>(Operation::STRING_COUNT)])
{
    for (f64& cell : best)
    {
        cell = 1e30;
    }
    for (u32 run = 0; run < repeat; ++run)
    {
        f64 ms[static_cast<u32>(Operation::STRING_COUNT)] = {};
        RunOnce(nodeCount, ms);
        for (u32 op = 0; op < static_cast<u32>(Operation::STRING_COUNT); ++op)
        {
            best[op] = ms[op] < best[op] ? ms[op] : best[op];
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
}  // namespace

int main(int argc, char** argv)
{
    u32 repeat = DEFAULT_REPEAT;
    std::vector<u32> sizes = { 1000, 10000, 100000 };
    for (int i = 1; i + 1 < argc; i += 2)
    {
        if (std::strcmp(argv[i], "--repeat") == 0)
        {
            repeat = static_cast<u32>(std::strtoul(argv[i + 1], nullptr, 10));
        }
        else if (std::strcmp(argv[i], "--sizes") == 0)
        {
            sizes.clear();
            for (char* cursor = argv[i + 1]; *cursor;)
            {
                sizes.push_back(static_cast<u32>(std::strtoul(cursor, &cursor, 10)));
                cursor += *cursor == ',' ? 1 : 0;
            }
        }
    }
    repeat = repeat ? repeat : 1;
    std::printf
    (
        "graph_bench: %s, best of %u, layered DAG width %u, 2 links/node, delete %u%% (seeded)\n",
        BuildConfig(),
        repeat,
        LAYER_WIDTH,
        DELETE_PERCENT
    );
    std::printf
    (
        "%-9s %8s | %10s %10s\n",
        "op",
        "nodes",
        "ms",
        "ns/n"
    );
    for (u32 nodeCount : sizes)
    {
        f64 best[static_cast<u32>(Operation::STRING_COUNT)];
        Measure(nodeCount, repeat, best);
        for (u32 op = 0; op < static_cast<u32>(Operation::STRING_COUNT); ++op)
        {
            // ns per node of the graph; delete: per removed node (each removal also takes its links)
            const u32 perCount = op == static_cast<u32>(Operation::DELETE) ? nodeCount * DELETE_PERCENT / 100 : nodeCount;
            const f64 toNs = 1e6 / (perCount ? perCount : 1);
            std::printf
            (
                "%-9s %8u | %10.3f %10.1f\n",
                OPERATION_NAMES[op],
                nodeCount,
                best[op],
                best[op] * toNs
            );
        }
    }
    return 0;
}
