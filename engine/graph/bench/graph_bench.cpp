// engine/graph/bench/graph_bench.cpp
// graph_bench: DOD tables vs entity store variant on insert, delete, validate and topo sort of layered DAGs (1k/10k/100k nodes).
//
// Usage: graph_bench [--repeat N] [--sizes 1000,10000,100000]
// Each cell is the best of N runs (default 5) on a freshly built graph. Not a CTest test; build it in Release.
// Paradigm: DOD for the data (plain vectors, enums, free functions) plus Template machinery for the driver: RunOnce and
// Measure are templates over the graph type and an adapter, so the DOD graph (graph::) and the entity store variant
// (graph::entity_variant, engine/entities) run the very same driver code and only the library behind the adapter differs.
// What it measures, per flavour and per size (nodes arranged in layers of LAYER_WIDTH, 2 inputs and 1 output per node):
//   insert   AddNode + two AddLink per node (each AddLink includes its CanLink cycle check), history on.
//   topo     a cold TopoOrder (one Kahn rebuild of the cache).
//   validate Validate right after one more node was added, so it pays the Kahn pass itself (no cache read).
//   delete   RemoveNode for DELETE_PERCENT of the nodes, each with its links (seeded shuffle), history on.
// Why: the DOD graph is the real one (plan decision); this proves the cost of the entity store flavour: every hop
// pays an entity-table lookup and every edit pays a command-buffer flush. The numbers (MSVC, clang-cl, GCC) are
// recorded in engine/graph/README.md, section "DOD vs entity store", subsection "Measurements". It also checks the results
// (no validation issues, all nodes ordered), so a wrong graph cannot produce a good-looking number.
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#include <graph/entity_variant/graph_entity_variant.h>
#include <graph/graph.h>

