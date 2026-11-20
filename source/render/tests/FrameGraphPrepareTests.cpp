// source/render/tests/FrameGraphPrepareTests.cpp
// Host-free tests of the frame graph's CPU preparation: a culled pass's prepare never runs, every surviving prepare is one job
// on the job system passed down (the overlap and job-count tests fail if the work runs on the caller's own loop instead), and
// recording sees what the prepare wrote. tests/FrameGraphPrepareGpuTest.cpp checks the same through ExecuteFrameGraph and RenderScene.
#include <atomic>
#include <chrono>
#include <functional>
#include <string>
#include <thread>
#include <vector>

#include <jobs/JobSystem.h>
#include <render/RenderSystems.h>
#include <render/framegraph/FrameGraph.h>
#include <test/TestFramework.h>

using namespace render;

namespace
{
constexpr u32 TEXTURE_SIZE = 64;
constexpr u32 OVERLAP_WORKER_COUNT = 2;
constexpr auto OVERLAP_TIMEOUT = std::chrono::seconds(10);

FrameGraphTextureDesc MakeTargetDesc(const char* name)
{
    return { .m_DebugName = name, .m_Width = TEXTURE_SIZE, .m_Height = TEXTURE_SIZE, .m_Format = TextureFormat::RGBA8 };
}

void DoNotRecord(const FrameGraphPassContext&)
{
}

// A pass drawing to its own imported target, which is marked as an output when `isOutput` (otherwise nothing reads the pass and it is culled).
void AddTargetPass(FrameGraph& graph, const char* name, bool isOutput, const std::function<void()>& prepare)
{
    const FrameGraphTexture target = ImportTexture(graph, MakeTargetDesc(name), false, 1);
    if (isOutput)
    {
        MarkOutput(graph, target);
    }
    FrameGraphPassBuilder builder = BeginPass(graph, name);
    WriteColorAttachment(builder, target, { .m_HasClear = true });
    if (prepare)  // an empty function: a pass without CPU work
    {
        SetPassPrepare(builder, prepare);
    }
    SetPassExecute(builder, DoNotRecord);
}

// Blocks until `other` is set, or the timeout passes: only another thread running at the same time can set it.
bool WaitForOther(const std::atomic<bool>& other)
{
    const auto deadline = std::chrono::steady_clock::now() + OVERLAP_TIMEOUT;
    while (!other.load(std::memory_order_acquire))
    {
        if (std::chrono::steady_clock::now() >= deadline)
        {
            return false;
        }
        std::this_thread::yield();
    }
    return true;
}
}  // namespace

TEST_CASE(PrepareOfACulledPassNeverRuns)
{
    for (const u32 workerCount : { 0u, 2u })
    {
        jobs::JobSystem jobSystem(workerCount);
        const RenderContext context = { .m_Jobs = &jobSystem };
        FrameGraph graph;
        FrameGraphPool pool;
        ResetFrameGraph(graph);
        std::atomic<u32> keptRuns{ 0 };
        std::atomic<u32> culledRuns{ 0 };
        AddTargetPass(graph, "Kept", true, [&] { keptRuns.fetch_add(1); });
        AddTargetPass(graph, "Culled", false, [&] { culledRuns.fetch_add(1); });
        TEST_REQUIRE(CompileFrameGraph(graph, pool));
        TEST_CHECK(graph.m_Stats.m_CulledPassCount == 1);
        const u64 executedBefore = jobSystem.Stats().m_ExecutedCount;
        TEST_CHECK(RunFrameGraphPrepares(graph, context) == 1);
        TEST_CHECK(keptRuns.load() == 1);
        TEST_CHECK(culledRuns.load() == 0);
        TEST_CHECK(jobSystem.Stats().m_ExecutedCount - executedBefore == 1);
    }
}

// The guard against prepare work bypassing the job system: each prepare waits until the other has started, which only two
// threads can do. A plain loop over the passes on the calling thread would time out and fail both checks.
TEST_CASE(PreparesOfIndependentPassesOverlapOnTheJobSystem)
{
    jobs::JobSystem jobSystem(OVERLAP_WORKER_COUNT);
    const RenderContext context = { .m_Jobs = &jobSystem };
    FrameGraph graph;
    FrameGraphPool pool;
    ResetFrameGraph(graph);
    std::atomic<bool> firstStarted{ false };
    std::atomic<bool> secondStarted{ false };
    std::atomic<bool> firstSawSecond{ false };
    std::atomic<bool> secondSawFirst{ false };
    AddTargetPass
    (
        graph,
        "First",
        true,
        [&]
        {
            firstStarted.store(true, std::memory_order_release);
            firstSawSecond.store(WaitForOther(secondStarted));
        }
    );
    AddTargetPass
    (
        graph,
        "Second",
        true,
        [&]
        {
            secondStarted.store(true, std::memory_order_release);
            secondSawFirst.store(WaitForOther(firstStarted));
        }
    );
    TEST_REQUIRE(CompileFrameGraph(graph, pool));
    TEST_CHECK(RunFrameGraphPrepares(graph, context) == 2);
    TEST_CHECK(firstSawSecond.load());
    TEST_CHECK(secondSawFirst.load());
}

