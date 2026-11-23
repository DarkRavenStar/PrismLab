// Engine/Graph/Tests/LevelTests.cpp
// TopologicalLevels equals a serial reference on random graphs, and ForEachNodeByLevel is a real user of the job system:
// the same result at 0, 1 and 8 workers and one ParallelFor item per node.
#include <algorithm>
#include <utility>
#include <vector>

#include "doctest/doctest.h"

#include "Graph/Graph.h"
#include "Graph/GraphJobs.h"

namespace
{
using graph::Direction;
using graph::Error;
using graph::NodeHandle;
using graph::SocketTypeId;

constexpr SocketTypeId FLOAT = 0;
constexpr SocketTypeId ONE_FLOAT[] = { FLOAT };
constexpr SocketTypeId TWO_FLOATS[] = { FLOAT, FLOAT };
constexpr u32 FUZZ_SEEDS[] = { 1, 2, 3, 7, 11, 42, 1234, 99991 };
constexpr u32 FUZZ_NODE_COUNT = 300;
constexpr u32 INPUTS_PER_NODE = 2;
constexpr u32 LINK_ONE_IN_N = 3;  // an input is left open one time in three
constexpr u32 WORKER_COUNTS[] = { 0, 1, 8 };
constexpr u32 NODE_ITEMS_PER_JOB = 4;

struct Xorshift
{
    u32 m_State;
    u32 Next()
    {
        m_State ^= m_State << 13;
        m_State ^= m_State >> 17;
        m_State ^= m_State << 5;
        return m_State;
    }
};

graph::Graph MakeDag(u32 seed, std::vector<NodeHandle>& nodes)
{
    graph::GraphDesc desc;
    desc.m_NodeCapacity = 8;
    desc.m_SocketCapacity = 8;
    desc.m_LinkCapacity = 8;
    desc.m_TypeRules = graph::MakeTypeRules(1, true);
    desc.m_ShouldRecordHistory = false;
    graph::Graph g = graph::CreateGraph(desc);
    Xorshift rng = { seed };
    for (u32 i = 0; i < FUZZ_NODE_COUNT; ++i)
    {
        NodeHandle node;
        const graph::NodeDesc nodeDesc = { .m_Type = 1, .m_Parameter = 0.0f, .m_InputTypes = TWO_FLOATS, .m_OutputTypes = ONE_FLOAT };
        REQUIRE(graph::AddNode(g, nodeDesc, &node) == Error::NONE);
        nodes.push_back(node);
        for (u32 slot = 0; slot < INPUTS_PER_NODE && i > 0; ++slot)
        {
            if (rng.Next() % LINK_ONE_IN_N != 0)
            {
                const NodeHandle from = nodes[rng.Next() % i];
                REQUIRE(graph::AddLink(g, graph::FindSocket(g, from, Direction::OUTPUT, 0), graph::FindSocket(g, node, Direction::INPUT, slot), nullptr) == Error::NONE);
            }
        }
    }
    return g;
}

// The links as (from node slot, to node slot) pairs, read through the public API only.
std::vector<std::pair<u32, u32>> NodeEdges(const graph::Graph& g)
{
    std::vector<graph::LinkHandle> links;
    graph::ListLinks(g, links);
    std::vector<std::pair<u32, u32>> edges;
    for (const graph::LinkHandle link : links)
    {
        graph::LinkRecord record;
        graph::GetLink(g, link, &record);
        graph::SocketRecord from;
        graph::SocketRecord to;
        graph::GetSocket(g, record.m_FromSocket, &from);
        graph::GetSocket(g, record.m_ToSocket, &to);
        edges.push_back({ from.m_Node.m_Index, to.m_Node.m_Index });
    }
    return edges;
}

// Serial reference: the longest chain of predecessors by repeated relaxation over the link list, no topological order used.
std::vector<u32> ReferenceLevels(const graph::Graph& g)
{
    const std::vector<std::pair<u32, u32>> edges = NodeEdges(g);
    std::vector<u32> level(FUZZ_NODE_COUNT * 2, 0);
    for (bool isChanged = true; isChanged;)
    {
        isChanged = false;
        for (const auto& [from, to] : edges)
        {
            if (level[to] < level[from] + 1)
            {
                level[to] = level[from] + 1;
                isChanged = true;
            }
        }
    }
    return level;
}
}  // namespace

TEST_CASE("TopologicalLevelsEqualASerialReferenceOnRandomGraphs")
{
    for (const u32 seed : FUZZ_SEEDS)
    {
        std::vector<NodeHandle> nodes;
        graph::Graph g = MakeDag(seed, nodes);
        graph::NodeLevels levels;
        REQUIRE(graph::TopologicalLevels(g, &levels) == Error::NONE);
        CHECK(levels.m_Nodes.size() == nodes.size());
        const std::vector<u32> reference = ReferenceLevels(g);
        for (u32 level = 0; level < graph::LevelCount(levels); ++level)
        {
            for (u32 i = levels.m_LevelStart[level]; i < levels.m_LevelStart[level + 1]; ++i)
            {
                CHECK(reference[levels.m_Nodes[i].m_Index] == level);
                if (i > levels.m_LevelStart[level])
                {
                    CHECK(levels.m_Nodes[i - 1].m_Index < levels.m_Nodes[i].m_Index);  // ascending slot index inside a level
                }
            }
        }
        graph::DestroyGraph(g);
    }
}

TEST_CASE("ForEachNodeByLevelRunsOnTheJobSystemAndGivesTheSameResultAtEveryWorkerCount")
{
    std::vector<NodeHandle> nodes;
    graph::Graph g = MakeDag(FUZZ_SEEDS[0], nodes);
    graph::NodeLevels levels;
    REQUIRE(graph::TopologicalLevels(g, &levels) == Error::NONE);
    const std::vector<u32> reference = ReferenceLevels(g);
    std::vector<std::vector<u32>> predecessors(reference.size());
    for (const auto& [from, to] : NodeEdges(g))
    {
        predecessors[to].push_back(from);
    }
    for (const u32 workers : WORKER_COUNTS)
    {
        jobs::JobSystem jobSystem(workers);
        // Each node computes its level from the values its predecessors wrote: right only if a level runs after the one before.
        std::vector<u32> value(reference.size(), 0);
        const jobs::JobStats before = jobs::GetJobStats(jobSystem);
        graph::ForEachNodeByLevel(
            jobSystem,
            levels,
            NODE_ITEMS_PER_JOB,
            [&](NodeHandle node, u32)
            {
                u32 best = 0;
                for (const u32 predecessor : predecessors[node.m_Index])
                {
                    best = std::max(best, value[predecessor] + 1);
                }
                value[node.m_Index] = best;
            }
        );
        const jobs::JobStats after = jobs::GetJobStats(jobSystem);
        CHECK(after.m_ParallelForItemCount - before.m_ParallelForItemCount == nodes.size());
        CHECK(after.m_ParallelForCallCount - before.m_ParallelForCallCount == graph::LevelCount(levels));
        for (const NodeHandle node : nodes)
        {
            CHECK(value[node.m_Index] == reference[node.m_Index]);
        }
    }
    graph::DestroyGraph(g);
}
