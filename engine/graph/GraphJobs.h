// engine/graph/GraphJobs.h
// Runs a function over the nodes of a graph level by level on the application's job system (jobs/JobSystem.h). The levels come
// from TopologicalLevels (Graph.h). Nodes of one level never depend on each other, so each level is one ParallelFor; the next
// level starts after the previous one is complete, which is the dependency order. The function reads what earlier levels wrote
// and writes only data owned by its node, so no locks are needed and the result does not depend on the worker count.
#pragma once

#include <graph/Graph.h>
#include <jobs/JobSystem.h>

namespace graph
{
// fn(NodeHandle node, u32 level) is called once per node. `minimumItemsPerJob` is the smallest number of nodes one job takes.
template <typename Function>
void ForEachNodeByLevel(jobs::JobSystem& jobSystem, const NodeLevels& levels, u32 minimumItemsPerJob, Function&& function)
{
    const u32 levelCount = LevelCount(levels);
    for (u32 level = 0; level < levelCount; ++level)
    {
        const u32 first = levels.m_LevelStart[level];
        const u32 count = levels.m_LevelStart[level + 1] - first;
        jobs::ParallelFor(
            jobSystem,
            "graph::Level",
            count,
            minimumItemsPerJob,
            [&](u32 begin, u32 end, u32)
            {
                for (u32 i = begin; i < end; ++i)
                {
                    function(levels.m_Nodes[first + i], level);
                }
            }
        );
    }
}
}  // namespace graph
