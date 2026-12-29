// Source/Render/Tests/FrameGraphPrepareTests.cpp
// Host-free tests of the frame graph's CPU preparation.
//
// What they check:
//   - A culled pass's prepare never runs.
//   - Every surviving prepare is one job on the job system passed down.
//     The overlap and job-count tests fail if the work runs on the caller's own loop instead.
//   - Recording sees what the prepare wrote.
//
// Tests/FrameGraphPrepareGPUTest.cpp checks the same through ExecuteFrameGraph and RenderScene.

#include <atomic>
#include <chrono>
#include <functional>
#include <string>
#include <thread>
#include <vector>

#include "doctest/doctest.h"

#include "Jobs/JobSystem.h"
#include "Render/FrameGraph/FrameGraph.h"
#include "Render/RenderSystems.h"

namespace rg = render;

namespace
{
	constexpr u32 TEXTURE_SIZE = 64;
	constexpr u32 OVERLAP_WORKER_COUNT = 2;
	constexpr auto OVERLAP_TIMEOUT = std::chrono::seconds(10);
	constexpr u32 MINIMUM_CONCURRENT_THREAD_COUNT = 2; // two prepares can only overlap on two threads that run at once

	rg::FrameGraphTextureDesc MakeTargetDesc(const char* name)
	{
		return
		{
			.m_DebugName = name,
			.m_Width = TEXTURE_SIZE,
			.m_Height = TEXTURE_SIZE,
			.m_Format = rg::TextureFormat::RGBA8,
		};
	}

	void DoNotRecord(const rg::FrameGraphPassContext&) {}