namespace
{
constexpr u32 LAYER_WIDTH = 100;  // nodes per layer; links only go from layer L-1 to layer L
constexpr u32 DELETE_PERCENT = 10;  // share of nodes removed in the delete measurement
constexpr u32 SEED = 0x2545f491u;  // fixed: every run deletes the same nodes
constexpr u32 DEFAULT_REPEAT = 5;
constexpr graph::TypeId FLOAT = 0;
constexpr graph::TypeId INPUTS[] = { FLOAT, FLOAT };
constexpr graph::TypeId OUTPUTS[] = { FLOAT };

// The four measured operations; also the column order of the result arrays.
enum class Op : u8
{
    INSERT,
    DELETE,
    VALIDATE,
    TOPO,
    COUNT,
};

constexpr const char* OP_NAMES[] = { "insert", "delete", "validate", "topo" };

using Clock = std::chrono::steady_clock;

f64 MillisSince(Clock::time_point start)
{
    return std::chrono::duration<f64, std::milli>(Clock::now() - start).count();
}

// xorshift32: a fixed generator, so every run and every compiler deletes the same nodes.
u32 Next(u32& state)
{
    state ^= state << 13;
    state ^= state >> 17;
    state ^= state << 5;
    return state;
}

// Seeded Fisher-Yates over node positions; the first `count` entries are the nodes to delete.
std::vector<u32> PickVictims(u32 nodeCount, u32 count)
{
    std::vector<u32> positions(nodeCount);
    for (u32 i = 0; i < nodeCount; ++i)
    {
        positions[i] = i;
    }
    u32 state = SEED;
    for (u32 i = nodeCount; i > 1; --i)
    {
        const u32 j = Next(state) % i;
        const u32 t = positions[i - 1];
        positions[i - 1] = positions[j];
        positions[j] = t;
    }
    positions.resize(count);
    return positions;
}

// One run of the four measurements on flavour G (graph or graph::entity_variant). Templated, so both flavours run the very
// same driver code and only the library behind the namespace differs.
template <typename GraphT, typename Api>
void RunOnce(u32 nodeCount, f64 (&ms)[static_cast<u32>(Op::COUNT)])
{
    graph::GraphDesc desc;
    desc.rules = graph::TypeRulesCreate(1);
    GraphT g = Api::Create(desc);
    std::vector<graph::NodeHandle> nodes(nodeCount);

    // Insert: nodes layer by layer, each input linked to a node of the previous layer (about 2 links per node).
    Clock::time_point start = Clock::now();
    for (u32 i = 0; i < nodeCount; ++i)
    {
        Api::AddNode(g, { .kind = i, .inputs = INPUTS, .outputs = OUTPUTS }, &nodes[i]);
        if (i >= LAYER_WIDTH)
        {
            const u32 layerStart = i - i % LAYER_WIDTH;
            const u32 column = i % LAYER_WIDTH;
            const u32 a = layerStart - LAYER_WIDTH + column;
            const u32 b = layerStart - LAYER_WIDTH + (column * 7 + 3) % LAYER_WIDTH;
            Api::AddLink(g, Api::Out(g, nodes[a]), Api::In(g, nodes[i], 0));
            Api::AddLink(g, Api::Out(g, nodes[b]), Api::In(g, nodes[i], 1));
        }
    }
    ms[static_cast<u32>(Op::INSERT)] = MillisSince(start);

    // Topo first: a cold rebuild of the cache. Then one isolated node bumps the structure version, so Validate pays
    // for its own cycle check (it runs the same Kahn pass) instead of reading the cache just built.
    start = Clock::now();
    const u32 ordered = Api::Topo(g);
    ms[static_cast<u32>(Op::TOPO)] = MillisSince(start);

    graph::NodeHandle isolated;
    Api::AddNode(g, { .kind = nodeCount, .outputs = OUTPUTS }, &isolated);
    start = Clock::now();
    const u32 issues = Api::Validate(g);
    ms[static_cast<u32>(Op::VALIDATE)] = MillisSince(start);
    if (issues != 0 || ordered != nodeCount)
    {
        std::fprintf
        (
            stderr,
            "graph_bench: unexpected result (issues %u, ordered %u of %u)\n",
            issues,
            ordered,
            nodeCount
        );
        std::exit(1);
    }

    const std::vector<u32> victims = PickVictims(nodeCount, nodeCount * DELETE_PERCENT / 100);
    start = Clock::now();
    for (u32 position : victims)
    {
        Api::RemoveNode(g, nodes[position]);
    }
    ms[static_cast<u32>(Op::DELETE)] = MillisSince(start);
    Api::Destroy(g);
}

// Thin adapters so RunOnce can name the flavour's free functions through one type parameter.
// DodApi forwards to the DOD tables (graph.h); EntityApi below forwards to graph::entity_variant. They only rename, no extra work.
struct DodApi
{
    static graph::Graph Create(const graph::GraphDesc& d)
    {
        return graph::GraphCreate(d);
    }
    static void Destroy(graph::Graph& g)
    {
        graph::GraphDestroy(g);
    }
    static void AddNode(graph::Graph& g, const graph::NodeDesc& d, graph::NodeHandle* n)
    {
        graph::AddNode(g, d, n);
    }
    static void AddLink(graph::Graph& g, graph::SocketHandle f, graph::SocketHandle t)
    {
        graph::AddLink(g, f, t, nullptr);
    }
    static void RemoveNode(graph::Graph& g, graph::NodeHandle n)
    {
        graph::RemoveNode(g, n);
    }
    static graph::SocketHandle Out(const graph::Graph& g, graph::NodeHandle n)
    {
        return graph::FindSocket(g, n, graph::Direction::OUTPUT, 0);
    }
    static graph::SocketHandle In(const graph::Graph& g, graph::NodeHandle n, u32 slot)
    {
        return graph::FindSocket(g, n, graph::Direction::INPUT, slot);
    }
    static u32 Validate(graph::Graph& g)
    {
        return graph::Validate(g, nullptr, 0);
    }
    static u32 Topo(graph::Graph& g)
    {
        std::span<const graph::NodeHandle> order;
        graph::TopoOrder(g, &order);
        return static_cast<u32>(order.size());
    }
};

struct EntityApi
{
    using G = graph::entity_variant::Graph;
    static G Create(const graph::GraphDesc& d)
    {
        return graph::entity_variant::GraphCreate(d);
    }
    static void Destroy(G& g)
    {
        graph::entity_variant::GraphDestroy(g);
    }
    static void AddNode(G& g, const graph::NodeDesc& d, graph::NodeHandle* n)
    {
        graph::entity_variant::AddNode(g, d, n);
    }
    static void AddLink(G& g, graph::SocketHandle f, graph::SocketHandle t)
    {
        graph::entity_variant::AddLink(g, f, t, nullptr);
    }
    static void RemoveNode(G& g, graph::NodeHandle n)
    {
        graph::entity_variant::RemoveNode(g, n);
    }
    static graph::SocketHandle Out(const G& g, graph::NodeHandle n)
    {
        return graph::entity_variant::FindSocket(g, n, graph::Direction::OUTPUT, 0);
    }
    static graph::SocketHandle In(const G& g, graph::NodeHandle n, u32 slot)
    {
        return graph::entity_variant::FindSocket(g, n, graph::Direction::INPUT, slot);
    }
    static u32 Validate(G& g)
    {
        return graph::entity_variant::Validate(g, nullptr, 0);
    }
    static u32 Topo(G& g)
    {
        std::span<const graph::NodeHandle> order;
        graph::entity_variant::TopoOrder(g, &order);
        return static_cast<u32>(order.size());
    }
};

// Best of `repeat` runs per operation; each run builds a fresh graph, so no run profits from another's warm tables.
template <typename GraphT, typename Api>
void Measure(u32 nodeCount, u32 repeat, f64 (&best)[static_cast<u32>(Op::COUNT)])
{
    for (f64& cell : best)
    {
        cell = 1e30;
    }
    for (u32 run = 0; run < repeat; ++run)
    {
        f64 ms[static_cast<u32>(Op::COUNT)] = {};
        RunOnce<GraphT, Api>(nodeCount, ms);
        for (u32 op = 0; op < static_cast<u32>(Op::COUNT); ++op)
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
        "%-9s %8s | %10s %10s | %10s %10s | %7s\n",
        "op",
        "nodes",
        "DOD ms",
        "DOD ns/n",
        "entity store ms",
        "entity store ns/n",
        "Entities/DOD"
    );
    for (u32 nodeCount : sizes)
    {
        f64 dod[static_cast<u32>(Op::COUNT)];
        f64 entities[static_cast<u32>(Op::COUNT)];
        Measure<graph::Graph, DodApi>(nodeCount, repeat, dod);
        Measure<graph::entity_variant::Graph, EntityApi>(nodeCount, repeat, entities);
        for (u32 op = 0; op < static_cast<u32>(Op::COUNT); ++op)
        {
            // ns per node of the graph; delete: per removed node (each removal also takes its links)
            const u32 perCount = op == static_cast<u32>(Op::DELETE) ? nodeCount * DELETE_PERCENT / 100 : nodeCount;
            const f64 toNs = 1e6 / (perCount ? perCount : 1);
            std::printf
            (
                "%-9s %8u | %10.3f %10.1f | %10.3f %10.1f | %7.2f\n",
                OP_NAMES[op],
                nodeCount,
                dod[op],
                dod[op] * toNs,
                entities[op],
                entities[op] * toNs,
                dod[op] > 0 ? entities[op] / dod[op] : 0.0
            );
        }
    }
    return 0;
}