TEST_CASE(OneJobPerSurvivingPrepareAndNoneWithoutPrepare)
{
    constexpr u32 PREPARED_PASS_COUNT = 5;
    jobs::JobSystem jobSystem(OVERLAP_WORKER_COUNT);
    const RenderContext context = { .m_Jobs = &jobSystem };
    FrameGraph graph;
    FrameGraphPool pool;
    ResetFrameGraph(graph);
    std::atomic<u32> runs{ 0 };
    std::vector<std::string> names;
    for (u32 i = 0; i < PREPARED_PASS_COUNT; ++i)
    {
        names.push_back("Prepared" + std::to_string(i));
        AddTargetPass(graph, names.back().c_str(), true, [&] { runs.fetch_add(1); });
    }
    AddTargetPass(graph, "NoPrepare", true, std::function<void()>{});
    TEST_REQUIRE(CompileFrameGraph(graph, pool));
    const u64 executedBefore = jobSystem.Stats().m_ExecutedCount;
    TEST_CHECK(RunFrameGraphPrepares(graph, context) == PREPARED_PASS_COUNT);
    TEST_CHECK(runs.load() == PREPARED_PASS_COUNT);
    TEST_CHECK(jobSystem.Stats().m_ExecutedCount - executedBefore == PREPARED_PASS_COUNT);
}

// Two passes merged into one render pass are one compiled pass but two prepares.
TEST_CASE(EveryPassMergedIntoARenderPassIsPrepared)
{
    jobs::JobSystem jobSystem(OVERLAP_WORKER_COUNT);
    const RenderContext context = { .m_Jobs = &jobSystem };
    FrameGraph graph;
    FrameGraphPool pool;
    ResetFrameGraph(graph);
    const FrameGraphTexture target = ImportTexture(graph, MakeTargetDesc("Target"), false, 1);
    MarkOutput(graph, target);
    std::atomic<u32> runs{ 0 };
    AddPass
    (
        graph,
        "Opaque",
        [target](FrameGraphPassBuilder& builder)
        {
            WriteColorAttachment(builder, target, { .m_HasClear = true });
        },
        [&] { runs.fetch_add(1); },
        DoNotRecord
    );
    AddPass
    (
        graph,
        "Transparent",
        [target](FrameGraphPassBuilder& builder)
        {
            WriteColorAttachment(builder, target, { .m_KeepsContents = true });
        },
        [&] { runs.fetch_add(1); },
        DoNotRecord
    );
    TEST_REQUIRE(CompileFrameGraph(graph, pool));
    TEST_CHECK(graph.m_Stats.m_RenderPassCount == 1);
    TEST_CHECK(graph.m_Stats.m_MergedPassCount == 1);
    TEST_CHECK(RunFrameGraphPrepares(graph, context) == 2);
    TEST_CHECK(runs.load() == 2);
}

TEST_CASE(WithoutAJobSystemPreparesRunInPlanOrderOnTheCaller)
{
    FrameGraph graph;
    FrameGraphPool pool;
    ResetFrameGraph(graph);
    // Not passed to the prepares: it only answers which thread is running (index 0 is this thread, the one that created it).
    jobs::JobSystem threadIdentity(OVERLAP_WORKER_COUNT);
    std::vector<u32> order;
    bool isOnCaller = true;
    const auto record = [&](u32 index)
    {
        order.push_back(index);
        isOnCaller = isOnCaller && threadIdentity.CurrentThreadIndex() == 0;
    };
    AddTargetPass(graph, "A", true, [&] { record(0); });
    AddTargetPass(graph, "B", true, [&] { record(1); });
    AddTargetPass(graph, "C", true, [&] { record(2); });
    TEST_REQUIRE(CompileFrameGraph(graph, pool));
    TEST_CHECK(RunFrameGraphPrepares(graph, RenderContext{}) == 3);
    TEST_CHECK((order == std::vector<u32>{ 0, 1, 2 }));
    TEST_CHECK(isOnCaller);
}

TEST_CASE(ARecordCallbackSeesWhatItsOwnPrepareWrote)
{
    jobs::JobSystem jobSystem(OVERLAP_WORKER_COUNT);
    const RenderContext context = { .m_Jobs = &jobSystem };
    FrameGraph graph;
    FrameGraphPool pool;
    ResetFrameGraph(graph);
    constexpr u32 PREPARED_VALUE = 1234;
    u32 written = 0;  // not atomic: the counter wait inside RunFrameGraphPrepares is what makes this visible
    u32 seen = 0;
    const FrameGraphTexture target = ImportTexture(graph, MakeTargetDesc("Target"), false, 1);
    MarkOutput(graph, target);
    AddPass
    (
        graph,
        "Forward",
        [target](FrameGraphPassBuilder& builder)
        {
            WriteColorAttachment(builder, target, { .m_HasClear = true });
        },
        [&] { written = PREPARED_VALUE; },
        [&](const FrameGraphPassContext&) { seen = written; }
    );
    TEST_REQUIRE(CompileFrameGraph(graph, pool));
    TEST_CHECK(RunFrameGraphPrepares(graph, context) == 1);
    const FrameGraphPassContext passContext = { .m_Graph = &graph, .m_PassIndex = 0, .m_GpuPool = nullptr };
    graph.m_Passes[0].m_Execute(passContext, graph.m_Passes[0].m_ExecuteData);
    TEST_CHECK(seen == PREPARED_VALUE);
}

TEST_CASE(AGraphThatIsNotCompiledPreparesNothing)
{
    jobs::JobSystem jobSystem(OVERLAP_WORKER_COUNT);
    FrameGraph graph;
    ResetFrameGraph(graph);
    u32 runs = 0;
    AddTargetPass(graph, "Pass", true, [&] { ++runs; });
    TEST_CHECK(RunFrameGraphPrepares(graph, { .m_Jobs = &jobSystem }) == 0);
    TEST_CHECK(runs == 0);
}