	// A pass drawing to its own imported target, which is marked as an output when `isOutput` (otherwise nothing reads the
	// pass and it is culled).
	void AddTargetPass(rg::FrameGraph& graph, const char* name, bool isOutput, const std::function<void()>& prepare)
	{
		const rg::FrameGraphTexture target = rg::ImportTexture(graph, MakeTargetDesc(name), false, 1);

		if (isOutput)
		{
			rg::MarkOutput(graph, target);
		}

		rg::FrameGraphPassBuilder builder = rg::BeginPass(graph, name);
		rg::WriteColorAttachment(builder, target, { .m_HasClear = true });

		if (prepare) // an empty function: a pass without CPU work
		{
			rg::SetPassPrepare(builder, prepare);
		}
		rg::SetPassExecute(builder, DoNotRecord);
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
} // namespace

TEST_CASE("PrepareOfACulledPassNeverRuns")
{
	for (const u32 workerCount : { 0u, 2u })
	{
		jobs::JobSystem jobSystem(workerCount);
		const rg::RenderContext context = { .m_Jobs = &jobSystem };
		rg::FrameGraph graph;
		rg::FrameGraphPool pool;
		rg::ResetFrameGraph(graph);
		std::atomic<u32> keptRuns{ 0 };
		std::atomic<u32> culledRuns{ 0 };
		AddTargetPass
		(
			graph,
			"Kept",
			true,
			[&]
			{
				keptRuns.fetch_add(1);
			}
		);

		AddTargetPass
		(
			graph,
			"Culled",
			false,
			[&]
			{
				culledRuns.fetch_add(1);
			}
		);

		REQUIRE(rg::CompileFrameGraph(graph, pool));
		CHECK(graph.m_Stats.m_CulledPassCount == 1);
		const u64 executedBefore = jobs::GetJobStats(jobSystem).m_ExecutedCount;
		CHECK(rg::RunFrameGraphPrepares(graph, context) == 1);
		CHECK(keptRuns.load() == 1);
		CHECK(culledRuns.load() == 0);
		CHECK(jobs::GetJobStats(jobSystem).m_ExecutedCount - executedBefore == 1);
	}
}

// The guard against prepare work bypassing the job system: each prepare waits until the other has started, which only two
// threads can do. A plain loop over the passes on the calling thread would time out and fail both checks.
TEST_CASE("PreparesOfIndependentPassesOverlapOnTheJobSystem")
{
	jobs::JobSystem jobSystem(OVERLAP_WORKER_COUNT);
	// Skipped with a message when the machine or the job system cannot run two threads at once: the wait below would
	// only time out and fail on a box that gives this process a single hardware thread.
	const u32 hardwareThreadCount = std::thread::hardware_concurrency();

	const u32 jobThreadCount = jobs::ThreadCount(jobSystem);
	const bool hasTooFewJobThreads = jobThreadCount < MINIMUM_CONCURRENT_THREAD_COUNT;
	const bool hasTooFewHardwareThreads = hardwareThreadCount != 0 && hardwareThreadCount < MINIMUM_CONCURRENT_THREAD_COUNT;

	if (hasTooFewJobThreads || hasTooFewHardwareThreads)
	{
		MESSAGE
		(
			"skipped: the overlap check needs at least two threads running at once, this machine has ",
			hardwareThreadCount
		);

		return;
	}

	const rg::RenderContext context = { .m_Jobs = &jobSystem };
	rg::FrameGraph graph;
	rg::FrameGraphPool pool;
	rg::ResetFrameGraph(graph);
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

	REQUIRE(rg::CompileFrameGraph(graph, pool));
	CHECK(rg::RunFrameGraphPrepares(graph, context) == 2);
	CHECK(firstSawSecond.load());
	CHECK(secondSawFirst.load());
}

TEST_CASE("OneJobPerSurvivingPrepareAndNoneWithoutPrepare")
{
	constexpr u32 PREPARED_PASS_COUNT = 5;
	jobs::JobSystem jobSystem(OVERLAP_WORKER_COUNT);
	const rg::RenderContext context = { .m_Jobs = &jobSystem };
	rg::FrameGraph graph;
	rg::FrameGraphPool pool;
	rg::ResetFrameGraph(graph);
	std::atomic<u32> runs{ 0 };
	std::vector<std::string> names;

	for (u32 i = 0; i < PREPARED_PASS_COUNT; ++i)
	{
		names.push_back("Prepared" + std::to_string(i));
		AddTargetPass
		(
			graph,
			names.back().c_str(),
			true,
			[&]
			{
				runs.fetch_add(1);
			}
		);
	}

	AddTargetPass(graph, "NoPrepare", true, std::function<void()>{});
	REQUIRE(rg::CompileFrameGraph(graph, pool));
	const u64 executedBefore = jobs::GetJobStats(jobSystem).m_ExecutedCount;
	CHECK(rg::RunFrameGraphPrepares(graph, context) == PREPARED_PASS_COUNT);
	CHECK(runs.load() == PREPARED_PASS_COUNT);
	CHECK(jobs::GetJobStats(jobSystem).m_ExecutedCount - executedBefore == PREPARED_PASS_COUNT);
}

// Two passes merged into one render pass are one compiled pass but two prepares.
TEST_CASE("EveryPassMergedIntoARenderPassIsPrepared")
{
	jobs::JobSystem jobSystem(OVERLAP_WORKER_COUNT);
	const rg::RenderContext context = { .m_Jobs = &jobSystem };
	rg::FrameGraph graph;
	rg::FrameGraphPool pool;
	rg::ResetFrameGraph(graph);
	const rg::FrameGraphTexture target = rg::ImportTexture(graph, MakeTargetDesc("Target"), false, 1);
	rg::MarkOutput(graph, target);
	std::atomic<u32> runs{ 0 };
	rg::AddPass
	(
		graph,
		"Opaque",
		[target](rg::FrameGraphPassBuilder& builder)
		{
			rg::WriteColorAttachment(builder, target, { .m_HasClear = true });
		},
		[&]
		{
			runs.fetch_add(1);
		},
		DoNotRecord
	);

	rg::AddPass
	(
		graph,
		"Transparent",
		[target](rg::FrameGraphPassBuilder& builder)
		{
			rg::WriteColorAttachment(builder, target, { .m_KeepsContents = true });
		},
		[&]
		{
			runs.fetch_add(1);
		},
		DoNotRecord
	);

	REQUIRE(rg::CompileFrameGraph(graph, pool));
	CHECK(graph.m_Stats.m_RenderPassCount == 1);
	CHECK(graph.m_Stats.m_MergedPassCount == 1);
	CHECK(rg::RunFrameGraphPrepares(graph, context) == 2);
	CHECK(runs.load() == 2);
}

TEST_CASE("WithoutAJobSystemPreparesRunInPlanOrderOnTheCaller")
{
	rg::FrameGraph graph;
	rg::FrameGraphPool pool;
	rg::ResetFrameGraph(graph);
	// Not passed to the prepares: it only answers which thread is running (index 0 is this thread, the one that created it).
	jobs::JobSystem threadIdentity(OVERLAP_WORKER_COUNT);
	std::vector<u32> order;
	bool isOnCaller = true;
	const auto record = [&](u32 index)
	{
		order.push_back(index);
		isOnCaller = isOnCaller && jobs::CurrentThreadIndex(threadIdentity) == 0;
	};

	AddTargetPass
	(
		graph,
		"A",
		true,
		[&]
		{
			record(0);
		}
	);

	AddTargetPass
	(
		graph,
		"B",
		true,
		[&]
		{
			record(1);
		}
	);

	AddTargetPass
	(
		graph,
		"C",
		true,
		[&]
		{
			record(2);
		}
	);

	REQUIRE(rg::CompileFrameGraph(graph, pool));
	CHECK(rg::RunFrameGraphPrepares(graph, rg::RenderContext{}) == 3);
	CHECK((order == std::vector<u32>{ 0, 1, 2 }));
	CHECK(isOnCaller);
}

TEST_CASE("ARecordCallbackSeesWhatItsOwnPrepareWrote")
{
	jobs::JobSystem jobSystem(OVERLAP_WORKER_COUNT);
	const rg::RenderContext context = { .m_Jobs = &jobSystem };
	rg::FrameGraph graph;
	rg::FrameGraphPool pool;
	rg::ResetFrameGraph(graph);
	constexpr u32 PREPARED_VALUE = 1234;
	// not atomic: the counter wait inside RunFrameGraphPrepares is what makes this visible
	u32 written = 0;
	u32 seen = 0;
	const rg::FrameGraphTexture target = rg::ImportTexture(graph, MakeTargetDesc("Target"), false, 1);
	rg::MarkOutput(graph, target);
	rg::AddPass
	(
		graph,
		"Forward",
		[target](rg::FrameGraphPassBuilder& builder)
		{
			rg::WriteColorAttachment(builder, target, { .m_HasClear = true });
		},
		[&]
		{
			written = PREPARED_VALUE;
		},
		[&](const rg::FrameGraphPassContext&)
		{
			seen = written;
		}
	);

	REQUIRE(rg::CompileFrameGraph(graph, pool));
	CHECK(rg::RunFrameGraphPrepares(graph, context) == 1);
	const rg::FrameGraphPassContext passContext =
	{
		.m_Graph = &graph,
		.m_PassIndex = 0,
		.m_GpuPool = nullptr,
	};

	graph.m_Passes[0].m_Execute(passContext, graph.m_Passes[0].m_ExecuteData);
	CHECK(seen == PREPARED_VALUE);
}

TEST_CASE("AGraphThatIsNotCompiledPreparesNothing")
{
	jobs::JobSystem jobSystem(OVERLAP_WORKER_COUNT);
	rg::FrameGraph graph;
	rg::ResetFrameGraph(graph);
	u32 runs = 0;
	AddTargetPass
	(
		graph,
		"Pass",
		true,
		[&]
		{
			++runs;
		}
	);

	CHECK(rg::RunFrameGraphPrepares(graph, { .m_Jobs = &jobSystem }) == 0);
	CHECK(runs == 0);
}
