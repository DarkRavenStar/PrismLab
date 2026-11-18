// source/render/tests/RenderSystemsTests.cpp
// Proves the render systems are real users of the shared job system: results byte-equal to the serial reference at every
// worker count and steal seed, and the job system's ParallelFor item counter moves by exactly the rows the system owns.
// A system that looped on its own instead of calling ParallelFor would leave the counter at zero and fail here.
#include <vector>

#include <jobs/JobSystem.h>
#include <render/Cull.h>
#include <render/RenderSystems.h>
#include <render/SceneTables.h>
#include <render/StressScene.h>
#include <test/TestFramework.h>

using namespace render;

namespace
{
constexpr u32 SYSTEM_TEST_INSTANCE_COUNT = 20000;  // several chunks of CULL_MINIMUM_ITEMS_PER_JOB rows
constexpr u32 WORKER_COUNTS[] = { 0, 1, 8 };
constexpr u32 STEAL_SEEDS[] = { 1, 2, 3 };

bool SameItems(const std::vector<DrawItem>& a, const std::vector<DrawItem>& b)
{
    if (a.size() != b.size())
    {
        return false;
    }
    for (size_t i = 0; i < a.size(); ++i)
    {
        if (a[i].m_Key != b[i].m_Key || a[i].m_InstanceRow != b[i].m_InstanceRow)
        {
            return false;
        }
    }
    return true;
}

struct SystemFixture
{
    StressScene m_Scene;
    CullView m_View;

    SystemFixture()
    {
        CreateStressScene(m_Scene, { .m_InstanceCount = SYSTEM_TEST_INSTANCE_COUNT }, 1.0f);
        m_View = MakeCullView(m_Scene.m_ViewProjection, m_Scene.m_CameraPosition, m_Scene.m_FarDistance, PassKind::FORWARD);
    }
    ~SystemFixture()
    {
        DestroyStressScene(m_Scene);
    }
};
}  // namespace

TEST_CASE(RenderSystemsMatchTheSerialReferenceAtEveryWorkerCountAndSeed)
{
    SystemFixture fixture;
    const InstanceTable& table = fixture.m_Scene.m_Instances;
    const MaterialTable& materials = fixture.m_Scene.m_Materials;

    FrameScratch referenceScratch;
    DrawList referenceStream;
    FrameStats referenceStats;
    PrepareDrawStream(table, materials, fixture.m_View, referenceScratch, referenceStream, referenceStats);
    TEST_REQUIRE(referenceStats.m_InstancesVisible > 0);

    for (const u32 workers : WORKER_COUNTS)
    {
        for (const u32 seed : STEAL_SEEDS)
        {
            jobs::JobSystem jobSystem({ .m_WorkerThreadCount = workers, .m_RandomSeedForTakingJobs = seed });
            const RenderContext context{ .m_Jobs = &jobSystem };
            FrameScratch scratch;
            DrawList stream;
            FrameStats stats;
            PrepareDrawStreamSystem(context, table, materials, fixture.m_View, scratch, stream, stats);
            TEST_CHECK(scratch.m_VisibleRows == referenceScratch.m_VisibleRows);
            TEST_CHECK(SameItems(scratch.m_Items, referenceScratch.m_Items));
            TEST_CHECK(stream.m_Words == referenceStream.m_Words);
            TEST_CHECK(stream.m_InstanceRows == referenceStream.m_InstanceRows);
            TEST_CHECK(stats.m_InstancesVisible == referenceStats.m_InstancesVisible);
            TEST_CHECK(stats.m_DrawCalls == referenceStats.m_DrawCalls);
        }
    }
}

TEST_CASE(RenderSystemsCountTheirRowsInTheJobSystem)
{
    SystemFixture fixture;
    const InstanceTable& table = fixture.m_Scene.m_Instances;
    const u32 rows = InstanceRowCount(table);
    for (const u32 workers : WORKER_COUNTS)
    {
        jobs::JobSystem jobSystem(workers);
        const RenderContext context{ .m_Jobs = &jobSystem };
        FrameScratch scratch;

        // Cull: one item per instance row for the cull pass, one per chunk for the gather pass.
        const jobs::JobStats beforeCull = jobSystem.Stats();
        CullSystem(context, table, fixture.m_View, scratch, scratch.m_VisibleRows);
        const jobs::JobStats afterCull = jobSystem.Stats();
        const u32 minimumItemsPerJob = CullMinimumItemsPerJob(rows, jobSystem.ThreadCount());
        const u32 chunks = (rows + minimumItemsPerJob - 1) / minimumItemsPerJob;
        TEST_CHECK(afterCull.m_ParallelForItemCount - beforeCull.m_ParallelForItemCount == static_cast<u64>(rows) + chunks);
        TEST_CHECK(afterCull.m_ParallelForCallCount - beforeCull.m_ParallelForCallCount == 2);

        // Keys: one item per visible row.
        const u32 visibleCount = static_cast<u32>(scratch.m_VisibleRows.size());
        TEST_REQUIRE(visibleCount > 0);
        DrawItemSystem(context, table, fixture.m_Scene.m_Materials, fixture.m_View, scratch.m_VisibleRows, scratch.m_Items);
        const jobs::JobStats afterItems = jobSystem.Stats();
        TEST_CHECK(afterItems.m_ParallelForItemCount - afterCull.m_ParallelForItemCount == visibleCount);

        // Sort: every ParallelFor of the sort covers all items (a histogram scan, then per pass a count and a scatter).
        SortSystem(context, scratch.m_Items, scratch);
        const jobs::JobStats afterSort = jobSystem.Stats();
        const u64 sortItems = afterSort.m_ParallelForItemCount - afterItems.m_ParallelForItemCount;
        TEST_CHECK(sortItems >= visibleCount && sortItems % visibleCount == 0);
    }
}
