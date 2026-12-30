// Source/Jobs/Tests/JobsTests.cpp
// JobSystem tests: inline order, counters, nested ParallelFor, help-while-wait, ring overflow, stats; 0/1/8 workers.
//
// Each test pins one rule of the model:
//   - Inline mode runs in submission order.
//   - A Counter reads zero exactly when all its jobs finished.
//   - ParallelFor covers every index once.
//   - Wait() helps, so nesting and a parked worker cannot deadlock.
//   - A full ring queues the rest in the overflow list instead of losing it.
//   - The steal seed changes order but never results.
//   - The Job record is 64 bytes.
//
// Coverage:
//   - Run with 0, 1 and 8 workers so inline mode, one thread and real stealing are all hit.
//   - These tests assert correctness only, no timing.
//   - The timing numbers live in Source/Jobs/Bench and Docs/Modules/Jobs.md.

#include <algorithm>
#include <atomic>
#include <bit>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <mutex>
#include <new>
#include <optional>
#include <string>
#include <thread>
#include <type_traits>
#include <vector>

#include "doctest/doctest.h"

#include "Core/Assert.h"
#include "Core/MemoryContext.h"
#include "Core/ThreadSafety.h"
#include "Jobs/Fiber.h"
#include "Jobs/JobSystem.h"
#include "Jobs/JobSystemTypes.h"
#include "Profile/Profile.h"

#if JOBS_FIBER_HAS_STACK_GUARD && defined(__linux__)
#include <csignal>

#include <sys/wait.h>
#include <unistd.h>
#endif

namespace
{
	struct ZoneStatisticsGuard
	{
		~ZoneStatisticsGuard()
		{
			if (m_IsActive)
			{
				MARK_UNUSED(profile::EndZoneStatistics());
			}
		}

		bool m_IsActive = true;
	};

	constexpr u32 WORKER_COUNTS[] = { 0, 1, 8 };

	// Shared workload for the help-while-wait tests below (same shape as Fibonacci in Bench/JobsBench.cpp).
	// Recursive fork-join: the parent submits two children and waits for them from inside a job.
	u64 Fibonacci(jobs::JobSystem& system, u32 n)
	{
		if (n < 2)
		{
			return n;
		}

		u64 a = 0;
		u64 b = 0;
		jobs::Counter counter;
		jobs::Submit
		(
			system,
			"fib",
			&counter,
			[&system, &a, n]()
			{
				a = Fibonacci(system, n - 1);
			}
		);

		jobs::Submit
		(
			system,
			"fib",
			&counter,
			[&system, &b, n]()
			{
				b = Fibonacci(system, n - 2);
			}
		);

		jobs::Wait(system, counter);

		return a + b;
	}
} // namespace

// The wake atomics are written by sleeping and waking threads: they must not share a line with the fields every submit reads.
TEST_CASE("JobsWakeAtomicsHaveCacheLinesOfTheirOwn")
{
	constexpr std::uintptr_t CACHE_LINE_BYTES = 64;
	jobs::JobSystem system;
	CHECK(alignof(jobs::JobSystem) >= CACHE_LINE_BYTES);
	CHECK(reinterpret_cast<std::uintptr_t>(&system.m_ShouldQuit) % CACHE_LINE_BYTES == 0);
	CHECK(reinterpret_cast<std::uintptr_t>(&system.m_SleepState) % CACHE_LINE_BYTES == 0);
	const std::uintptr_t groupBytes =
		reinterpret_cast<std::uintptr_t>(&system.m_SleepState) - reinterpret_cast<std::uintptr_t>(&system.m_ShouldQuit);

	CHECK(groupBytes == CACHE_LINE_BYTES);
}

TEST_CASE("JobsInlineModeRunsInSubmissionOrder")
{
	jobs::JobSystem system(0u);
	CHECK(jobs::IsInlineMode(system));
	CHECK(jobs::ThreadCount(system) == 1);
	std::vector<int> order;
	jobs::Counter counter;

	for (int i = 0; i < 16; ++i)
	{
		jobs::Submit
		(
			system,
			"job",
			&counter,
			[&order, i]()
			{
				order.push_back(i);
			}
		);

		// Inline mode finishes the job before Submit returns, so the counter never leaves zero.
		CHECK(jobs::IsCounterDone(counter));
	}

	jobs::Wait(system, counter);
	REQUIRE(order.size() == 16);

	for (int i = 0; i < 16; ++i)
	{
		CHECK(order[static_cast<size_t>(i)] == i);
	}
}

TEST_CASE("JobsCounterReachesZeroAfterAllJobs")
{
	for (u32 workerCount : WORKER_COUNTS)
	{
		jobs::JobSystem system(workerCount);
		std::atomic<u32> sum{ 0 };
		jobs::Counter counter;

		for (u32 i = 1; i <= 1000; ++i)
		{
			jobs::Submit
			(
				system,
				"add",
				&counter,
				[&sum, i]()
				{
					sum.fetch_add(i, std::memory_order_relaxed);
				}
			);
		}

		jobs::Wait(system, counter);
		CHECK(jobs::IsCounterDone(counter));
		CHECK(sum.load() == 1000u * 1001u / 2u);
		CHECK(jobs::GetJobStats(system).m_ExecutedCount == 1000);
	}
}

TEST_CASE("JobsParallelForCoversEveryIndexOnce")
{
	for (u32 workers : WORKER_COUNTS)
	{
		jobs::JobSystem system(workers);
		constexpr u32 STRING_COUNT = 10007; // prime: the last chunk is short
		std::vector<u8> hits(STRING_COUNT, 0);
		std::atomic<u32> chunkMask{ 0 };
		jobs::ParallelFor
		(
			system,
			"fill",
			STRING_COUNT,
			64,
			[&](u32 begin, u32 end, u32 chunk)
			{
				for (u32 i = begin; i < end; ++i)
				{
					++hits[i]; // each index belongs to exactly one chunk, so no atomics are needed
				}

				if (chunk < 32)
				{
					chunkMask.fetch_or(1u << chunk);
				}
			}
		);

		u32 wrongCount = 0;

		for (u8 hitCount : hits)
		{
			wrongCount += hitCount != 1;
		}

		CHECK(wrongCount == 0);
		// 157 chunks: the first 32 chunk indices were all seen
		CHECK(chunkMask.load() == 0xffffffffu);
	}
}

// A chunk that runs out of memory must not end the process: whichever thread ran it, the caller of ParallelFor gets the
// std::bad_alloc once no chunk runs any more, and the system goes on working.
TEST_CASE("JobsParallelForHandsAnOutOfMemoryChunkToItsCaller")
{
	constexpr u32 ITEM_COUNT = 256;
	constexpr u32 FAILING_CHUNK_STEP = 7;
	constexpr jobs::ParallelForType PARALLEL_FOR_TYPES[] =
	{
		jobs::ParallelForType::ONE_JOB_PER_CHUNK,
		jobs::ParallelForType::LAZY_BINARY_SPLITTING,
		jobs::ParallelForType::ONE_JOB_PER_CHUNK_BATCHED,
	};

	for (const jobs::ParallelForType type : PARALLEL_FOR_TYPES)
	{
		for (const u32 workers : WORKER_COUNTS)
		{
			CAPTURE(jobs::ParallelForTypeName(type));
			CAPTURE(workers);

			jobs::JobSystemDesc desc;
			desc.m_WorkerThreadCount = workers;
			desc.m_ParallelForType = type;
			jobs::JobSystem system;
			jobs::CreateJobSystem(system, desc);

			std::atomic<u32> runningCount{ 0 };
			const auto runOutOfMemory = [&runningCount](u32, u32, u32 chunk)
			{
				runningCount.fetch_add(1);
				std::this_thread::yield();
				runningCount.fetch_sub(1);

				if (chunk % FAILING_CHUNK_STEP == 0)
				{
					throw std::bad_alloc();
				}
			};

			CHECK_THROWS_AS(jobs::ParallelFor(system, "OutOfMemory", ITEM_COUNT, 1, runOutOfMemory), std::bad_alloc);
			CHECK(runningCount.load() == 0);

			std::atomic<u32> visitedCount{ 0 };
			const auto countItems = [&visitedCount](u32 begin, u32 end, u32)
			{
				visitedCount.fetch_add(end - begin);
			};

			jobs::ParallelFor(system, "AfterOutOfMemory", ITEM_COUNT, 1, countItems);
			CHECK(visitedCount.load() == ITEM_COUNT);
			jobs::DestroyJobSystem(system);
		}
	}
}

TEST_CASE("JobsParallelForEdgeCases")
{
	jobs::JobSystem system(4u);
	u32 callCount = 0;
	jobs::ParallelFor
	(
		system,
		"zero",
		0,
		8,
		[&](u32, u32, u32)
		{
			++callCount;
		}
	);

	CHECK(callCount == 0);
	jobs::ParallelFor
	(
		system,
		"one",
		5,
		100,
		[&](u32 begin, u32 end, u32 chunk)
		{
			callCount += (begin == 0 && end == 5 && chunk == 0) ? 1 : 100;
		}
	);

	CHECK(callCount == 1); // a single chunk runs on the caller, no job
	std::atomic<u32> total{ 0 };
	jobs::ParallelFor
	(
		system,
		"grain0",
		100,
		0,
		[&](u32 begin, u32 end, u32)
		{
			total.fetch_add(end - begin);
		}
	); // minimumItemsPerJob 0 acts as 1

	CHECK(total.load() == 100);
}

// Guards the help-while-wait rule (see jobs::Wait in JobSystem.cpp).
TEST_CASE("JobsNestedParallelForDoesNotDeadlock")
{
	// Every outer chunk runs an inner ParallelFor and waits. With 1-2 workers and 64 outer jobs that deadlocks a pool
	// whose Wait() sleeps; help-while-wait keeps it moving.
	for (u32 workers : { 1u, 2u, 8u })
	{
		jobs::JobSystem system(workers);
		std::atomic<u64> total{ 0 };
		jobs::ParallelFor
		(
			system,
			"outer",
			64,
			1,
			[&](u32 begin, u32 end, u32)
			{
				for (u32 outerIndex = begin; outerIndex < end; ++outerIndex)
				{
					jobs::ParallelFor
					(
						system,
						"inner",
						100,
						7,
						[&](u32 b, u32 e, u32)
						{
							for (u32 i = b; i < e; ++i)
							{
								total.fetch_add(i, std::memory_order_relaxed);
							}
						}
					);
				}
			}
		);

		CHECK(total.load() == 64ull * (99ull * 100ull / 2ull));
	}
}

TEST_CASE("JobsHelpWhileWaitRunsRecursiveForkJoin")
{
	for (u32 workers : WORKER_COUNTS)
	{
		jobs::JobSystem system(workers);
		CHECK(Fibonacci(system, 20) == 6765);
	}
}

// Guards that Wait(counter) runs any queued job, not only the jobs of `counter`: the worker is parked, so only the
// waiting main thread (popping its own queue) can run the second job.
TEST_CASE("JobsWaitHelpsWithUnrelatedJobs")
{
	jobs::JobSystem system(1u);
	std::atomic<bool> shouldRelease{ false };
	std::atomic<bool> isParked{ false };
	jobs::Counter parkedCounter;
	// The only worker is parked on `release`, so the second job can only run if the main thread's Wait() takes it.
	jobs::Submit
	(
		system,
		"park",
		&parkedCounter,
		[&shouldRelease, &isParked]()
		{
			isParked = true;

			while (!shouldRelease.load())
			{
				std::this_thread::yield();
			}
		}
	);

	while (!isParked.load())
	{
		std::this_thread::yield();
	}

	std::atomic<bool> hasUnrelatedRun{ false };
	jobs::Counter unrelatedCounter;
	jobs::Submit
	(
		system,
		"unrelated",
		&unrelatedCounter,
		[&hasUnrelatedRun]()
		{
			hasUnrelatedRun = true;
		}
	);

	jobs::Wait(system, unrelatedCounter);
	CHECK(hasUnrelatedRun.load());
	shouldRelease = true;
	jobs::Wait(system, parkedCounter);
}

// Capacity 8 with 10000 submits forces the ring-full path in SubmitJob (the job goes to the overflow list, counted in
// JobStats::m_OverflowQueuedCount); the test checks that no job is lost.
TEST_CASE("JobsFullRingLosesNoJob")
{
	jobs::JobSystem system(jobs::JobSystemDesc{ .m_WorkerThreadCount = 2, .m_QueueCapacity = 8 });
	std::atomic<u32> runCount{ 0 };
	jobs::Counter counter;

	for (u32 i = 0; i < 10000; ++i)
	{
		jobs::Submit
		(
			system,
			"tiny",
			&counter,
			[&runCount]()
			{
				runCount.fetch_add(1, std::memory_order_relaxed);
			}
		);
	}

	jobs::Wait(system, counter);
	CHECK(runCount.load() == 10000); // nothing is lost when a ring is full
}

// Every kind of submitter meets a full ring at once: foreign threads, workers whose jobs fan out and wait for their children.
// The overflow lane is behind a mutex and a count read without it: no job may be lost, no wait
// may hang, and the lane must be drained (its count back to zero) when the system is idle.
TEST_CASE("JobsOverflowLaneUnderManySubmittersLosesNothingAndDrains")
{
	constexpr const char* BLOCKER_JOB = "blocker";
	constexpr const char* FOREIGN_JOB = "foreign-tiny";
	constexpr const char* PARENT_JOB = "parent";
	constexpr const char* CHILD_JOB = "child";
	constexpr u32 FOREIGN_THREAD_COUNT = 4;
	constexpr u32 JOBS_PER_FOREIGN_THREAD = 3000;
	constexpr u32 FAN_OUT_PARENTS = 48;
	constexpr u32 CHILDREN_PER_PARENT = 64;
	jobs::JobSystem system(jobs::JobSystemDesc{ .m_WorkerThreadCount = 3, .m_QueueCapacity = 8 });
	std::atomic<u32> foreignRunCount{ 0 };
	std::atomic<u32> childRunCount{ 0 };
	jobs::Counter foreignCounter;
	jobs::Counter parentCounter;
	jobs::Counter blockerCounter;
	std::vector<std::thread> threads;

	// Every worker is held inside a job until the foreign threads have submitted, so the queues must fill and spill; without the
	// hold, workers could drain the tiny jobs as fast as they arrive and the lane would never be used.
	constexpr u32 WORKER_COUNT = 3;
	std::atomic<u32> blockersRunning{ 0 };
	std::atomic<bool> isReleased{ false };

	for (u32 blocker = 0; blocker < WORKER_COUNT; ++blocker)
	{
		jobs::Submit
		(
			system,
			BLOCKER_JOB,
			&blockerCounter,
			[&]()
			{
				blockersRunning.fetch_add(1, std::memory_order_acq_rel);

				while (!isReleased.load(std::memory_order_acquire))
				{
					std::this_thread::yield();
				}
			}
		);
	}

	while (blockersRunning.load(std::memory_order_acquire) < WORKER_COUNT)
	{
		std::this_thread::yield();
	}

	for (u32 t = 0; t < FOREIGN_THREAD_COUNT; ++t)
	{
		threads.emplace_back
		(
			[&]()
			{
				for (u32 i = 0; i < JOBS_PER_FOREIGN_THREAD; ++i)
				{
					jobs::Submit
					(
						system,
						FOREIGN_JOB,
						&foreignCounter,
						[&foreignRunCount]()
						{
							foreignRunCount.fetch_add(1, std::memory_order_relaxed);
						}
					);
				}
			}
		);
	}

	for (std::thread& thread : threads)
	{
		thread.join();
	}

	threads.clear();
	CHECK(jobs::GetJobStats(system).m_OverflowQueuedCount > 0); // the lane really was used
	isReleased.store(true, std::memory_order_release);
	jobs::Wait(system, blockerCounter);

	for (u32 parent = 0; parent < FAN_OUT_PARENTS; ++parent)
	{
		jobs::Submit
		(
			system,
			PARENT_JOB,
			&parentCounter,
			[&]()
			{
				jobs::Counter children;

				for (u32 child = 0; child < CHILDREN_PER_PARENT; ++child)
				{
					jobs::Submit
					(
						system,
						CHILD_JOB,
						&children,
						[&childRunCount]()
						{
							childRunCount.fetch_add(1, std::memory_order_relaxed);
						}
					);
				}

				jobs::Wait(system, children);
			}
		);
	}

	jobs::Wait(system, parentCounter);
	jobs::Wait(system, foreignCounter);
	CHECK(foreignRunCount.load() == FOREIGN_THREAD_COUNT * JOBS_PER_FOREIGN_THREAD);
	CHECK(childRunCount.load() == FAN_OUT_PARENTS * CHILDREN_PER_PARENT);
	REQUIRE(system.m_OverflowLane != nullptr);
	CHECK(system.m_OverflowLane->m_QueuedCount.load() == 0);
	{
		const core::MutexLock lock(system.m_OverflowLane->m_Mutex);
		CHECK(system.m_OverflowLane->m_Jobs.empty());
	}
}

// A capacity no queue can have is lowered, as the lane capacities are, instead of looping in the round-up.
TEST_CASE("JobsQueueCapacityIsLimited")
{
	const jobs::JobSystem system(jobs::JobSystemDesc
	{
		.m_WorkerThreadCount = 0,
		.m_QueueCapacity = ~0u,
	});

	CHECK(system.m_Queues[0].m_IndexMask == jobs::MAXIMUM_QUEUE_CAPACITY - 1);
}

// Determinism guard: m_StealSeed only changes which victim a thief picks first, so the result must be identical.
TEST_CASE("JobsStealSeedsChangeOrderNotResult")
{
	std::vector<u64> firstSquares;

	for (u32 seed : { 1u, 7u, 12345u })
	{
		jobs::JobSystem system(jobs::JobSystemDesc{ .m_WorkerThreadCount = 8, .m_StealSeed = seed });

		std::vector<u64> squares(256, 0);
		jobs::ParallelFor
		(
			system,
			"square",
			256,
			1,
			[&](u32 b, u32 e, u32)
			{
				for (u32 i = b; i < e; ++i)
				{
					squares[i] = static_cast<u64>(i) * i;
				}
			}
		);

		u64 sum = 0;

		for (u64 square : squares)
		{
			sum += square;
		}

		CHECK(sum == 255ull * 256ull * 511ull / 6ull);

		// The sum alone cannot see two wrong entries cancel: every entry must be right, and equal for every seed.
		for (u32 i = 0; i < 256; ++i)
		{
			CHECK(squares[i] == static_cast<u64>(i) * i);
		}

		if (firstSquares.empty())
		{
			firstSquares = squares;
		}

		CHECK(squares == firstSquares);
	}
}

// Guards the thread_local ThreadSlot (system id + index): a worker of A has thread index 0 in B.
TEST_CASE("JobsSecondSystemOnAWorkerThread")
{
	// A job of system A uses system B: B must treat that thread as an external thread and still make progress.
	jobs::JobSystem outerSystem(2u);
	jobs::JobSystem innerSystem(2u);
	std::atomic<u32> total{ 0 };
	jobs::ParallelFor
	(
		outerSystem,
		"a",
		16,
		1,
		[&](u32, u32, u32)
		{
			jobs::ParallelFor
			(
				innerSystem,
				"b",
				100,
				10,
				[&](u32 begin, u32 e, u32)
				{
					total.fetch_add(e - begin);
				}
			);
		}
	);

	CHECK(total.load() == 1600);
}

// Indices are 0 (creating thread) and 1..N (workers); see CurrentThreadIndex in JobSystem.cpp.
TEST_CASE("JobsCurrentThreadIndexIsWorkerIndex")
{
	jobs::JobSystem system(3u);
	CHECK(jobs::CurrentThreadIndex(system) == 0);
	std::atomic<u32> seenThreadMask{ 0 };
	jobs::Counter counter;

	for (int i = 0; i < 200; ++i)
	{
		jobs::Submit
		(
			system,
			"idx",
			&counter,
			[&system, &seenThreadMask]()
			{
				seenThreadMask.fetch_or(1u << jobs::CurrentThreadIndex(system));
			}
		);
	}

	jobs::Wait(system, counter);
	CHECK((seenThreadMask.load() & ~0xfu) == 0); // only indices 0..3 exist
}

// The record layout is a contract: queues copy it with plain assignment and Submit memcpy-moves the payload.
TEST_CASE("JobsRecordIsOneCacheLine")
{
	static_assert(sizeof(jobs::Job) == 64);
	static_assert(std::is_trivially_copyable_v<jobs::Job>);
	CHECK(jobs::JOB_CAPTURED_DATA_BYTES == 40);
}

namespace
{
	constexpr std::chrono::seconds COUNTER_POLL_TIMEOUT{ 10 };

	// Waits for `counter` WITHOUT helping: jobs::Wait runs jobs on the calling thread, so a worker that was never woken
	// would go unnoticed. False when the workers did not finish the jobs in time.
	bool WaitForCounterByPolling(const jobs::Counter& counter)
	{
		const auto deadline = std::chrono::steady_clock::now() + COUNTER_POLL_TIMEOUT;

		while (!jobs::IsCounterDone(counter))
		{
			if (std::chrono::steady_clock::now() > deadline)
			{
				return false;
			}

			std::this_thread::yield();
		}

		return true;
	}
} // namespace

// Bursts after idle gaps long enough for every worker to sleep: all jobs must run. The caller only polls the counter, so
// the workers themselves must be woken and run the burst.
// Exercises the single-notification wake path; its latency is measured by EngineJobsBurstBench, not asserted here.
TEST_CASE("JobsBurstsAfterIdleGapsRunEverything")
{
	constexpr u32 ROUND_COUNT = 40;
	constexpr u32 BURST_JOB_COUNT = 64;
	// longer than the worker sleep timeout, so workers are asleep
	constexpr auto GAP = std::chrono::milliseconds(3);

	// declared before the system: the destructor waits for running jobs, which touch it
	std::atomic<u32> total{ 0 };
	jobs::JobSystem system(8u);

	for (u32 round = 0; round < ROUND_COUNT; ++round)
	{
		std::this_thread::sleep_for(GAP);
		jobs::Counter counter;

		for (u32 i = 0; i < BURST_JOB_COUNT; ++i)
		{
			jobs::Submit
			(
				system,
				"burst",
				&counter,
				[&total]()
				{
					total.fetch_add(1, std::memory_order_relaxed);
				}
			);
		}

		const bool isDone = WaitForCounterByPolling(counter);
		CHECK_MESSAGE(isDone, "the workers did not run the burst of round " << round);

		if (!isDone)
		{
			// the jobs still point at this round's counter: wait for them (helping) before it goes out of scope
			jobs::Wait(system, counter);

			break;
		}
	}

	CHECK(total.load() == ROUND_COUNT * BURST_JOB_COUNT);
}

// ---- Variants (JobQueueType x JobWakeType x ParallelForType x JobWaitType) --------------------------------------
// Every combination must give the same results; these run the scenarios above on each of them. The lists hold only what the
// build offers: with JOBS_ENABLE_VARIANTS 0 (the production configuration) each has the one production method, so every
// loop below still runs, once; with 1 they hold every method of the benchmark set.
namespace
{
	constexpr jobs::JobQueueType QUEUE_TYPES[] =
	{
#if JOBS_ENABLE_VARIANTS
		jobs::JobQueueType::SPIN_LOCKED_DEQUE,
#endif
		jobs::JobQueueType::CHASE_LEV_DEQUE,
#if JOBS_ENABLE_VARIANTS
		jobs::JobQueueType::SHARED_RING_BUFFER,
#endif
	};
	constexpr jobs::JobWakeType WAKE_TYPES[] =
	{
#if JOBS_ENABLE_VARIANTS
		jobs::JobWakeType::CONDITION_VARIABLE,
#endif
		jobs::JobWakeType::WAIT_ON_ADDRESS,
	};
	constexpr jobs::ParallelForType PARALLEL_FOR_TYPES[] =
	{
#if JOBS_ENABLE_VARIANTS
		jobs::ParallelForType::ONE_JOB_PER_CHUNK,
#endif
		jobs::ParallelForType::LAZY_BINARY_SPLITTING,
#if JOBS_ENABLE_VARIANTS
		jobs::ParallelForType::ONE_JOB_PER_CHUNK_BATCHED,
#endif
	};
	// SUSPEND_FIBER runs as HELP where the platform has no fiber backend, so both are valid everywhere.
	constexpr jobs::JobWaitType WAIT_TYPES[] =
	{
		jobs::JobWaitType::HELP,
#if JOBS_ENABLE_VARIANTS
		jobs::JobWaitType::SUSPEND_FIBER,
#endif
	};

	// The shared FIFO ring cannot run recursive fork-join (help-while-wait takes the oldest job; see JobSystem.h).
	bool IsSharedRingQueue(jobs::JobQueueType queueType)
	{
#if JOBS_ENABLE_VARIANTS
		return queueType == jobs::JobQueueType::SHARED_RING_BUFFER;
#else
		MARK_UNUSED(queueType);
		return false;
#endif
	}

	std::vector<jobs::JobSystemDesc> MakeAllVariantDescs(u32 workerCount, u32 capacity = jobs::DEFAULT_QUEUE_CAPACITY)
	{
		std::vector<jobs::JobSystemDesc> descs;

		for (jobs::JobQueueType queueType : QUEUE_TYPES)
		{
			for (jobs::JobWakeType wakeType : WAKE_TYPES)
			{
				for (jobs::ParallelForType parallelForType : PARALLEL_FOR_TYPES)
				{
					for (jobs::JobWaitType waitType : WAIT_TYPES)
					{
						descs.push_back(jobs::JobSystemDesc
						{
							.m_WorkerThreadCount = workerCount,
							.m_QueueCapacity = capacity,
							.m_QueueType = queueType,
							.m_WakeType = wakeType,
							.m_ParallelForType = parallelForType,
							.m_WaitType = waitType,
						});
					}
				}
			}
		}

		return descs;
	}
} // namespace

TEST_CASE("JobsEveryVariantGivesTheSameResults")
{
	for (u32 workers : { 1u, 8u })
	{
		for (const jobs::JobSystemDesc& desc : MakeAllVariantDescs(workers))
		{
			jobs::JobSystem system(desc);
			// Counter + many tiny jobs from one producer.
			std::atomic<u32> sum{ 0 };
			jobs::Counter counter;

			for (u32 i = 1; i <= 5000; ++i)
			{
				jobs::Submit
				(
					system,
					"add",
					&counter,
					[&sum, i]()
					{
						sum.fetch_add(i, std::memory_order_relaxed);
					}
				);
			}

			jobs::Wait(system, counter);
			CHECK(sum.load() == 5000u * 5001u / 2u);
			// ParallelFor covers every index exactly once, with the same chunk bounds in every mode.
			constexpr u32 STRING_COUNT = 10007;
			constexpr u32 ITEMS_PER_JOB = 16;
			std::vector<u8> hits(STRING_COUNT, 0);
			std::atomic<u32> badChunkCount{ 0 };
			jobs::ParallelFor
			(
				system,
				"fill",
				STRING_COUNT,
				ITEMS_PER_JOB,
				[&](u32 begin, u32 end, u32 chunk)
				{
					if (begin != chunk * ITEMS_PER_JOB ||
						end != (begin + ITEMS_PER_JOB < STRING_COUNT
							? begin + ITEMS_PER_JOB
							: STRING_COUNT))
					{
						badChunkCount.fetch_add(1);
					}

					for (u32 i = begin; i < end; ++i)
					{
						++hits[i];
					}
				}
			);

			u32 wrong = 0;

			for (u8 h : hits)
			{
				wrong += h != 1;
			}

			CHECK(wrong == 0);
			CHECK(badChunkCount.load() == 0);
			// Nested ParallelFor and recursive fork-join (help-while-wait).
			std::atomic<u64> nestedTotal{ 0 };
			jobs::ParallelFor
			(
				system,
				"outer",
				32,
				1,
				[&](u32, u32, u32)
				{
					jobs::ParallelFor
					(
						system,
						"inner",
						100,
						7,
						[&](u32 b, u32 e, u32)
						{
							nestedTotal.fetch_add(e - b, std::memory_order_relaxed);
						}
					);
				}
			);

			CHECK(nestedTotal.load() == 3200);

			// SharedRingBuffer cannot run recursive fork-join (help-while-wait takes the oldest job; see JobSystem.h).
			if (!IsSharedRingQueue(desc.m_QueueType))
			{
				CHECK(Fibonacci(system, 18) == 2584);
			}

			CHECK(jobs::GetJobStats(system).m_ExecutedCount >= 5000);
		}
	}
}

// A ring of 8 forces the full-queue path (the overflow list) for single submits and batches, in every queue kind.
TEST_CASE("JobsEveryVariantSurvivesFullQueues")
{
	for (const jobs::JobSystemDesc& desc : MakeAllVariantDescs(2, 8))
	{
		jobs::JobSystem system(desc);
		std::atomic<u32> ran{ 0 };
		std::atomic<bool> isReleased{ false };
		jobs::Counter counter;

		// One gate job per worker keeps the workers busy until everything is submitted, so the rings really fill up
		// (without it a fast worker can drain a ring of 8 as quickly as it is filled and no push overflows).
		for (u32 i = 0; i < desc.m_WorkerThreadCount; ++i)
		{
			jobs::Submit
			(
				system,
				"gate",
				&counter,
				[&isReleased]()
				{
					while (!isReleased.load(std::memory_order_acquire))
					{
						std::this_thread::yield();
					}
				}
			);
		}

		for (u32 i = 0; i < 3000; ++i)
		{
			jobs::Submit
			(
				system,
				"tiny",
				&counter,
				[&ran]()
				{
					ran.fetch_add(1, std::memory_order_relaxed);
				}
			);
		}

		jobs::Job batch[100];

		for (u32 round = 0; round < 30; ++round)
		{
			for (jobs::Job& job : batch)
			{
				job = jobs::MakeJob
				(
					"batched",
					&counter,
					[&ran]()
					{
						ran.fetch_add(1, std::memory_order_relaxed);
					}
				);
			}

			jobs::SubmitBatch(system, batch, 100);
		}

		isReleased.store(true, std::memory_order_release);
		jobs::Wait(system, counter);
		CHECK(ran.load() == 6000);
		CHECK(jobs::GetJobStats(system).m_OverflowQueuedCount > 0);
	}
}

// SubmitBatch: mixed counters (one add per run of equal counters), null counters, and inline mode.
TEST_CASE("JobsSubmitBatchCountsEveryJob")
{
	for (u32 workers : WORKER_COUNTS)
	{
		jobs::JobSystem system(workers);
		std::atomic<u32> firstRunCount{ 0 };
		std::atomic<u32> secondRunCount{ 0 };
		jobs::Counter firstCounter;
		jobs::Counter secondCounter;
		jobs::Job batch[10];

		for (u32 i = 0; i < 10; ++i)
		{
			jobs::Counter* counter = i < 4 ? &firstCounter : (i < 8 ? &secondCounter : nullptr);
			std::atomic<u32>* target = i < 4 ? &firstRunCount : &secondRunCount;
			batch[i] = jobs::MakeJob
			(
				"batch",
				counter,
				[target]()
				{
					target->fetch_add(1, std::memory_order_relaxed);
				}
			);
		}

		jobs::SubmitBatch(system, batch, 10);
		jobs::Wait(system, firstCounter);
		CHECK(firstRunCount.load() == 4);
		jobs::Wait(system, secondCounter);
		// the two counter-less jobs may still be queued or running
		CHECK(secondRunCount.load() >= 4);

		if (workers == 0)
		{
			// inline mode ran everything before SubmitBatch returned
			CHECK(secondRunCount.load() == 6);
		}

		jobs::SubmitBatch(system, batch, 0); // empty batch: nothing happens

		// Drain the counter-less jobs before `b` goes out of scope.
		while (secondRunCount.load() != 6)
		{
			jobs::RunOneQueuedJob(system);
		}
	}
}

// Chase-Lev deques have one owner each: a thread that is neither the creator nor a worker must use the locked foreign
// queue. Several such threads submit, ParallelFor and wait at once, while the creator does the same.
TEST_CASE("JobsForeignThreadsShareTheSystem")
{
	for (const jobs::JobSystemDesc& desc : MakeAllVariantDescs(4))
	{
		jobs::JobSystem system(desc);
		std::atomic<u32> total{ 0 };
		std::vector<std::thread> threads;

		for (u32 threadIndex = 0; threadIndex < 3; ++threadIndex)
		{
			threads.emplace_back
			(
				[&system, &total]()
				{
					jobs::Counter counter;

					for (u32 i = 0; i < 500; ++i)
					{
						jobs::Submit
						(
							system,
							"foreign",
							&counter,
							[&total]()
							{
								total.fetch_add(1, std::memory_order_relaxed);
							}
						);
					}

					jobs::Wait(system, counter);
					jobs::ParallelFor
					(
						system,
						"foreign-for",
						1000,
						10,
						[&total](u32 b, u32 e, u32)
						{
							total.fetch_add(e - b, std::memory_order_relaxed);
						}
					);
				}
			);
		}

		jobs::Counter creatorCounter;

		for (u32 i = 0; i < 500; ++i)
		{
			jobs::Submit
			(
				system,
				"creator",
				&creatorCounter,
				[&total]()
				{
					total.fetch_add(1, std::memory_order_relaxed);
				}
			);
		}

		jobs::Wait(system, creatorCounter);

		for (std::thread& thread : threads)
		{
			thread.join();
		}

		CHECK(total.load() == 3 * 1500 + 500);
	}
}

// Every wake type must pick bursts up after the workers went to sleep (WAIT_ON_ADDRESS has no timeout to fall back on).
TEST_CASE("JobsEveryWakeTypeRunsBurstsAfterSleep")
{
	// longer than the idle polls and the CONDITION_VARIABLE sleep timeout
	constexpr auto GAP = std::chrono::milliseconds(3);

	for (jobs::JobWakeType wake : WAKE_TYPES)
	{
		for (jobs::JobQueueType queue : QUEUE_TYPES)
		{
			// declared before the system: the destructor waits for running jobs, which touch it
			std::atomic<u32> total{ 0 };
			jobs::JobSystem system(jobs::JobSystemDesc
			{
				.m_WorkerThreadCount = 8,
				.m_QueueType = queue,
				.m_WakeType = wake,
			});

			for (u32 round = 0; round < 8; ++round)
			{
				std::this_thread::sleep_for(GAP);
				jobs::Counter counter;

				for (u32 i = 0; i < 64; ++i)
				{
					jobs::Submit
					(
						system,
						"burst",
						&counter,
						[&total]()
						{
							total.fetch_add(1, std::memory_order_relaxed);
						}
					);
				}

				const bool isDone = WaitForCounterByPolling(counter);
				CHECK_MESSAGE(isDone, "the workers did not run the burst of round " << round);

				if (!isDone)
				{
					// the jobs still point at this round's counter: wait for them (helping) before it goes out of scope
					jobs::Wait(system, counter);

					break;
				}
			}

			CHECK(total.load() == 8 * 64);
			// A fire-and-forget job (nobody helps by waiting) must still be run by a sleeping worker.
			std::this_thread::sleep_for(GAP);
			std::atomic<bool> hasRun{ false };
			jobs::Submit
			(
				system,
				"lonely",
				nullptr,
				[&hasRun]()
				{
					hasRun = true;
				}
			);

			const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);

			while (!hasRun.load() && std::chrono::steady_clock::now() < deadline)
			{
				std::this_thread::yield();
			}

			CHECK(hasRun.load());
		}
	}
}

#if JOBS_HAS_FIBERS
namespace
{
	struct FiberSwitchTestState
	{
		jobs::fiber::FiberContext* m_Thread = nullptr;
		jobs::fiber::FiberContext* m_Fiber = nullptr;
		u32 m_Round = 0;
		bool m_StackPreserved = true;
	};

	void FiberSwitchTestEntry(void* argument)
	{
		FiberSwitchTestState& state = *static_cast<FiberSwitchTestState*>(argument);
		u32 stackValue = 0;

		for (;;)
		{
			++state.m_Round;
			jobs::fiber::SwitchFiber(state.m_Fiber, state.m_Thread);
			state.m_StackPreserved = state.m_StackPreserved && stackValue + 1 == state.m_Round;
			++stackValue;
		}
	}
} // namespace

TEST_CASE("JobsFiberSwitchPreservesStackAcrossResumes")
{
	FiberSwitchTestState state;
	state.m_Thread = jobs::fiber::AcquireThreadFiber(core::HeapAllocator());
	REQUIRE(state.m_Thread != nullptr);
	state.m_Fiber = jobs::fiber::CreateFiberContext(core::HeapAllocator(), 128 * 1024, FiberSwitchTestEntry, &state);

	if (state.m_Fiber == nullptr)
	{
		jobs::fiber::ReleaseThreadFiber(state.m_Thread);
		FAIL("Could not create fiber");

		return;
	}

	for (u32 round = 1; round <= 4; ++round)
	{
		jobs::fiber::SwitchFiber(state.m_Thread, state.m_Fiber);
		CHECK(state.m_Round == round);
		CHECK(state.m_StackPreserved);
	}

	jobs::fiber::DestroyFiberContext(state.m_Fiber);
	jobs::fiber::ReleaseThreadFiber(state.m_Thread);
}

// Locals whose address escapes must survive a switch away and back, for the thread fiber and for a created fiber.
// Under ASan with detect_stack_use_after_return they live on a per-fiber fake stack; SwitchFiber must not tell ASan
// that an outgoing fiber is gone for good, because that unmaps the fake stack and the next fiber's fake stack (often
// mapped at the same address) would overwrite the suspended locals.
namespace
{
	constexpr u32 ESCAPED_LOCAL_COUNT = 64;
	constexpr u32 THREAD_PATTERN = 0x7A7A0000;
	constexpr u32 KEEPER_PATTERN = 0x4B4B0000;
	constexpr u32 SCRIBBLER_PATTERN = 0x5C5C0000;
	constexpr u32 VALUE_WRITTEN_BY_THREAD = 0x12345678;

	struct EscapedLocalsTestState
	{
		jobs::fiber::FiberContext* m_Thread = nullptr;
		// suspends with escaped locals, checked when resumed
		jobs::fiber::FiberContext* m_Keeper = nullptr;
		// fills escaped locals of its own in between
		jobs::fiber::FiberContext* m_Scribbler = nullptr;
		u32* m_KeeperLocals = nullptr;
		bool m_KeeperLocalsPreserved = false;
	};

	void FillPattern(u32* values, u32 pattern)
	{
		for (u32 i = 0; i < ESCAPED_LOCAL_COUNT; ++i)
		{
			values[i] = pattern + i;
		}
	}

	bool HasPattern(const u32* values, u32 pattern, u32 firstIndex)
	{
		for (u32 i = firstIndex; i < ESCAPED_LOCAL_COUNT; ++i)
		{
			if (values[i] != pattern + i)
			{
				return false;
			}
		}

		return true;
	}

	void EscapedLocalsKeeperEntry(void* argument)
	{
		EscapedLocalsTestState& state = *static_cast<EscapedLocalsTestState*>(argument);
		u32 locals[ESCAPED_LOCAL_COUNT];
		FillPattern(locals, KEEPER_PATTERN);
		state.m_KeeperLocals = locals; // escapes: a fake-stack slot under ASan
		jobs::fiber::SwitchFiber(state.m_Keeper, state.m_Thread);
		// The thread wrote locals[0] through the escaped pointer while this fiber was suspended.
		state.m_KeeperLocalsPreserved = locals[0] == VALUE_WRITTEN_BY_THREAD && HasPattern(locals, KEEPER_PATTERN, 1);

		state.m_KeeperLocals = nullptr;

		for (;;)
		{
			jobs::fiber::SwitchFiber(state.m_Keeper, state.m_Thread);
		}
	}

	void EscapedLocalsScribblerEntry(void* argument)
	{
		EscapedLocalsTestState& state = *static_cast<EscapedLocalsTestState*>(argument);

		for (;;)
		{
			u32 locals[ESCAPED_LOCAL_COUNT];
			u32* volatile escaped = locals; // escapes: a fake-stack slot under ASan
			FillPattern(escaped, SCRIBBLER_PATTERN);
			jobs::fiber::SwitchFiber(state.m_Scribbler, state.m_Thread);
		}
	}
} // namespace

TEST_CASE("JobsFiberSwitchKeepsEscapedLocalsOfSuspendedFibers")
{
	EscapedLocalsTestState state;
	state.m_Thread = jobs::fiber::AcquireThreadFiber(core::HeapAllocator());
	REQUIRE(state.m_Thread != nullptr);
	state.m_Keeper = jobs::fiber::CreateFiberContext(core::HeapAllocator(), 128 * 1024, EscapedLocalsKeeperEntry, &state);

	state.m_Scribbler = jobs::fiber::CreateFiberContext(core::HeapAllocator(), 128 * 1024, EscapedLocalsScribblerEntry, &state);

	REQUIRE(state.m_Keeper != nullptr);
	REQUIRE(state.m_Scribbler != nullptr);

	u32 threadLocals[ESCAPED_LOCAL_COUNT];
	// escapes: a fake-stack slot of the thread under ASan
	u32* volatile escapedThreadLocals = threadLocals;
	FillPattern(escapedThreadLocals, THREAD_PATTERN);

	jobs::fiber::SwitchFiber(state.m_Thread, state.m_Keeper); // the keeper suspends with its locals
	REQUIRE(state.m_KeeperLocals != nullptr);

	for (u32 round = 0; round < 4; ++round)
	{
		jobs::fiber::SwitchFiber(state.m_Thread, state.m_Scribbler);
	}

	CHECK(HasPattern(threadLocals, THREAD_PATTERN, 0));
	state.m_KeeperLocals[0] = VALUE_WRITTEN_BY_THREAD;
	jobs::fiber::SwitchFiber(state.m_Thread, state.m_Keeper);
	CHECK(state.m_KeeperLocalsPreserved);
	CHECK(HasPattern(threadLocals, THREAD_PATTERN, 0));

	jobs::fiber::DestroyFiberContext(state.m_Scribbler);
	jobs::fiber::DestroyFiberContext(state.m_Keeper);
	jobs::fiber::ReleaseThreadFiber(state.m_Thread);
}
#endif

// ---- Fiber wait (JobWaitType::SUSPEND_FIBER, benchmark set only) ------------------------------------------------------
#if JOBS_ENABLE_VARIANTS
// The counter handshake (COUNTER_WAITER_BIT) must leave every counter clean, the pool limit must fall back to
// helping instead of failing, and deep fork-join must give the same results as help-while-wait.
TEST_CASE("JobsFiberWaitRunsForkJoin")
{
	for (u32 workers : WORKER_COUNTS)
	{
		for (u32 fibersPerThread : { 2u, jobs::DEFAULT_FIBERS_PER_THREAD })
		{
			jobs::JobSystem system
			(
				{
					.m_WorkerThreadCount = workers,
					.m_WaitType = jobs::JobWaitType::SUSPEND_FIBER,
					.m_FibersPerThread = fibersPerThread,
				}
			);

			CHECK(Fibonacci(system, 22) == 17711);
		}
	}
}

// One counter waited on again and again: after each Wait it must read zero with no waiter left behind.
TEST_CASE("JobsFiberWaitLeavesCountersClean")
{
	jobs::JobSystem system
	(
		{
			.m_WorkerThreadCount = 4,
			.m_WaitType = jobs::JobWaitType::SUSPEND_FIBER,
		}
	);

	jobs::Counter counter;
	std::atomic<u32> total{ 0 };

	for (u32 round = 0; round < 2000; ++round)
	{
		for (u32 i = 0; i < 8; ++i)
		{
			jobs::Submit
			(
				system,
				"round",
				&counter,
				[&total]()
				{
					// long enough that the waiter usually parks before the last job ends
					std::this_thread::yield();

					total.fetch_add(1, std::memory_order_relaxed);
				}
			);
		}

		jobs::Wait(system, counter);
		CHECK(counter.m_PendingCount.load() == 0);
		CHECK(counter.m_SuspendedWaiter.load() == nullptr);
	}

	CHECK(total.load() == 2000u * 8u);
}

// Jobs on a worker wait on one shared counter at the same time: only one fiber may park on a counter, the others
// must fall back to helping, and every wait must still end.
TEST_CASE("JobsFiberWaitSharedCounter")
{
	jobs::JobSystem system
	(
		{
			.m_WorkerThreadCount = 4,
			.m_WaitType = jobs::JobWaitType::SUSPEND_FIBER,
		}
	);

	jobs::Counter shared;
	std::atomic<u32> total{ 0 };

	for (u32 i = 0; i < 256; ++i)
	{
		jobs::Submit
		(
			system,
			"work",
			&shared,
			[&total]()
			{
				total.fetch_add(1, std::memory_order_relaxed);
			}
		);
	}

	jobs::Counter waiters;

	for (u32 i = 0; i < 6; ++i)
	{
		jobs::Submit
		(
			system,
			"waiter",
			&waiters,
			[&system, &shared]()
			{
				jobs::Wait(system, shared);
			}
		);
	}

	jobs::Wait(system, waiters);
	jobs::Wait(system, shared);
	CHECK(total.load() == 256u);
	CHECK(shared.m_PendingCount.load() == 0);
}

namespace
{
	// A fiber test whose bug would hang waits at most this long, then fails.
	constexpr std::chrono::seconds FIBER_TEST_TIMEOUT{ 5 };

	// Yields until `isReached` returns true; false when the timeout ran out first.
	template <typename Condition>
	bool YieldUntil(Condition isReached, std::chrono::seconds timeout = FIBER_TEST_TIMEOUT)
	{
		const auto deadline = std::chrono::steady_clock::now() + timeout;

		while (!isReached())
		{
			if (std::chrono::steady_clock::now() > deadline)
			{
				return false;
			}

			std::this_thread::yield();
		}

		return true;
	}

	// A job of `system` parks on a counter over and over while threads that the counter does not wait for add jobs of
	// `producerSystem` (one blocking thread, a blocking queue of 1) to it and finish them, as a streaming producer does.
	// Exactly one of the jobs that count it down may resume the waiter.
	void CheckParkedWaiterResumesOnce(jobs::JobSystem& system, jobs::JobSystem& producerSystem)
	{
		constexpr u32 ROUND_COUNT = 4000;
		constexpr u32 PRODUCER_COUNT = 3;
		// With the one blocking thread held and its queue full, every further SubmitBlocking runs on the caller: the job
		// is added to the counter and finished at once.
		std::atomic<bool> isBlockerStarted{ false };
		std::atomic<bool> shouldReleaseBlocker{ false };
		jobs::Counter blockers;
		jobs::SubmitBlocking
		(
			producerSystem,
			"blocker",
			&blockers,
			[&isBlockerStarted, &shouldReleaseBlocker]()
			{
				isBlockerStarted = true;

				while (!shouldReleaseBlocker.load())
				{
					std::this_thread::yield();
				}
			}
		);

		REQUIRE(YieldUntil([&isBlockerStarted]() { return isBlockerStarted.load(); }));

		jobs::SubmitBlocking
		(
			producerSystem,
			"queue filler",
			&blockers,
			[]()
			{
			}
		);

		jobs::Counter shared;
		std::atomic<bool> shouldStopProducers{ false };
		std::vector<std::thread> producers;

		for (u32 i = 0; i < PRODUCER_COUNT; ++i)
		{
			producers.emplace_back
			(
				[&producerSystem, &shared, &shouldStopProducers]()
				{
					while (!shouldStopProducers.load(std::memory_order_relaxed))
					{
						jobs::SubmitBlocking
						(
							producerSystem,
							"produced",
							&shared,
							[]()
							{
							}
						);

						std::this_thread::yield();
					}
				}
			);
		}

		jobs::Counter waiters;
		std::atomic<u32> finishedRoundCount{ 0 };
		jobs::Submit
		(
			system,
			"waiter",
			&waiters,
			[&system, &shared, &finishedRoundCount]()
			{
				for (u32 round = 0; round < ROUND_COUNT; ++round)
				{
					std::atomic<bool> isChildStarted{ false };
					jobs::Submit
					(
						system,
						"child",
						&shared,
						[&isChildStarted]()
						{
							isChildStarted = true;
							// long enough that the waiter usually parks first
							std::this_thread::yield();
						}
					);

					// Once another thread runs the child, the wait has nothing of its own to run and parks.
					YieldUntil([&isChildStarted]() { return isChildStarted.load(); });

					jobs::Wait(system, shared);
					finishedRoundCount.fetch_add(1, std::memory_order_relaxed);
				}
			}
		);

		jobs::Wait(system, waiters);
		shouldStopProducers = true;

		for (std::thread& producer : producers)
		{
			producer.join();
		}

		shouldReleaseBlocker = true;
		jobs::Wait(producerSystem, blockers);
		CHECK(finishedRoundCount.load() == ROUND_COUNT);
		CHECK(shared.m_PendingCount.load() == 0);
		CHECK(shared.m_SuspendedWaiter.load() == nullptr);
	}
} // namespace

TEST_CASE("JobsFiberWaitResumesOnceWhileJobsAreAdded")
{
	jobs::JobSystem system(jobs::JobSystemDesc
	{
		.m_WorkerThreadCount = 2,
		.m_WaitType = jobs::JobWaitType::SUSPEND_FIBER,
		.m_BlockingThreadCount = 1,
		.m_BlockingQueueCapacity = 1,
	});

	CheckParkedWaiterResumesOnce(system, system);
}

// The added jobs belong to a system that never parks a fiber: its jobs resume the other system's waiter too.
TEST_CASE("JobsFiberWaitResumesOnceWhileAnotherSystemAddsJobs")
{
	jobs::JobSystem system(jobs::JobSystemDesc
	{
		.m_WorkerThreadCount = 2,
		.m_WaitType = jobs::JobWaitType::SUSPEND_FIBER,
	});

	jobs::JobSystem producerSystem(jobs::JobSystemDesc
	{
		.m_WorkerThreadCount = 1,
		.m_WaitType = jobs::JobWaitType::HELP,
		.m_BlockingThreadCount = 1,
		.m_BlockingQueueCapacity = 1,
	});

	CheckParkedWaiterResumesOnce(system, producerSystem);
}

#if JOBS_HAS_FIBERS
// A background job parks, holding the only place under the background worker limit, and the counter it waits on then
// gets a background job. A worker must still be able to take that job.
TEST_CASE("JobsFiberWaitInBackgroundJobGivesItsPlaceBack")
{
	jobs::JobSystem system(jobs::JobSystemDesc
	{
		.m_WorkerThreadCount = 2,
		.m_WaitType = jobs::JobWaitType::SUSPEND_FIBER,
		.m_BackgroundWorkerLimit = 1,
	});

	struct Observations
	{
		std::atomic<bool> m_IsChildStarted{ false };
		std::atomic<bool> m_WasWaiterParked{ false };
		std::atomic<bool> m_HasLateJobRun{ false };
		std::atomic<bool> m_DidLateJobRunInTime{ false };
		std::atomic<bool> m_IsLateJobWaitOver{ false };
	};

	Observations observations;
	jobs::Counter shared;
	jobs::Counter outer;
	jobs::SubmitBackground
	(
		system,
		"waiting background job",
		&outer,
		[&system, &shared, &observations]()
		{
			jobs::Submit
			(
				system,
				"child",
				&shared,
				[&system, &shared, &observations]()
				{
					observations.m_IsChildStarted = true;
					observations.m_WasWaiterParked = YieldUntil
					(
						[&shared]()
						{
							return shared.m_PendingCount.load() >= jobs::COUNTER_WAITER_BIT;
						}
					);

					jobs::SubmitBackground
					(
						system,
						"late background job",
						&shared,
						[&observations]()
						{
							observations.m_HasLateJobRun = true;
						}
					);

					// This thread stays busy here, so only the parked job's thread can take the late job.
					observations.m_DidLateJobRunInTime = YieldUntil
					(
						[&observations]()
						{
							return observations.m_HasLateJobRun.load();
						}
					);

					observations.m_IsLateJobWaitOver = true;
				}
			);

			YieldUntil([&observations]() { return observations.m_IsChildStarted.load(); });

			jobs::Wait(system, shared);
		}
	);

	// No Wait yet: a wait on a counter with background jobs would run them on this thread, so it starts only after the
	// child gave up or saw the late job run. The child's own timeout starts later than this one, hence the longer wait.
	YieldUntil
	(
		[&observations]() { return observations.m_IsLateJobWaitOver.load(); },
		3 * FIBER_TEST_TIMEOUT
	);

	// If the place were not given back, the late job would still be queued here and this wait would run it, so the test fails
	// instead of hanging.
	jobs::Wait(system, outer);
	CHECK(observations.m_WasWaiterParked.load());
	CHECK(observations.m_DidLateJobRunInTime.load());
	CHECK(YieldUntil([&system]() { return system.m_BackgroundLane->m_RunningCount.load() == 0; }));
}

// A thread that loops on RunOneQueuedJob must resume its own ready fibers.
//
// Why:
//   - A parked job continues only on the thread it parked on.
//   - A dependency-graph executor is one that loops like this.
//
// Setup, with flags and without timing:
//   - The one worker stays in a job.
//   - Two blocking jobs hold the counters that "first" and "second" wait on.
//
// Sequence:
//   - "first" parks the creating thread's fiber, "second" parks the next one, "first" resumes and ends.
//   - "second" then becomes ready while the creating thread is in nothing but the RunOneQueuedJob loop.
TEST_CASE("JobsFiberRunOneQueuedJobResumesReadyFibers")
{
	jobs::JobSystem system
	(
		{
			.m_WorkerThreadCount = 1,
			.m_QueueType = jobs::JobQueueType::CHASE_LEV_DEQUE, // a foreign thread's job stays out of the creator's deque
			.m_WaitType = jobs::JobWaitType::SUSPEND_FIBER,
			.m_BlockingThreadCount = 2,
		}
	);

	// One record, so that a job's capture is one pointer.
	struct Observations
	{
		jobs::JobSystem* m_System = nullptr;
		std::atomic<bool> m_IsWorkerHeld{ false };
		std::atomic<bool> m_ShouldReleaseWorker{ false };
		std::atomic<bool> m_IsFirstGateOpen{ false };
		std::atomic<bool> m_IsSecondGateOpen{ false };
		std::atomic<bool> m_IsFirstDone{ false };
		std::atomic<bool> m_IsSecondDone{ false };
		jobs::Counter m_Worker;
		jobs::Counter m_FirstGate;
		jobs::Counter m_SecondGate;
		jobs::Counter m_First;
		jobs::Counter m_Second;
	};

	Observations observations;
	observations.m_System = &system;
	Observations* const shared = &observations;
	jobs::Submit
	(
		system,
		"hold worker",
		&observations.m_Worker,
		[shared]()
		{
			shared->m_IsWorkerHeld = true;
			YieldUntil([shared]() { return shared->m_ShouldReleaseWorker.load(); });
		}
	);

	// The creating thread runs no job here, so the worker takes it.
	REQUIRE(YieldUntil([shared]() { return shared->m_IsWorkerHeld.load(); }));

	jobs::SubmitBlocking
	(
		system,
		"first gate",
		&observations.m_FirstGate,
		[shared]()
		{
			YieldUntil([shared]() { return shared->m_IsFirstGateOpen.load(); });
		}
	);

	jobs::SubmitBlocking
	(
		system,
		"second gate",
		&observations.m_SecondGate,
		[shared]()
		{
			YieldUntil([shared]() { return shared->m_IsSecondGateOpen.load(); });
		}
	);

	jobs::Submit
	(
		system,
		"first",
		&observations.m_First,
		[shared]()
		{
			// Submitted from a foreign thread, so the wait below does not run it as a job of its own deque; the fiber
			// that takes over steals it.
			std::thread submitter
			(
				[shared]()
				{
					jobs::Submit
					(
						*shared->m_System,
						"second",
						&shared->m_Second,
						[shared]()
						{
							shared->m_IsFirstGateOpen = true;
							jobs::Wait(*shared->m_System, shared->m_SecondGate);
							shared->m_IsSecondDone = true;
						}
					);
				}
			);

			submitter.join();
			jobs::Wait(*shared->m_System, shared->m_FirstGate);
			shared->m_IsFirstDone = true;
		}
	);

	const auto runJobsUntil = [&system](const std::atomic<bool>& isDone)
	{
		return YieldUntil
		(
			[&system, &isDone]()
			{
				if (!isDone.load())
				{
					jobs::RunOneQueuedJob(system);
				}

				return isDone.load();
			}
		);
	};

	CHECK(runJobsUntil(observations.m_IsFirstDone));
	CHECK_FALSE(observations.m_IsSecondDone.load()); // "second" is parked on its gate
	observations.m_IsSecondGateOpen = true;
	CHECK(runJobsUntil(observations.m_IsSecondDone));
	// These waits park the creating thread, whose other fiber resumes whatever is still parked, so a failure above ends
	// here too.
	jobs::Wait(system, observations.m_Second);
	jobs::Wait(system, observations.m_First);
	observations.m_ShouldReleaseWorker = true;
	jobs::Wait(system, observations.m_Worker);
	jobs::Wait(system, observations.m_FirstGate);
	jobs::Wait(system, observations.m_SecondGate);
}

// Two fibers of one worker yield to each other, so its ready list never empties, and a third fiber that becomes ready
// meanwhile must still be resumed by one of those yields. The creating thread runs no job until the end, and the one
// worker takes the three jobs in the order they were submitted: "partner" and "late" park on their gates, then "driver"
// opens one gate at a time and sees each fiber on the ready stack before it yields.
TEST_CASE("JobsFiberYieldResumesFiberThatBecomesReadyLate")
{
	jobs::JobSystem system(jobs::JobSystemDesc
	{
		.m_WorkerThreadCount = 1,
		.m_WaitType = jobs::JobWaitType::SUSPEND_FIBER,
		.m_BlockingThreadCount = 2,
	});

	// One record, so that a job's capture is two pointers.
	struct Schedule
	{
		jobs::Counter m_PartnerGate;
		jobs::Counter m_LateGate;
		std::atomic<bool> m_IsPartnerGateOpen{ false };
		std::atomic<bool> m_IsLateGateOpen{ false };
		std::atomic<bool> m_HasPartnerResumed{ false };
		std::atomic<bool> m_HasLateResumed{ false };
		std::atomic<bool> m_ShouldStop{ false };
		std::atomic<bool> m_IsDriverDone{ false };
		bool m_WereBothParked = false;
		bool m_DidPartnerResume = false;
		bool m_WasLateReady = false;
		bool m_DidLateResumeWhileYielding = false;
	};

	Schedule schedule;
	jobs::SubmitBlocking
	(
		system,
		"partner gate",
		&schedule.m_PartnerGate,
		[&schedule]()
		{
			YieldUntil
			(
				[&schedule]() { return schedule.m_IsPartnerGateOpen.load(); },
				4 * FIBER_TEST_TIMEOUT
			);
		}
	);

	jobs::SubmitBlocking
	(
		system,
		"late gate",
		&schedule.m_LateGate,
		[&schedule]()
		{
			YieldUntil
			(
				[&schedule]() { return schedule.m_IsLateGateOpen.load(); },
				4 * FIBER_TEST_TIMEOUT
			);
		}
	);

	jobs::Counter fibers;
	jobs::Submit
	(
		system,
		"partner",
		&fibers,
		[&system, &schedule]()
		{
			// more than the driver makes, so the partner outlasts it
			constexpr u32 PARTNER_YIELD_LIMIT = 1000;
			jobs::Wait(system, schedule.m_PartnerGate);
			schedule.m_HasPartnerResumed = true;

			for (u32 i = 0; i < PARTNER_YIELD_LIMIT && !schedule.m_ShouldStop.load(); ++i)
			{
				jobs::RunOneQueuedJob(system); // nothing is queued: this only yields
			}
		}
	);

	jobs::Submit
	(
		system,
		"late",
		&fibers,
		[&system, &schedule]()
		{
			jobs::Wait(system, schedule.m_LateGate);
			schedule.m_HasLateResumed = true;
		}
	);

	jobs::Submit
	(
		system,
		"driver",
		&fibers,
		[&system, &schedule]()
		{
			constexpr u32 DRIVER_YIELD_LIMIT = 100; // two yields are enough; the rest is margin
			const jobs::FiberThread& worker = system.m_FiberThreads[1];
			const auto isFiberOnReadyStack = [&worker]() { return worker.m_ReadyStack.load() != nullptr; };

			schedule.m_WereBothParked = worker.m_ParkedFiberCount == 2;
			schedule.m_IsPartnerGateOpen = true;

			if (YieldUntil(isFiberOnReadyStack))
			{
				// resumes the partner, which yields back and stays on the ready list
				jobs::RunOneQueuedJob(system);
			}

			schedule.m_DidPartnerResume = schedule.m_HasPartnerResumed.load();
			schedule.m_IsLateGateOpen = true;
			schedule.m_WasLateReady = YieldUntil(isFiberOnReadyStack);

			for (u32 i = 0; i < DRIVER_YIELD_LIMIT && !schedule.m_HasLateResumed.load(); ++i)
			{
				jobs::RunOneQueuedJob(system);
			}

			schedule.m_DidLateResumeWhileYielding = schedule.m_HasLateResumed.load();
			schedule.m_ShouldStop = true;
			schedule.m_IsDriverDone = true;
		}
	);

	// No Wait before the driver is done: it would let this thread take one of the jobs.
	CHECK(YieldUntil
	(
		[&schedule]() { return schedule.m_IsDriverDone.load(); },
		3 * FIBER_TEST_TIMEOUT
	));

	// With both yielders gone a worker resumes whatever is still parked, so a failure ends here too.
	schedule.m_ShouldStop = true;
	schedule.m_IsPartnerGateOpen = true;
	schedule.m_IsLateGateOpen = true;
	jobs::Wait(system, fibers);
	jobs::Wait(system, schedule.m_PartnerGate);
	jobs::Wait(system, schedule.m_LateGate);
	CHECK(schedule.m_WereBothParked);
	CHECK(schedule.m_DidPartnerResume);
	CHECK(schedule.m_WasLateReady);
	CHECK(schedule.m_DidLateResumeWhileYielding);
}

// Repeatedly creating and destroying a SUSPEND_FIBER job system must retire pooled fibers on both the creator and the
// workers (under ASan, each pooled fiber exits through ExitFiber so its fake stack is freed instead of retained).
TEST_CASE("JobsFiberWaitRepeatedCreateDestroy")
{
	constexpr u32 LIFECYCLE_COUNT = 16;
	constexpr u32 WORKER_COUNT = 2;
	constexpr u32 FIBERS_PER_THREAD = 4;

	for (u32 round = 0; round < LIFECYCLE_COUNT; ++round)
	{
		jobs::JobSystem system(jobs::JobSystemDesc
		{
			.m_WorkerThreadCount = WORKER_COUNT,
			.m_WaitType = jobs::JobWaitType::SUSPEND_FIBER,
			.m_FibersPerThread = FIBERS_PER_THREAD,
			.m_BlockingThreadCount = 1,
		});

		// Park the creator's fiber so thread 0 creates at least one pooled fiber.
		jobs::Counter creatorGate;
		jobs::SubmitBlocking
		(
			system,
			"creator gate",
			&creatorGate,
			[&creatorGate]()
			{
				YieldUntil
				(
					[&creatorGate]()
					{
						return creatorGate.m_PendingCount.load(std::memory_order_acquire) >= jobs::COUNTER_WAITER_BIT;
					}
				);
			}
		);

		jobs::Wait(system, creatorGate);

		// Park a worker's fiber while the creator only polls, so a worker creates at least one pooled fiber too.
		jobs::Counter workerGate;
		jobs::Counter workerDone;
		jobs::Submit
		(
			system,
			"worker parker",
			&workerDone,
			[&system, &workerGate]()
			{
				jobs::SubmitBlocking
				(
					system,
					"worker gate",
					&workerGate,
					[&workerGate]()
					{
						YieldUntil
						(
							[&workerGate]()
							{
								return workerGate.m_PendingCount.load(std::memory_order_acquire) >= jobs::COUNTER_WAITER_BIT;
							}
						);
					}
				);

				jobs::Wait(system, workerGate);
			}
		);

		CHECK(YieldUntil([&workerDone]() { return jobs::IsCounterDone(workerDone); }));

		jobs::Wait(system, workerDone);
		CHECK(Fibonacci(system, 16) == 987);
		CHECK(system.m_FiberThreads[0].m_CreatedFiberCount > 0);
		u32 workerCreatedFibers = 0;

		for (u32 i = 1; i <= WORKER_COUNT; ++i)
		{
			workerCreatedFibers += system.m_FiberThreads[i].m_CreatedFiberCount;
		}

		CHECK(workerCreatedFibers > 0);
	}
}
#endif

#endif // JOBS_ENABLE_VARIANTS

#if JOBS_FIBER_HAS_STACK_GUARD && defined(__linux__)
// ---- Fiber stack guard page -----------------------------------------------------------------------------------------
// The overflow runs in a forked child, because the point of the guard is that the process faults. A signal handler on
// an alternate stack (the overflowed one cannot run it) reports whether the faulting address was inside the guard
// page, so the test fails when the overflow runs into anything else, which is what an unguarded stack would do.
namespace
{
	constexpr int CHILD_EXIT_FAULT_IN_GUARD = 42;
	constexpr int CHILD_EXIT_FAULT_ELSEWHERE = 43;
	constexpr int CHILD_EXIT_NO_FAULT = 44;
	constexpr std::size_t FAULT_HANDLER_STACK_SIZE = 64 * 1024;
	constexpr u32 GUARD_TEST_FIBER_STACK_SIZE = 64 * 1024;
	// Far more frames than fit in the test's stack; a bound only so the compiler does not call the recursion infinite.
	constexpr u32 OVERFLOW_RECURSION_LIMIT = 1u << 24;
	// Matches PARALLEL_FOR_BATCH_JOB_COUNT in JobSystem.cpp (the largest known stack frame on a fiber).
	constexpr std::size_t LARGEST_KNOWN_FIBER_BATCH_JOBS = 64;
	// One extra 4 KB page of margin above the largest known frame so an overflow cannot step over the guard.
	constexpr std::size_t FIBER_GUARD_MARGIN_BYTES = 4096;

	jobs::fiber::StackOverflowGuard g_GuardUnderTest;

	void ReportFaultAddress(int, siginfo_t* info, void*)
	{
		const char* const address = static_cast<const char*>(info->si_addr);
		const bool isInGuard = address >= static_cast<const char*>(g_GuardUnderTest.m_Begin) &&
			address < static_cast<const char*>(g_GuardUnderTest.m_End);

		_exit(isInGuard ? CHILD_EXIT_FAULT_IN_GUARD : CHILD_EXIT_FAULT_ELSEWHERE);
	}

	// A frame of 512 bytes, smaller than a page, so the recursion cannot step over the guard.
	u32 RecurseUntilFault(u32 depth)
	{
		volatile u8 frame[512];
		frame[0] = static_cast<u8>(depth);

		if (depth == OVERFLOW_RECURSION_LIMIT)
		{
			return frame[0];
		}

		return RecurseUntilFault(depth + 1) + frame[0];
	}

	void OverflowingFiberEntry(void*)
	{
		RecurseUntilFault(0);
		_exit(CHILD_EXIT_NO_FAULT);
	}

	void IgnoreFiberEntry(void*) {}

	[[noreturn]] void RunOverflowInThisProcess()
	{
		static u8 handlerStack[FAULT_HANDLER_STACK_SIZE];
		stack_t alternateStack{};
		alternateStack.ss_sp = handlerStack;
		alternateStack.ss_size = sizeof(handlerStack);
		sigaltstack(&alternateStack, nullptr);
		struct sigaction action{};
		action.sa_sigaction = ReportFaultAddress;
		action.sa_flags = SA_SIGINFO | SA_ONSTACK;
		sigaction(SIGSEGV, &action, nullptr);
		sigaction(SIGBUS, &action, nullptr);
		jobs::fiber::FiberContext* const threadFiber = jobs::fiber::AcquireThreadFiber(core::HeapAllocator());

		jobs::fiber::FiberContext* const overflowing =
			jobs::fiber::CreateFiberContext(core::HeapAllocator(), GUARD_TEST_FIBER_STACK_SIZE, OverflowingFiberEntry, nullptr);

		g_GuardUnderTest = jobs::fiber::GetFiberStackGuard(overflowing);
		jobs::fiber::SwitchFiber(threadFiber, overflowing);
		_exit(CHILD_EXIT_NO_FAULT);
	}
} // namespace

TEST_CASE("JobsFiberStackOverflowFaultsInTheGuardPage")
{
	const pid_t child = fork();
	REQUIRE(child >= 0);

	if (child == 0)
	{
		RunOverflowInThisProcess();
	}

	int status = 0;
	REQUIRE(waitpid(child, &status, 0) == child);
	REQUIRE(WIFEXITED(status));
	CHECK(WEXITSTATUS(status) == CHILD_EXIT_FAULT_IN_GUARD);
}

// The guard must not cost the fiber any of the stack it asked for, and the byte just above the guard is usable.
TEST_CASE("JobsFiberStackBytesAboveTheGuardAreUsable")
{
	jobs::fiber::FiberContext* const fiber =
		jobs::fiber::CreateFiberContext(core::HeapAllocator(), GUARD_TEST_FIBER_STACK_SIZE, IgnoreFiberEntry, nullptr);

	REQUIRE(fiber != nullptr);
	const jobs::fiber::StackOverflowGuard guard = jobs::fiber::GetFiberStackGuard(fiber);
	CHECK(guard.m_End > guard.m_Begin);
	volatile u8* const lowestUsableByte = static_cast<volatile u8*>(guard.m_End);

	*lowestUsableByte = 0x5A;
	CHECK(*lowestUsableByte == 0x5A);
	lowestUsableByte[GUARD_TEST_FIBER_STACK_SIZE - 1] = 0xA5;
	CHECK(lowestUsableByte[GUARD_TEST_FIBER_STACK_SIZE - 1] == 0xA5);
	jobs::fiber::DestroyFiberContext(fiber);
}

// The guard must be larger than the biggest known stack frame on a fiber (the ParallelFor job batch) plus margin, so a
// single frame cannot step over it into an adjacent mapping.
TEST_CASE("JobsFiberStackGuardIsLargerThanTheBiggestFrame")
{
	jobs::fiber::FiberContext* const fiber =
		jobs::fiber::CreateFiberContext(core::HeapAllocator(), GUARD_TEST_FIBER_STACK_SIZE, IgnoreFiberEntry, nullptr);

	REQUIRE(fiber != nullptr);
	const jobs::fiber::StackOverflowGuard guard = jobs::fiber::GetFiberStackGuard(fiber);
	REQUIRE(guard.m_End > guard.m_Begin);
	const std::size_t guardBytes =
		static_cast<std::size_t>(static_cast<const u8*>(guard.m_End) - static_cast<const u8*>(guard.m_Begin));

	constexpr std::size_t MINIMUM_GUARD_BYTES = sizeof(jobs::Job) * LARGEST_KNOWN_FIBER_BATCH_JOBS + FIBER_GUARD_MARGIN_BYTES;
	CHECK(guardBytes >= MINIMUM_GUARD_BYTES);
	jobs::fiber::DestroyFiberContext(fiber);
}
#endif

// ---- Isolation (IsolationScope) ---------------------------------------------------------------------------------------------
// Each test runs once without IsolationScope as the control: the hazard must really happen there, or the isolated run would
// prove nothing. The one worker is kept busy or the steal order forced, so neither run depends on timing.
namespace
{
	// The control run (no IsolationScope) waits for the unrelated job to run, so it ends as soon as the job has run and a slow
	// machine only makes it wait longer; the deadline is the time after which the hazard is called absent.
	constexpr u32 ISOLATION_CONTROL_DEADLINE_MILLISECONDS = 10000;
	// The isolated run has no event to wait for: the unrelated job must not run, so this is the window it is watched for.
	constexpr u32 ISOLATION_ABSENCE_WINDOW_MILLISECONDS = 30;

	// Spins until `flag` is set or `milliseconds` have passed; true when the flag was set.
	bool SpinUntilFlagOrMilliseconds(const std::atomic<bool>& flag, u32 milliseconds)
	{
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(milliseconds);

		while (!flag.load(std::memory_order_acquire))
		{
			if (std::chrono::steady_clock::now() >= deadline)
			{
				return false;
			}

			std::this_thread::yield();
		}

		return true;
	}

	// A scheduler regression that never starts a blocker must end the run with a message, not hang until the ctest time limit.
	constexpr std::chrono::seconds SPIN_WATCHDOG_TIMEOUT{ 60 };

	void SpinUntil(const std::atomic<bool>& flag)
	{
		const auto deadline = std::chrono::steady_clock::now() + SPIN_WATCHDOG_TIMEOUT;

		while (!flag.load(std::memory_order_acquire))
		{
			if (std::chrono::steady_clock::now() > deadline)
			{
				std::fprintf(stderr, "JobsTests: a job or thread never reached the awaited state within the watchdog time\n");
				std::abort();
			}

			std::this_thread::yield();
		}
	}

	struct LockThenWaitResult
	{
		bool m_WasUnrelatedRunInsideLock = false;
		bool m_WasUnrelatedHelpedAfterTheRegion = false;
	};

	// The holder is the only thread that can take the unrelated job: the one worker is held by a blocker. The awaited job
	// runs on a blocking thread, so while the holder waits it has nothing of its own to do.
	LockThenWaitResult RunLockThenWait(bool useIsolate, jobs::JobWaitType waitType)
	{
		jobs::JobSystem system
		(
			{
				.m_WorkerThreadCount = 1,
				.m_WaitType = waitType,
				.m_BlockingThreadCount = 1,
			}
		);

		std::atomic<bool> isBlockerRunning{ false };
		std::atomic<bool> isBlockerReleased{ false };
		jobs::Counter blocker;
		jobs::Submit
		(
			system,
			"blocker",
			&blocker,
			[&isBlockerRunning, &isBlockerReleased]()
			{
				isBlockerRunning.store(true, std::memory_order_release);
				SpinUntil(isBlockerReleased);
			}
		);

		SpinUntil(isBlockerRunning);
		const std::thread::id holderThread = std::this_thread::get_id();
		std::atomic<bool> isHoldingLock{ false };
		std::atomic<bool> wasRunInsideLock{ false };
		std::atomic<bool> hasUnrelatedRun{ false };
		jobs::Counter unrelated;
		jobs::Submit
		(
			system,
			"unrelated",
			&unrelated,
			[&isHoldingLock, &wasRunInsideLock, &hasUnrelatedRun, holderThread]()
			{
				if (std::this_thread::get_id() == holderThread &&
					isHoldingLock.load(std::memory_order_acquire))
				{
					wasRunInsideLock.store(true, std::memory_order_release);
				}

				hasUnrelatedRun.store(true, std::memory_order_release);
			}
		);

		{
			std::optional<jobs::IsolationScope> isolate;

			if (useIsolate)
			{
				isolate.emplace(system);
			}

			isHoldingLock.store(true, std::memory_order_release);
			jobs::Counter awaited;
			jobs::SubmitBlocking
			(
				system,
				"awaited",
				&awaited,
				[&hasUnrelatedRun, useIsolate]()
				{
					SpinUntilFlagOrMilliseconds
					(
						hasUnrelatedRun,
						useIsolate ? ISOLATION_ABSENCE_WINDOW_MILLISECONDS : ISOLATION_CONTROL_DEADLINE_MILLISECONDS
					);
				}
			);

			jobs::Wait(system, awaited);
			isHoldingLock.store(false, std::memory_order_release);
		}
		LockThenWaitResult result;
		result.m_WasUnrelatedRunInsideLock = wasRunInsideLock.load(std::memory_order_acquire);
		// the worker is still held: only the end of the region lets this thread help again
		jobs::Wait(system, unrelated);
		result.m_WasUnrelatedHelpedAfterTheRegion = jobs::IsCounterDone(unrelated);
		isBlockerReleased.store(true, std::memory_order_release);
		jobs::Wait(system, blocker);

		return result;
	}

	// A job of the region is stolen by the worker, whose nested Wait must not help with an unrelated job. The unrelated
	// job is queued only once the worker is inside the stolen job, so the worker's steal cannot reach it first.
	bool RunStolenJobWait(bool useIsolate, jobs::JobWaitType waitType)
	{
		jobs::JobSystem system
		(
			{
				.m_WorkerThreadCount = 1,
				.m_WaitType = waitType,
				.m_BlockingThreadCount = 1,
			}
		);

		struct StolenJobState // one pointer in the job's capture: its payload is 40 bytes
		{
			std::atomic<bool> m_IsRunning{ false };
			std::atomic<bool> m_IsUnrelatedQueued{ false };
			std::atomic<bool> m_IsWaiting{ false };
			std::atomic<bool> m_WasUnrelatedRun{ false };
			std::atomic<bool> m_WasRunInside{ false };
			std::atomic<std::thread::id> m_Thread{ std::thread::id() };
		};

		StolenJobState state;
		StolenJobState* const statePointer = &state;
		jobs::Counter stolen;
		{
			std::optional<jobs::IsolationScope> isolate;

			if (useIsolate)
			{
				isolate.emplace(system);
			}

			jobs::JobSystem* const systemPointer = &system;
			jobs::Submit
			(
				system,
				"stolen",
				&stolen,
				[systemPointer, statePointer, useIsolate]()
				{
					statePointer->m_Thread.store(std::this_thread::get_id(), std::memory_order_release);

					statePointer->m_IsRunning.store(true, std::memory_order_release);
					SpinUntil(statePointer->m_IsUnrelatedQueued);
					jobs::Counter awaited;
					jobs::SubmitBlocking
					(
						*systemPointer,
						"awaited",
						&awaited,
						[statePointer, useIsolate]()
						{
							SpinUntilFlagOrMilliseconds
							(
								statePointer->m_WasUnrelatedRun,
								useIsolate ? ISOLATION_ABSENCE_WINDOW_MILLISECONDS : ISOLATION_CONTROL_DEADLINE_MILLISECONDS
							);
						}
					);

					statePointer->m_IsWaiting.store(true, std::memory_order_release);
					jobs::Wait(*systemPointer, awaited);
					statePointer->m_IsWaiting.store(false, std::memory_order_release);
				}
			);
		}
		SpinUntil(state.m_IsRunning);
		jobs::Counter unrelated;
		jobs::Submit
		(
			system,
			"unrelated",
			&unrelated,
			[statePointer]()
			{
				if (std::this_thread::get_id() == statePointer->m_Thread.load(std::memory_order_acquire) &&
					statePointer->m_IsWaiting.load(std::memory_order_acquire))
				{
					statePointer->m_WasRunInside.store(true, std::memory_order_release);
				}

				statePointer->m_WasUnrelatedRun.store(true, std::memory_order_release);
			}
		);

		state.m_IsUnrelatedQueued.store(true, std::memory_order_release);

		while (!jobs::IsCounterDone(stolen)) // poll: this thread must not help, or it would take the unrelated job itself
		{
			std::this_thread::yield();
		}
		jobs::Wait(system, unrelated);

		return state.m_WasRunInside.load(std::memory_order_acquire);
	}
} // namespace

TEST_CASE("JobsIsolationKeepsUnrelatedJobsOffALockHolder")
{
	for (jobs::JobWaitType waitType : WAIT_TYPES)
	{
		CAPTURE(static_cast<int>(waitType));
		const LockThenWaitResult control = RunLockThenWait(false, waitType);
		CHECK(control.m_WasUnrelatedRunInsideLock);
		const LockThenWaitResult isolated = RunLockThenWait(true, waitType);
		CHECK_FALSE(isolated.m_WasUnrelatedRunInsideLock);
		CHECK(isolated.m_WasUnrelatedHelpedAfterTheRegion);
	}
}

TEST_CASE("JobsIsolationCoversStolenJobs")
{
	for (jobs::JobWaitType waitType : WAIT_TYPES)
	{
		CAPTURE(static_cast<int>(waitType));
		CHECK(RunStolenJobWait(false, waitType));
		CHECK_FALSE(RunStolenJobWait(true, waitType));
	}
}

// The inner region leaves the outer region's job queued, and RunOneQueuedJob obeys the region like Wait.
TEST_CASE("JobsNestedIsolationIsStricter")
{
	jobs::JobSystem system({ .m_WorkerThreadCount = 1 });
	std::atomic<bool> isBlockerRunning{ false };
	std::atomic<bool> isBlockerReleased{ false };
	jobs::Counter blocker;
	jobs::Submit
	(
		system,
		"blocker",
		&blocker,
		[&isBlockerRunning, &isBlockerReleased]()
		{
			isBlockerRunning.store(true, std::memory_order_release);
			SpinUntil(isBlockerReleased);
		}
	);

	SpinUntil(isBlockerRunning);
	std::atomic<bool> wasOuterRun{ false };
	{
		jobs::IsolationScope outerRegion(system);
		jobs::Counter outer;
		jobs::Submit
		(
			system,
			"outer",
			&outer,
			[&wasOuterRun]()
			{
				wasOuterRun.store(true, std::memory_order_release);
			}
		);

		{
			jobs::IsolationScope innerRegion(system);
			CHECK_FALSE(jobs::RunOneQueuedJob(system));
			std::atomic<bool> wasInnerRun{ false };
			jobs::Counter inner;
			jobs::Submit
			(
				system,
				"inner",
				&inner,
				[&wasInnerRun]()
				{
					wasInnerRun.store(true, std::memory_order_release);
				}
			);

			jobs::Wait(system, inner);
			CHECK(wasInnerRun.load(std::memory_order_acquire));
			CHECK_FALSE(wasOuterRun.load(std::memory_order_acquire));
		}
		jobs::Wait(system, outer); // back in the outer region, where this job belongs
		CHECK(wasOuterRun.load(std::memory_order_acquire));
	}
	isBlockerReleased.store(true, std::memory_order_release);
	jobs::Wait(system, blocker);
}

// A region must not turn into serial work on the variant that can queue, and must finish on every variant.
TEST_CASE("JobsIsolationCompletesOnEveryVariant")
{
	constexpr u32 ITEM_COUNT = 64;

	for (jobs::JobQueueType queueType : QUEUE_TYPES)
	{
		for (jobs::ParallelForType parallelForType : PARALLEL_FOR_TYPES)
		{
			for (u32 workers : WORKER_COUNTS)
			{
				CAPTURE(static_cast<int>(queueType));
				CAPTURE(static_cast<int>(parallelForType));
				CAPTURE(workers);
				jobs::JobSystem system
				(
					{
						.m_WorkerThreadCount = workers,
						.m_QueueType = queueType,
						.m_ParallelForType = parallelForType,
					}
				);

				jobs::IsolationScope isolate(system);
				std::atomic<u32> visitedCount{ 0 };
				std::atomic<u64> threadMask{ 0 };
				jobs::JobSystem* const systemPointer = &system;
				jobs::ParallelFor
				(
					system,
					"isolated",
					ITEM_COUNT,
					1,
					[&visitedCount, &threadMask, systemPointer](u32 begin, u32 end, u32)
					{
						const auto deadline = std::chrono::steady_clock::now() + std::chrono::microseconds(100);

						while (std::chrono::steady_clock::now() < deadline)
						{
						}

						threadMask.fetch_or(u64{ 1 } << jobs::CurrentThreadIndex(*systemPointer), std::memory_order_relaxed);

						visitedCount.fetch_add(end - begin, std::memory_order_relaxed);
					}
				);

				CHECK(visitedCount.load() == ITEM_COUNT);

				// How many threads took a chunk is reported, not asserted: under machine load one thread may take them all,
				// and the result above is what isolation guarantees.
				if (queueType == jobs::JobQueueType::CHASE_LEV_DEQUE && workers == 8)
				{
					MESSAGE("isolated ParallelFor used " << std::popcount(threadMask.load()) << " thread(s)");
				}

				if (!IsSharedRingQueue(queueType))
				{
					// a recursive fork-join stays bounded inside a region
					CHECK(Fibonacci(system, 15) == 610u);
				}
			}
		}
	}
}

// ---- Background lane (SubmitBackground) ------------------------------------------------------------------------------
namespace
{
	// The plain-Submit control waits for the job to run (ends at once when it does); the background run is watched this long.
	constexpr u32 BACKGROUND_CONTROL_DEADLINE_MILLISECONDS = 10000;
	constexpr u32 BACKGROUND_ABSENCE_WINDOW_MILLISECONDS = 30;
	// long enough for the workers to be asleep
	constexpr u32 SLEEP_PAST_WORKER_IDLE_MILLISECONDS = 20;
	// how long a Wait spins on a running background job while the lane's lock count is watched: the count rises by millions
	// when the Wait takes the lock on every spin, and does not rise when it takes none
	constexpr u32 EMPTY_LANE_OBSERVATION_MILLISECONDS = 30;

	// Holds the one worker of a system until `release` is set, so nothing can leave a queue on its own.
	struct BlockedWorker
	{
		std::atomic<bool> m_IsRunning{ false };
		std::atomic<bool> m_IsReleased{ false };
		jobs::Counter m_Counter;

		void Block(jobs::JobSystem& system)
		{
			BlockedWorker* const self = this;
			jobs::Submit
			(
				system,
				"blocker",
				&m_Counter,
				[self]()
				{
					self->m_IsRunning.store(true, std::memory_order_release);
					SpinUntil(self->m_IsReleased);
				}
			);

			SpinUntil(m_IsRunning);
		}

		void Release(jobs::JobSystem& system)
		{
			m_IsReleased.store(true, std::memory_order_release);
			jobs::Wait(system, m_Counter);
		}
	};
} // namespace

// A thread waiting for something else does not pick up a long job from the background lane. The control submits the same job
// with plain Submit, and there the waiting thread does pick it up.
TEST_CASE("JobsWaitDoesNotPickUpBackgroundJobs")
{
	for (bool useBackgroundLane : { true, false })
	{
		CAPTURE(useBackgroundLane);
		jobs::JobSystem system({ .m_WorkerThreadCount = 1, .m_BlockingThreadCount = 1 });
		BlockedWorker worker;
		worker.Block(system);
		std::atomic<bool> wasRun{ false };
		jobs::Counter longJob;
		const auto body = [&wasRun]()
		{
			wasRun.store(true, std::memory_order_release);
		};

		if (useBackgroundLane)
		{
			jobs::SubmitBackground(system, "long", &longJob, body);
		}
		else
		{
			jobs::Submit(system, "long", &longJob, body);
		}

		jobs::Counter awaited;
		jobs::SubmitBlocking
		(
			system,
			"awaited",
			&awaited,
			[&wasRun, useBackgroundLane]()
			{
				SpinUntilFlagOrMilliseconds
				(
					wasRun,
					useBackgroundLane ? BACKGROUND_ABSENCE_WINDOW_MILLISECONDS : BACKGROUND_CONTROL_DEADLINE_MILLISECONDS
				);
			}
		);

		jobs::Wait(system, awaited);
		CHECK(wasRun.load(std::memory_order_acquire) == !useBackgroundLane);
		worker.Release(system);
		jobs::Wait(system, longJob);
		CHECK(wasRun.load(std::memory_order_acquire));
	}
}

// A Wait on a background counter must help, or a pool whose workers are all busy or waiting would never reach the job.
TEST_CASE("JobsWaitOnABackgroundCounterRunsTheJob")
{
	for (jobs::JobWaitType waitType : WAIT_TYPES)
	{
		CAPTURE(static_cast<int>(waitType));
		jobs::JobSystem system({ .m_WorkerThreadCount = 1, .m_WaitType = waitType });
		BlockedWorker worker;
		worker.Block(system);
		jobs::Counter longJob;
		BlockedWorker* const workerPointer = &worker;
		jobs::SubmitBackground
		(
			system,
			"long",
			&longJob,
			[workerPointer]()
			{
				// only this job frees the worker
				workerPointer->m_IsReleased.store(true, std::memory_order_release);
			}
		);

		jobs::Wait(system, longJob);
		CHECK(jobs::IsCounterDone(longJob));
		CHECK(longJob.m_BackgroundPendingCount.load() == 0);
		worker.Release(system);
	}
}

// The job a Wait waits for is already running on a worker, so the lane is empty: spinning must not take its mutex each time.
TEST_CASE("JobsWaitOnARunningBackgroundJobDoesNotLockTheEmptyLane")
{
	for (jobs::JobWaitType waitType : WAIT_TYPES)
	{
		CAPTURE(static_cast<int>(waitType));
		jobs::JobSystem system({ .m_WorkerThreadCount = 1, .m_WaitType = waitType });
		std::atomic<bool> isRunning{ false };
		std::atomic<bool> isReleased{ false };
		jobs::Counter longJob;
		jobs::SubmitBackground
		(
			system,
			"long",
			&longJob,
			[&isRunning, &isReleased]()
			{
				isRunning.store(true, std::memory_order_release);
				SpinUntil(isReleased);
			}
		);

		SpinUntil(isRunning);
		const u64 lockCountBefore = jobs::GetJobStats(system).m_BackgroundLockCount;
		std::atomic<bool> isWaiterStarted{ false };
		std::thread waiter
		(
			[&system, &longJob, &isWaiterStarted]()
			{
				isWaiterStarted.store(true, std::memory_order_release);
				jobs::Wait(system, longJob);
			}
		);

		// The window opens once the thread runs: a late thread start (a loaded machine) cannot make the test pass by
		// observing nothing.
		SpinUntil(isWaiterStarted);
		std::this_thread::sleep_for(std::chrono::milliseconds(EMPTY_LANE_OBSERVATION_MILLISECONDS));
		const u64 lockCountDuring = jobs::GetJobStats(system).m_BackgroundLockCount;
		isReleased.store(true, std::memory_order_release);
		waiter.join();

		CHECK(lockCountDuring == lockCountBefore);
		CHECK(jobs::IsCounterDone(longJob));
	}
}

#if defined(PRISMLAB_ADDRESS_SANITIZER_BUILD) || defined(PRISMLAB_THREAD_SANITIZER_BUILD)
constexpr bool WAKE_TEST_SANITIZED = true;
#else
constexpr bool WAKE_TEST_SANITIZED = false;
#endif

// The deadline for a job nobody waits for. A sanitizer slows threads by 2x to 15x and a loaded machine deschedules them, so a
// sanitized build gets a longer one.
constexpr u32 WAKE_TEST_TIMEOUT_MILLISECONDS = WAKE_TEST_SANITIZED ? 60000 : 5000;

// The last handshake of the worker sleep: two submitters push a job nobody waits for while the only worker goes to sleep. If
// the wake were lost the job would stay queued with every worker asleep, and nothing here would wake it again.
TEST_CASE("JobsTwoSubmittersAndAGoingToSleepWorkerNeverLoseTheWake")
{
	constexpr u32 ROUND_COUNT = 3000;
	// The pause before a submit, in counter increments: from nothing to well past the worker's idle polling, so the two submits
	// land on every step of the worker's way from polling to sleeping.
	constexpr u32 MAXIMUM_SUBMIT_DELAY_SPINS = 4000;
	// Time for one round's two jobs to run once the wake works (a thread wake takes microseconds); a lost wake never ends it.
	constexpr u32 ROUND_TIMEOUT_MILLISECONDS = WAKE_TEST_TIMEOUT_MILLISECONDS;
	constexpr u32 ASLEEP_ROUND_DIVISOR = 4; // at least this share of the rounds must start with the worker asleep
	constexpr u32 JOBS_PER_ROUND = 2;
	constexpr u32 RANDOM_SEED = 20261221;

	for (jobs::JobWakeType wakeType : WAKE_TYPES)
	{
		CAPTURE(static_cast<int>(wakeType));
		jobs::JobSystem system({ .m_WorkerThreadCount = 1, .m_WakeType = wakeType });
		std::atomic<u32> ranCount{ 0 };
		std::atomic<u32> startedRound{ 0 };
		std::atomic<bool> isStopped{ false };
		std::atomic<u32> delaySink{ 0 };
		std::vector<u32> mainDelays;
		std::vector<u32> helperDelays;
		u32 randomState = RANDOM_SEED;

		for (u32 round = 0; round < ROUND_COUNT; ++round)
		{
			for (std::vector<u32>* delays : { &mainDelays, &helperDelays })
			{
				randomState ^= randomState << 13;
				randomState ^= randomState >> 17;
				randomState ^= randomState << 5;
				delays->push_back(randomState % (MAXIMUM_SUBMIT_DELAY_SPINS + 1));
			}
		}

		const auto spin = [&delaySink](u32 count)
		{
			for (u32 i = 0; i < count; ++i)
			{
				delaySink.fetch_add(1, std::memory_order_relaxed);
			}
		};

		const auto submitJob = [&system, &ranCount](const char* name)
		{
			jobs::Submit
			(
				system,
				name,
				nullptr,
				[&ranCount]() { ranCount.fetch_add(1, std::memory_order_release); }
			);
		};

		// The second submitter is another thread: its jobs go to the foreign queue, the test thread's to the creator's deque.
		std::thread helper
		(
			[&]()
			{
				for (u32 round = 1; round <= ROUND_COUNT; ++round)
				{
					while (startedRound.load(std::memory_order_acquire) < round)
					{
						if (isStopped.load(std::memory_order_acquire))
						{
							return;
						}
					}

					spin(helperDelays[round - 1]);
					submitJob("wake stress helper");
				}
			}
		);

		u32 asleepRoundCount = 0;
		bool isLost = false;

		for (u32 round = 1; round <= ROUND_COUNT && !isLost; ++round)
		{
			// every second round starts with the worker fully asleep, the others while it is on its way there
			if (round % 2 == 0)
			{
				const auto asleepDeadline =
					std::chrono::steady_clock::now() + std::chrono::milliseconds(ROUND_TIMEOUT_MILLISECONDS);

				const auto isWaitingForSleep = [&]()
				{
					const bool isAwake = system.m_SleeperCount.load(std::memory_order_acquire) == 0;
					const bool isBeforeDeadline = std::chrono::steady_clock::now() < asleepDeadline;

					return isAwake && isBeforeDeadline;
				};

				while (isWaitingForSleep())
				{
					std::this_thread::yield();
				}
			}

			if (system.m_SleeperCount.load(std::memory_order_acquire) != 0)
			{
				++asleepRoundCount;
			}

			startedRound.store(round, std::memory_order_release);
			spin(mainDelays[round - 1]);
			submitJob("wake stress main");

			const u32 expectedCount = round * JOBS_PER_ROUND;
			const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(ROUND_TIMEOUT_MILLISECONDS);

			while (ranCount.load(std::memory_order_acquire) < expectedCount)
			{
				if (std::chrono::steady_clock::now() >= deadline)
				{
					isLost = true;
					FAIL_CHECK
					(
						"job not run within "
						<< ROUND_TIMEOUT_MILLISECONDS << " ms; a lost wake or a descheduled thread: round " << round << " of "
						<< ROUND_COUNT << ", " << ranCount.load() << " of " << expectedCount << " jobs ran"
					);

					break;
				}

				std::this_thread::yield();
			}
		}

		isStopped.store(true, std::memory_order_release);
		helper.join();

		// Whether the worker is asleep when a round starts depends on scheduling; the floor only shows the test reaches the
		// case on an ordinary build, so a sanitized build does not ask for it.
		if (!WAKE_TEST_SANITIZED)
		{
			CHECK(asleepRoundCount >= ROUND_COUNT / ASLEEP_ROUND_DIVISOR);
		}
	}
}

// With a wake backstop the idle workers sleep on the condition variable with that timeout: a job nobody waits for runs, also
// when the worker is asleep, and the system shuts down with the worker asleep.
TEST_CASE("JobsWakeBackstopRunsAJobNobodyWaitsFor")
{
	constexpr u32 BACKSTOP_MILLISECONDS = 5;
	constexpr u32 ROUND_COUNT = 200;
	constexpr u32 ROUND_TIMEOUT_MILLISECONDS = WAKE_TEST_TIMEOUT_MILLISECONDS;
	jobs::JobSystem system({ .m_WorkerThreadCount = 1, .m_WakeBackstopMilliseconds = BACKSTOP_MILLISECONDS });
	std::atomic<u32> ranCount{ 0 };

	for (u32 round = 1; round <= ROUND_COUNT; ++round)
	{
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(ROUND_TIMEOUT_MILLISECONDS);

		while (system.m_SleeperCount.load(std::memory_order_acquire) == 0 && std::chrono::steady_clock::now() < deadline)
		{
			std::this_thread::yield();
		}

		jobs::Submit
		(
			system,
			"wake backstop",
			nullptr,
			[&ranCount]() { ranCount.fetch_add(1, std::memory_order_release); }
		);

		while (ranCount.load(std::memory_order_acquire) < round && std::chrono::steady_clock::now() < deadline)
		{
			std::this_thread::yield();
		}

		const u32 ranCountAtDeadline = ranCount.load();
		INFO
		(
			"job not run within " << ROUND_TIMEOUT_MILLISECONDS << " ms; a lost wake or a descheduled thread: round " << round
		);

		REQUIRE(ranCountAtDeadline == round);
	}
}

#if JOBS_ENABLE_VARIANTS
namespace
{
	// Arms the test hook that drops sleep notifications and disarms it when the test ends, also when a check fails.
	struct DroppedNotificationScope
	{
		explicit DroppedNotificationScope(u32 count)
		{
			jobs::DropNextSleepNotifications(count);
		}

		~DroppedNotificationScope()
		{
			jobs::DropNextSleepNotifications(0);
		}

		DroppedNotificationScope(const DroppedNotificationScope&) = delete;
		DroppedNotificationScope& operator=(const DroppedNotificationScope&) = delete;
	};
} // namespace

// The wake backstop exists for a notification that never arrives. The test hook loses every notification that would wake
// the sleeping worker, so the job can only run when the sleep timeout ends: without the timeout the worker would sleep for
// ever and the round would run out of time. The hook count shows the notifications really were lost (a worker that was
// awake when the job came needed none).
TEST_CASE("JobsWakeBackstopRecoversALostNotification")
{
	constexpr u32 BACKSTOP_MILLISECONDS = 5;
	constexpr u32 ROUND_COUNT = 100;
	constexpr u32 DROPPED_ROUND_DIVISOR = 2; // at least this share of the rounds must have lost their notification
	constexpr u32 ROUND_TIMEOUT_MILLISECONDS = WAKE_TEST_TIMEOUT_MILLISECONDS;
	jobs::JobSystem system({ .m_WorkerThreadCount = 1, .m_WakeBackstopMilliseconds = BACKSTOP_MILLISECONDS });
	std::atomic<u32> ranCount{ 0 };
	const DroppedNotificationScope dropAll(ROUND_COUNT);

	for (u32 round = 1; round <= ROUND_COUNT; ++round)
	{
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(ROUND_TIMEOUT_MILLISECONDS);

		while (system.m_SleeperCount.load(std::memory_order_acquire) == 0 && std::chrono::steady_clock::now() < deadline)
		{
			std::this_thread::yield();
		}

		jobs::Submit
		(
			system,
			"lost notification",
			nullptr,
			[&ranCount]() { ranCount.fetch_add(1, std::memory_order_release); }
		);

		while (ranCount.load(std::memory_order_acquire) < round && std::chrono::steady_clock::now() < deadline)
		{
			std::this_thread::yield();
		}

		const u32 ranCountAtDeadline = ranCount.load();
		INFO("job not run within " << ROUND_TIMEOUT_MILLISECONDS << " ms of a lost notification: round " << round);

		REQUIRE(ranCountAtDeadline == round);
	}

	CHECK(jobs::DroppedSleepNotificationCount() >= ROUND_COUNT / DROPPED_ROUND_DIVISOR);
}
#endif

TEST_CASE("JobsBackgroundWorkersStayWithinTheLimit")
{
	struct LimitCase
	{
		u32 m_WorkerCount;
		u32 m_RequestedLimit;
		u32 m_ExpectedLimit;
	};

	const LimitCase limitCases[] =
	{
		{
			.m_WorkerCount = 1,
			.m_RequestedLimit = 0,
			.m_ExpectedLimit = 1,
		},
		{
			.m_WorkerCount = 2,
			.m_RequestedLimit = 0,
			.m_ExpectedLimit = 1,
		},
		{
			.m_WorkerCount = 4,
			.m_RequestedLimit = 0,
			.m_ExpectedLimit = 3,
		},
		{
			.m_WorkerCount = 8,
			.m_RequestedLimit = 0,
			.m_ExpectedLimit = 6,
		},
		{
			.m_WorkerCount = 4,
			.m_RequestedLimit = 2,
			.m_ExpectedLimit = 2,
		},
	};

	constexpr u32 JOB_COUNT = 24;

	for (const LimitCase limitCase : limitCases)
	{
		CAPTURE(limitCase.m_WorkerCount);
		CAPTURE(limitCase.m_RequestedLimit);
		jobs::JobSystem system
		(
			{
				.m_WorkerThreadCount = limitCase.m_WorkerCount,
				.m_BackgroundWorkerLimit = limitCase.m_RequestedLimit,
			}
		);

		struct Running
		{
			std::atomic<u32> m_Count{ 0 };
			std::atomic<u32> m_Peak{ 0 };
		};

		Running running;
		Running* const runningPointer = &running;
		jobs::Counter longJobs;

		for (u32 i = 0; i < JOB_COUNT; ++i)
		{
			jobs::SubmitBackground
			(
				system,
				"long",
				&longJobs,
				[runningPointer]()
				{
					const u32 count = runningPointer->m_Count.fetch_add(1, std::memory_order_relaxed) + 1;
					u32 peak = runningPointer->m_Peak.load(std::memory_order_relaxed);

					while (peak < count &&
						!runningPointer->m_Peak.compare_exchange_weak(peak, count))
					{
					}

					std::this_thread::sleep_for(std::chrono::microseconds(500));
					runningPointer->m_Count.fetch_sub(1, std::memory_order_relaxed);
				}
			);
		}

		// Poll, not Wait: a Wait on this counter would run jobs on this thread, outside the worker limit.
		while (!jobs::IsCounterDone(longJobs))
		{
			std::this_thread::sleep_for(std::chrono::microseconds(50));
		}

		CHECK(running.m_Peak.load() <= limitCase.m_ExpectedLimit);
		CHECK(running.m_Peak.load() >= 1);
		CHECK(jobs::GetJobStats(system).m_BackgroundExecutedCount == JOB_COUNT);
		CHECK(jobs::GetJobStats(system).m_ExecutedCount == JOB_COUNT);
	}
}

// Ordinary work goes first: the worker is freed with one job of each kind queued, the background job queued first.
TEST_CASE("JobsWorkersPreferOrdinaryJobsOverBackgroundJobs")
{
	jobs::JobSystem system({ .m_WorkerThreadCount = 1 });
	BlockedWorker worker;
	worker.Block(system);
	std::atomic<u32> nextRank{ 0 };
	std::atomic<u32> backgroundRank{ 0 };
	std::atomic<u32> ordinaryRank{ 0 };
	jobs::Counter counter;
	jobs::SubmitBackground
	(
		system,
		"background",
		&counter,
		[&nextRank, &backgroundRank]()
		{
			backgroundRank.store(nextRank.fetch_add(1) + 1);
		}
	);

	jobs::Submit
	(
		system,
		"ordinary",
		&counter,
		[&nextRank, &ordinaryRank]()
		{
			ordinaryRank.store(nextRank.fetch_add(1) + 1);
		}
	);

	worker.m_IsReleased.store(true, std::memory_order_release);

	while (!jobs::IsCounterDone(counter)) // poll: this thread must not run either job itself
	{
		std::this_thread::yield();
	}
	jobs::Wait(system, worker.m_Counter);
	CHECK(ordinaryRank.load() == 1u);
	CHECK(backgroundRank.load() == 2u);
}

// A background job waiting for another one, with one slot of the limit: the waiter must take the nested job itself.
TEST_CASE("JobsNestedBackgroundJobsFinishAtALimitOfOne")
{
	for (jobs::JobWaitType waitType : WAIT_TYPES)
	{
		CAPTURE(static_cast<int>(waitType));
		jobs::JobSystem system
		(
			{
				.m_WorkerThreadCount = 2,
				.m_WaitType = waitType,
				.m_BackgroundWorkerLimit = 1,
			}
		);

		std::atomic<bool> wasNestedRun{ false };
		jobs::Counter outer;
		jobs::JobSystem* const systemPointer = &system;
		std::atomic<bool>* const wasNestedRunPointer = &wasNestedRun;
		jobs::SubmitBackground
		(
			system,
			"outer",
			&outer,
			[systemPointer, wasNestedRunPointer]()
			{
				jobs::Counter nested;
				jobs::SubmitBackground
				(
					*systemPointer,
					"nested",
					&nested,
					[wasNestedRunPointer]()
					{
						wasNestedRunPointer->store(true, std::memory_order_release);
					}
				);

				jobs::Wait(*systemPointer, nested);
			}
		);

		jobs::Wait(system, outer);
		CHECK(wasNestedRun.load(std::memory_order_acquire));
	}
}

// A worker asleep must be woken by a background submit; nothing else would ever run the job (this thread only polls).
TEST_CASE("JobsBackgroundSubmitWakesASleepingWorker")
{
	for (jobs::JobWakeType wakeType : WAKE_TYPES)
	{
		CAPTURE(static_cast<int>(wakeType));
		jobs::JobSystem system({ .m_WorkerThreadCount = 2, .m_WakeType = wakeType });

		for (u32 round = 0; round < 10; ++round)
		{
			std::this_thread::sleep_for(std::chrono::milliseconds(SLEEP_PAST_WORKER_IDLE_MILLISECONDS));

			std::atomic<bool> wasRun{ false };
			jobs::Counter counter;
			jobs::SubmitBackground
			(
				system,
				"long",
				&counter,
				[&wasRun]()
				{
					wasRun.store(true, std::memory_order_release);
				}
			);

			while (!jobs::IsCounterDone(counter))
			{
				std::this_thread::yield();
			}

			CHECK(wasRun.load(std::memory_order_acquire));
		}
	}
}

// Where SubmitBackground runs the job on the caller: inline mode, capacity 0, a full lane, inside an IsolationScope.
TEST_CASE("JobsBackgroundJobsOnTheCaller")
{
	const std::thread::id caller = std::this_thread::get_id();
	const auto runsOnCaller = [caller](jobs::JobSystem& system)
	{
		std::thread::id ranOn;
		jobs::Counter counter;
		jobs::SubmitBackground
		(
			system,
			"long",
			&counter,
			[&ranOn]()
			{
				ranOn = std::this_thread::get_id();
			}
		);

		const bool wasDoneAtOnce = jobs::IsCounterDone(counter);
		jobs::Wait(system, counter);

		return wasDoneAtOnce && ranOn == caller;
	};

	{
		jobs::JobSystem inlineSystem(0u);
		CHECK(runsOnCaller(inlineSystem));
	}
	{
		jobs::JobSystem noLane({ .m_WorkerThreadCount = 1, .m_BackgroundQueueCapacity = 0 });
		CHECK(runsOnCaller(noLane));
	}
	{
		jobs::JobSystem regionSystem({ .m_WorkerThreadCount = 1 });
		jobs::IsolationScope isolate(regionSystem);
		CHECK(runsOnCaller(regionSystem));
	}
	{
		jobs::JobSystem fullLane({ .m_WorkerThreadCount = 1, .m_BackgroundQueueCapacity = 1 });
		BlockedWorker worker;
		worker.Block(fullLane);
		std::atomic<bool> wasQueuedRun{ false };
		jobs::Counter queued;
		jobs::SubmitBackground
		(
			fullLane,
			"fills the lane",
			&queued,
			[&wasQueuedRun]()
			{
				wasQueuedRun.store(true, std::memory_order_release);
			}
		);

		CHECK(runsOnCaller(fullLane));
		CHECK_FALSE(wasQueuedRun.load(std::memory_order_acquire));
		worker.Release(fullLane);
		jobs::Wait(fullLane, queued);
		CHECK(wasQueuedRun.load(std::memory_order_acquire));
	}
}

// The profiler's per-name summary sees every job by its Submit name: exact counts, durations at least the time spent.
TEST_CASE("JobsZoneSummaryCountsJobsPerName")
{
	REQUIRE(profile::BeginZoneStatistics(4096));
	ZoneStatisticsGuard statisticsGuard;
	{
		jobs::JobSystem system({ .m_WorkerThreadCount = 4 });
		const auto spinTwentyMicroseconds = []()
		{
			const auto deadline = std::chrono::steady_clock::now() + std::chrono::microseconds(20);

			while (std::chrono::steady_clock::now() < deadline)
			{
			}
		};

		jobs::Counter counter;

		for (u32 i = 0; i < 100; ++i)
		{
			jobs::Submit(system, "alpha", &counter, spinTwentyMicroseconds);
		}

		for (u32 i = 0; i < 40; ++i)
		{
			jobs::Submit(system, "beta", &counter, spinTwentyMicroseconds);
		}

		jobs::Wait(system, counter);
	}
	const u32 capacity = profile::SummarizeZones(nullptr, 0);
	std::vector<profile::ZoneSummary> lines(capacity);
	const u32 nameCount = profile::SummarizeZones(lines.data(), capacity);
	u32 alphaCount = 0;
	u32 betaCount = 0;
	u64 alphaMinimum = 0;

	for (u32 i = 0; i < std::min(nameCount, capacity); ++i)
	{
		if (std::strcmp(lines[i].m_Name, "alpha") == 0)
		{
			alphaCount = lines[i].m_Count;
			alphaMinimum = lines[i].m_MinMicroseconds;
		}

		if (std::strcmp(lines[i].m_Name, "beta") == 0)
		{
			betaCount = lines[i].m_Count;
		}
	}

	CHECK(profile::DroppedZoneCount() == 0);
	const bool ended = profile::EndZoneStatistics();
	statisticsGuard.m_IsActive = false;
	REQUIRE(ended);
	CHECK(alphaCount == 100u);
	CHECK(betaCount == 40u);
	CHECK(alphaMinimum >= 19u); // the clock truncates each end to whole microseconds
}

// ---- Blocking lane (SubmitBlocking) --------------------------------------------------------------------------------
// Blocking jobs run on their own threads: while every blocking thread is stuck, short jobs must still run on the
// workers, and the shared Counter must see both kinds.
TEST_CASE("JobsBlockingJobsDoNotHoldWorkers")
{
	jobs::JobSystem system({ .m_WorkerThreadCount = 2, .m_BlockingThreadCount = 2 });
	std::atomic<bool> isReleased{ false };
	std::atomic<u32> blockingDoneCount{ 0 };
	jobs::Counter blocking;

	for (u32 i = 0; i < 2; ++i)
	{
		jobs::SubmitBlocking
		(
			system,
			"blocking",
			&blocking,
			[&isReleased, &blockingDoneCount]()
			{
				while (!isReleased.load(std::memory_order_acquire))
				{
					std::this_thread::sleep_for(std::chrono::milliseconds(1));
				}

				blockingDoneCount.fetch_add(1, std::memory_order_relaxed);
			}
		);
	}

	std::atomic<u32> shortDoneCount{ 0 };
	jobs::Counter shortJobs;

	for (u32 i = 0; i < 1000; ++i)
	{
		jobs::Submit
		(
			system,
			"short",
			&shortJobs,
			[&shortDoneCount]()
			{
				shortDoneCount.fetch_add(1, std::memory_order_relaxed);
			}
		);
	}

	jobs::Wait(system, shortJobs); // must not depend on the blocked jobs
	CHECK(shortDoneCount.load() == 1000u);
	CHECK_FALSE(jobs::IsCounterDone(blocking));
	isReleased.store(true, std::memory_order_release);
	jobs::Wait(system, blocking);
	CHECK(blockingDoneCount.load() == 2u);
	CHECK(jobs::GetJobStats(system).m_BlockingExecutedCount == 2u);
}

// Inline mode and 0 blocking threads run a blocking job on the caller; a full blocking queue runs it on the caller too.
TEST_CASE("JobsBlockingJobsWithoutThreadsOrRoom")
{
	for (u32 workers : { 0u, 2u })
	{
		jobs::JobSystem system({ .m_WorkerThreadCount = workers, .m_BlockingThreadCount = 0 });
		const std::thread::id caller = std::this_thread::get_id();
		std::thread::id ranOn;
		jobs::Counter counter;
		jobs::SubmitBlocking
		(
			system,
			"here",
			&counter,
			[&ranOn]()
			{
				ranOn = std::this_thread::get_id();
			}
		);

		jobs::Wait(system, counter);
		CHECK(ranOn == caller);
	}

	jobs::JobSystem system
	(
		{
			.m_WorkerThreadCount = 2,
			.m_BlockingThreadCount = 1,
			.m_BlockingQueueCapacity = 2,
		}
	);

	std::atomic<u32> total{ 0 };
	jobs::Counter counter;

	for (u32 i = 0; i < 20; ++i)
	{
		jobs::SubmitBlocking
		(
			system,
			"slow",
			&counter,
			[&total, &system]()
			{
				std::this_thread::sleep_for(std::chrono::microseconds(200));
				// A blocking job may submit normal jobs and wait for them.
				jobs::Counter inner;
				jobs::Submit
				(
					system,
					"inner",
					&inner,
					[&total]()
					{
						total.fetch_add(1, std::memory_order_relaxed);
					}
				);

				jobs::Wait(system, inner);
			}
		);
	}

	jobs::Wait(system, counter);
	CHECK(total.load() == 20u);
}

// While Source/Profile collects zone statistics, every job records a zone named after it, blocking-lane jobs too.
TEST_CASE("JobsRecordAZonePerJob")
{
	REQUIRE(profile::BeginZoneStatistics(1024));
	ZoneStatisticsGuard statisticsGuard;
	{
		jobs::JobSystem system({ .m_WorkerThreadCount = 2 });
		jobs::Counter counter;

		for (u32 i = 0; i < 8; ++i)
		{
			jobs::Submit
			(
				system,
				"ZoneTestJob",
				&counter,
				[]()
				{
				}
			);
		}

		jobs::SubmitBlocking
		(
			system,
			"ZoneTestBlockingJob",
			&counter,
			[]()
			{
			}
		);

		jobs::Wait(system, counter);
	}
	const u32 capacity = profile::SummarizeZones(nullptr, 0);
	std::vector<profile::ZoneSummary> lines(capacity);
	const u32 nameCount = profile::SummarizeZones(lines.data(), capacity);
	const bool ended = profile::EndZoneStatistics();
	statisticsGuard.m_IsActive = false;
	REQUIRE(ended);
	u32 jobCount = 0;
	u32 blockingJobCount = 0;

	for (u32 i = 0; i < std::min(nameCount, capacity); ++i)
	{
		if (std::strcmp(lines[i].m_Name, "ZoneTestJob") == 0)
		{
			jobCount = lines[i].m_Count;
		}

		if (std::strcmp(lines[i].m_Name, "ZoneTestBlockingJob") == 0)
		{
			blockingJobCount = lines[i].m_Count;
		}
	}

	CHECK(jobCount == 8u);
	CHECK(blockingJobCount == 1u);
}

namespace
{
	struct WorkerStartRecord
	{
		std::atomic<u32> m_CallCount{ 0 };
		std::atomic<u32> m_IndexBits{ 0 };
		std::atomic<bool> m_OnCreatorThread{ false };
		std::thread::id m_CreatorThreadId;
	};

	void RecordWorkerStart(void* userData, u32 workerIndex)
	{
		auto* record = static_cast<WorkerStartRecord*>(userData);
		record->m_IndexBits.fetch_or(1u << workerIndex);

		if (std::this_thread::get_id() == record->m_CreatorThreadId)
		{
			record->m_OnCreatorThread = true;
		}

		// Counted last: the test waits on the count and then reads what the other lines wrote.
		record->m_CallCount.fetch_add(1);
	}
} // namespace

TEST_CASE("JobsWorkerStartCallbackRunsOncePerWorkerOnTheWorkerThread")
{
	constexpr u32 WORKER_COUNT = 4;
	WorkerStartRecord record;
	record.m_CreatorThreadId = std::this_thread::get_id();
	{
		const jobs::JobSystemDesc desc =
		{
			.m_WorkerThreadCount = WORKER_COUNT,
			.m_WorkerStartCallback = RecordWorkerStart,
			.m_WorkerStartUserData = &record,
		};

		jobs::JobSystem system(desc);
		// Workers start asynchronously: wait for all hook calls with a deadline instead of a fixed sleep.
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);

		while (record.m_CallCount.load() < WORKER_COUNT &&
			std::chrono::steady_clock::now() < deadline)
		{
			std::this_thread::yield();
		}

		CHECK(record.m_CallCount.load() == WORKER_COUNT);
		CHECK(record.m_IndexBits.load() == 0x1Eu); // workers 1..4
		CHECK_FALSE(record.m_OnCreatorThread.load());
	}
	// Inline mode (0 workers) has no worker threads, so the hook is never called.
	WorkerStartRecord inlineRecord;
	{
		const jobs::JobSystemDesc inlineDesc =
		{
			.m_WorkerThreadCount = 0,
			.m_WorkerStartCallback = RecordWorkerStart,
			.m_WorkerStartUserData = &inlineRecord,
		};

		jobs::JobSystem system(inlineDesc);
	}
	CHECK(inlineRecord.m_CallCount.load() == 0);
}

TEST_CASE("JobsBlockingThreadStartCallbackRunsOncePerBlockingThread")
{
	constexpr u32 WORKER_COUNT = 2;
	constexpr u32 BLOCKING_COUNT = 2;
	WorkerStartRecord record;
	record.m_CreatorThreadId = std::this_thread::get_id();
	{
		const jobs::JobSystemDesc desc =
		{
			.m_WorkerThreadCount = WORKER_COUNT,
			.m_BlockingThreadCount = BLOCKING_COUNT,
			.m_BlockingThreadStartCallback = RecordWorkerStart,
			.m_BlockingThreadStartUserData = &record,
		};

		jobs::JobSystem system(desc);
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);

		while (record.m_CallCount.load() < BLOCKING_COUNT && std::chrono::steady_clock::now() < deadline)
		{
			std::this_thread::yield();
		}
	}

	CHECK(record.m_CallCount.load() == BLOCKING_COUNT);
	CHECK(record.m_IndexBits.load() == 0x18u); // scratch slots 3 and 4, after the creator and the two workers
	CHECK_FALSE(record.m_OnCreatorThread.load());
}

// ---- Edge cases: chunk math near the u32 limit, a full ring, shutdown ----------------------------------------------
namespace
{
	// A test whose bug would hang waits at most this long, then reports a failure instead of hanging the run.
	constexpr std::chrono::seconds EDGE_CASE_WATCHDOG_TIMEOUT{ 5 };
	// Ring size for the full-ring tests: small, so a short batch overflows it.
	constexpr u32 SMALL_QUEUE_CAPACITY = 8;
	// Values of minimumItemsPerJob close to UINT32_MAX, where `count + minimumItemsPerJob - 1` and `begin + minimumItemsPerJob` wrap in 32 bits for most counts.
	// UINT32_MAX is the natural way to ask for "one chunk".
	constexpr u32 HUGE_ITEMS_PER_JOB_VALUES[] = { 0xFFFFFFF0u, UINT32_MAX };
	// The property test below: how many random (count, minimumItemsPerJob) pairs, and at most how many chunks each may have.
	constexpr u32 CHUNK_PROPERTY_ROUND_COUNT = 200;
	constexpr u32 CHUNK_PROPERTY_MAX_CHUNK_COUNT = 64;
	// Counts in the property test lie within this distance below UINT32_MAX.
	constexpr u32 CHUNK_PROPERTY_COUNT_SPREAD = 4096;

	// Spins until `flag` is set; false when the watchdog ran out first.
	bool SpinUntilOrTimeout(const std::atomic<bool>& flag)
	{
		const auto deadline = std::chrono::steady_clock::now() + EDGE_CASE_WATCHDOG_TIMEOUT;

		while (!flag.load(std::memory_order_acquire))
		{
			if (std::chrono::steady_clock::now() > deadline)
			{
				return false;
			}

			std::this_thread::yield();
		}

		return true;
	}

	// xorshift64: a fixed seed gives the same pairs on every run, so a failure can be replayed.
	u64 NextTestRandom(u64& state)
	{
		state ^= state << 13;
		state ^= state >> 7;
		state ^= state << 17;

		return state;
	}

	// Counts failed asserts instead of aborting, so a test can check that a contract break is reported.
	std::atomic<u32> g_ReportedAssertCount{ 0 };

	void CountAssert(const char* expression, const char* message, const char* file, int line)
	{
		MARK_UNUSED(expression);
		MARK_UNUSED(message);
		MARK_UNUSED(file);
		MARK_UNUSED(line);
		g_ReportedAssertCount.fetch_add(1, std::memory_order_relaxed);
	}
} // namespace

// A minimumItemsPerJob larger than the count is one chunk. With minimumItemsPerJob near UINT32_MAX,
// `count + minimumItemsPerJob - 1` must not wrap to a small number and make the chunk count 0: every item still runs.
TEST_CASE("JobsParallelForWithAHugeMinimumItemsPerJobVisitsEveryItemOnce")
{
	constexpr u32 MAX_ITEM_COUNT = 100;

	for (u32 workers : WORKER_COUNTS)
	{
		for (jobs::ParallelForType parallelForType : PARALLEL_FOR_TYPES)
		{
			jobs::JobSystem system
			(
				{
					.m_WorkerThreadCount = workers,
					.m_ParallelForType = parallelForType,
				}
			);

			for (u32 minimumItemsPerJob : HUGE_ITEMS_PER_JOB_VALUES)
			{
				for (u32 itemCount : { 10u, MAX_ITEM_COUNT })
				{
					CAPTURE(minimumItemsPerJob);
					CAPTURE(itemCount);
					std::atomic<u32> visitCounts[MAX_ITEM_COUNT] = {};
					jobs::ParallelFor
					(
						system,
						"huge minimumItemsPerJob",
						itemCount,
						minimumItemsPerJob,
						[&visitCounts](u32 begin, u32 end, u32 chunk)
						{
							MARK_UNUSED(chunk);

							for (u32 i = begin; i < end && i < MAX_ITEM_COUNT; ++i)
							{
								visitCounts[i].fetch_add(1, std::memory_order_relaxed);
							}
						}
					);

					for (u32 i = 0; i < MAX_ITEM_COUNT; ++i)
					{
						CHECK(visitCounts[i].load() == (i < itemCount ? 1u : 0u));
					}
				}
			}
		}
	}
}

// Random counts and minimumItemsPerJob values near UINT32_MAX: the chunks never wrap (begin < end <= count), there are ceil(count / minimumItemsPerJob)
// of them, and their sizes add up to the count. The body only adds sizes, so billions of items cost nothing.
TEST_CASE("JobsParallelForChunksAddUpToTheCountNearTheU32Limit")
{
	u64 randomState = 0x9E3779B97F4A7C15ull;

	for (jobs::ParallelForType parallelForType : PARALLEL_FOR_TYPES)
	{
		jobs::JobSystem system({ .m_WorkerThreadCount = 4, .m_ParallelForType = parallelForType });

		for (u32 round = 0; round < CHUNK_PROPERTY_ROUND_COUNT; ++round)
		{
			const u32 count = UINT32_MAX - static_cast<u32>(NextTestRandom(randomState) % CHUNK_PROPERTY_COUNT_SPREAD);

			// Any minimumItemsPerJob from count / 64 (64 chunks) up to UINT32_MAX (one chunk).
			const u64 smallestItemsPerJob = count / CHUNK_PROPERTY_MAX_CHUNK_COUNT;
			const u32 minimumItemsPerJob = static_cast<u32>
			(
				smallestItemsPerJob +
					NextTestRandom(randomState) % (u64{ UINT32_MAX } - smallestItemsPerJob + 1)
			);

			const u64 expectedChunkCount = (u64{ count } + minimumItemsPerJob - 1) / minimumItemsPerJob;
			std::atomic<u64> itemTotal{ 0 };
			std::atomic<u64> chunkTotal{ 0 };
			std::atomic<u32> badRangeCount{ 0 };
			jobs::ParallelFor
			(
				system,
				"near the limit",
				count,
				minimumItemsPerJob,
				[&itemTotal, &chunkTotal, &badRangeCount, count](u32 begin, u32 end, u32 chunk)
				{
					MARK_UNUSED(chunk);

					if (begin >= end || end > count)
					{
						badRangeCount.fetch_add(1, std::memory_order_relaxed);

						return;
					}

					itemTotal.fetch_add(end - begin, std::memory_order_relaxed);
					chunkTotal.fetch_add(1, std::memory_order_relaxed);
				}
			);

			CAPTURE(count);
			CAPTURE(minimumItemsPerJob);
			CHECK(badRangeCount.load() == 0u);
			CHECK(itemTotal.load() == count);
			CHECK(chunkTotal.load() == expectedChunkCount);
		}
	}
}

// A job may wait for a job queued after it: here job SMALL_QUEUE_CAPACITY (the first that does not fit the ring) waits
// for the next one. The worker is held by a gate, so the ring stays full. Running that job on the submitter before the
// rest is queued would make it wait for a job that can never be queued; the watchdog turns that hang into a failure.
TEST_CASE("JobsFullRingQueuesEveryJobBeforeRunningAny")
{
	for (jobs::JobQueueType queueType : QUEUE_TYPES)
	{
		if (IsSharedRingQueue(queueType))
		{
			continue; // a ring shared by all threads has no per-thread deque to fill
		}

		for (bool useBatch : { true, false })
		{
			CAPTURE(static_cast<u32>(queueType));
			CAPTURE(useBatch);
			jobs::JobSystem system
			(
				{
					.m_WorkerThreadCount = 1,
					.m_QueueCapacity = SMALL_QUEUE_CAPACITY,
					.m_QueueType = queueType,
				}
			);

			std::atomic<bool> isGateRunning{ false };
			std::atomic<bool> isGateReleased{ false };
			jobs::Counter gate;
			jobs::Submit
			(
				system,
				"gate",
				&gate,
				[&isGateRunning, &isGateReleased]()
				{
					isGateRunning.store(true, std::memory_order_release);
					SpinUntil(isGateReleased);
				}
			);

			// the worker took the gate: the creator's ring is empty and nobody drains it
			SpinUntil(isGateRunning);

			std::atomic<bool> hasLaterJobRun{ false };
			std::atomic<bool> didWaitTimeOut{ false };
			std::atomic<u32> fillerRunCount{ 0 };
			jobs::Counter counter;
			const auto filler = [&fillerRunCount]()
			{
				fillerRunCount.fetch_add(1, std::memory_order_relaxed);
			};

			const auto waitsForNextJob = [&hasLaterJobRun, &didWaitTimeOut]()
			{
				if (!SpinUntilOrTimeout(hasLaterJobRun))
				{
					didWaitTimeOut.store(true, std::memory_order_relaxed);
				}
			};

			const auto nextJob = [&hasLaterJobRun]()
			{
				hasLaterJobRun.store(true, std::memory_order_release);
			};

			if (useBatch)
			{
				std::vector<jobs::Job> jobList;

				for (u32 i = 0; i < SMALL_QUEUE_CAPACITY; ++i)
				{
					jobList.push_back(jobs::MakeJob("filler", &counter, filler));
				}

				jobList.push_back(jobs::MakeJob("waits for the next job", &counter, waitsForNextJob));

				jobList.push_back(jobs::MakeJob("next job", &counter, nextJob));
				jobs::SubmitBatch(system, jobList.data(), static_cast<u32>(jobList.size()));
			}
			else
			{
				for (u32 i = 0; i < SMALL_QUEUE_CAPACITY; ++i)
				{
					jobs::Submit(system, "filler", &counter, filler);
				}

				jobs::Submit(system, "waits for the next job", &counter, waitsForNextJob);
				jobs::Submit(system, "next job", &counter, nextJob);
			}

			isGateReleased.store(true, std::memory_order_release);
			jobs::Wait(system, counter);
			jobs::Wait(system, gate);
			CHECK_FALSE(didWaitTimeOut.load());
			CHECK(fillerRunCount.load() == SMALL_QUEUE_CAPACITY);
			CHECK(jobs::GetJobStats(system).m_OverflowQueuedCount > 0); // the ring really was full
		}
	}
}

// Destroying the system while a running job is about to call SubmitBlocking. The destructor has to stop and join the
// workers before it frees the blocking lane, or the job reads freed memory (meaningful under AddressSanitizer; the MSVC
// debug heap usually crashes on it). Submitting during destruction breaks the contract and asserts; it must still be
// safe: the late job runs and its counter reaches zero.
TEST_CASE("JobsDestroyWhileAJobSubmitsBlockingWork")
{
	const core::AssertHandler previousHandler = core::SetAssertHandler(CountAssert);
	g_ReportedAssertCount.store(0);
	std::atomic<bool> isJobRunning{ false };
	std::atomic<bool> hasLateJobRun{ false };
	std::atomic<bool> hasSubmitReturned{ false };
	jobs::Counter lateCounter; // outlives the system, as the counter rules require
	{
		jobs::JobSystem system({ .m_WorkerThreadCount = 1, .m_BlockingThreadCount = 1 });
		jobs::JobSystem* systemPointer = &system;
		jobs::Submit
		(
			system,
			"submits late",
			nullptr,
			[systemPointer, &isJobRunning, &hasLateJobRun, &hasSubmitReturned, &lateCounter]()
			{
				isJobRunning.store(true, std::memory_order_release);
				// the destructor has started once it has raised the quit flag: submit only then
				MARK_UNUSED(SpinUntilOrTimeout(systemPointer->m_ShouldQuit));
				jobs::SubmitBlocking
				(
					*systemPointer,
					"late",
					&lateCounter,
					[&hasLateJobRun]()
					{
						hasLateJobRun.store(true, std::memory_order_release);
					}
				);

				hasSubmitReturned.store(true, std::memory_order_release);
			}
		);

		SpinUntil(isJobRunning);
	} // the destructor runs while the job waits for it
	core::SetAssertHandler(previousHandler);
	CHECK(hasSubmitReturned.load());
	CHECK(hasLateJobRun.load());
	CHECK(jobs::IsCounterDone(lateCounter));
#if CORE_ASSERTS_ENABLED
	CHECK(g_ReportedAssertCount.load() == 1u); // the late submit is reported
#endif
}

// The narrow window of the case above, held open: the blocking lane has been told to stop while a submit still saw the
// system as running. The job must run on the caller; pushed into the lane it would never run, and a Wait on it from a
// blocking job would keep DestroyJobSystem from joining that thread.
TEST_CASE("JobsSubmitBlockingIntoAStoppingLaneRunsOnTheCaller")
{
	const core::AssertHandler previousHandler = core::SetAssertHandler(CountAssert);
	g_ReportedAssertCount.store(0);
	{
		jobs::JobSystem system({ .m_WorkerThreadCount = 1, .m_BlockingThreadCount = 1 });
		{
			const core::MutexLock lock(system.m_BlockingLane->m_Mutex);
			system.m_BlockingLane->m_ShouldQuit = true;
		}
		std::thread::id ranOn;
		jobs::Counter counter;
		jobs::SubmitBlocking
		(
			system,
			"late",
			&counter,
			[&ranOn]()
			{
				ranOn = std::this_thread::get_id();
			}
		);

		CHECK(jobs::IsCounterDone(counter));
		CHECK(ranOn == std::this_thread::get_id());
		{
			const core::MutexLock lock(system.m_BlockingLane->m_Mutex);
			CHECK(system.m_BlockingLane->m_QueuedCount == 0);
		}
	}
	core::SetAssertHandler(previousHandler);
#if CORE_ASSERTS_ENABLED
	CHECK(g_ReportedAssertCount.load() == 1u);
#endif
}

// A counter's pending job count must stay below COUNTER_RESUMING_BIT (2^29 - 1 max) so it never collides with the
// waiter and resuming flag bits. Submitting a job when the count is already at that limit asserts in checked builds.
TEST_CASE("JobsCounterBitRangeIsAsserted")
{
	const core::AssertHandler previousHandler = core::SetAssertHandler(CountAssert);
	g_ReportedAssertCount.store(0);
	{
		jobs::JobSystem system({ .m_WorkerThreadCount = 1 });
		jobs::Counter counter;
		counter.m_PendingCount.store(jobs::COUNTER_RESUMING_BIT - 1, std::memory_order_relaxed);
		std::atomic<bool> hasJobRun{ false };
		jobs::Submit
		(
			system,
			"overflow counter",
			&counter,
			[&hasJobRun]()
			{
				hasJobRun.store(true, std::memory_order_release);
			}
		);

		SpinUntil(hasJobRun);
		const auto deadline = std::chrono::steady_clock::now() + EDGE_CASE_WATCHDOG_TIMEOUT;

		for (;;)
		{
			const bool isCounterRestored =
				counter.m_PendingCount.load(std::memory_order_acquire) == jobs::COUNTER_RESUMING_BIT - 1;

			if (isCounterRestored)
			{
				break;
			}

			if (std::chrono::steady_clock::now() >= deadline)
			{
				break;
			}

			std::this_thread::yield();
		}

		CHECK(counter.m_PendingCount.load(std::memory_order_acquire) == jobs::COUNTER_RESUMING_BIT - 1);
	}
	core::SetAssertHandler(previousHandler);
#if CORE_ASSERTS_ENABLED
	CHECK(g_ReportedAssertCount.load() == 1u);
#endif
}

// ---- Scratch slots (core::ScratchArenas indexed by CurrentScratchSlot) ----------------------------------------------
namespace
{
	// Address space reserved per scratch arena in these tests; pages are committed only when used.
	constexpr u64 TEST_SCRATCH_RESERVE = 1ull << 20;
	constexpr u32 SCRATCH_TEST_WORKER_COUNT = 2;
	constexpr u32 SCRATCH_TEST_BLOCKING_COUNT = 2;
#if JOBS_ENABLE_VARIANTS && JOBS_HAS_FIBERS
	// How long the fiber test's blocking job waits for the waiting job to park (the run that must park ends as soon as it does),
	// and how long it watches for a park that must not happen.
	constexpr u32 PARKED_WAIT_DEADLINE_MILLISECONDS = 10000;
	constexpr u32 PARKED_ABSENCE_WINDOW_MILLISECONDS = 20;
#endif

	// Holds every caller until `count` threads have arrived, so each job of a group runs on a thread of its own.
	// False when the watchdog ran out first.
	bool ArriveAndWaitForAll(std::atomic<u32>& arrivedCount, u32 count)
	{
		arrivedCount.fetch_add(1, std::memory_order_acq_rel);
		const auto deadline = std::chrono::steady_clock::now() + EDGE_CASE_WATCHDOG_TIMEOUT;

		while (arrivedCount.load(std::memory_order_acquire) < count)
		{
			if (std::chrono::steady_clock::now() > deadline)
			{
				return false;
			}

			std::this_thread::yield();
		}

		return true;
	}

	core::MemoryContext MakeScratchMemory(core::ScratchArenas& scratch)
	{
		return core::MemoryContext
		{
			.m_Mode = core::AllocatorMode::PASSED,
			.m_Persistent = core::HeapAllocator(),
			.m_Frames = nullptr,
			.m_Scratch = &scratch,
		};
	}
} // namespace

// CurrentThreadIndex is 0 for the main thread and for every blocking or foreign thread, so it cannot index scratch
// arenas without sharing one. CurrentScratchSlot gives the creator 0, the
// workers 1..N and the blocking threads N + 1 .. N + B; any other thread gets NO_SCRATCH_SLOT and the heap.
TEST_CASE("JobsScratchSlotsGiveEveryThreadItsOwnArena")
{
	jobs::JobSystem system
	(
		{
			.m_WorkerThreadCount = SCRATCH_TEST_WORKER_COUNT,
			.m_BlockingThreadCount = SCRATCH_TEST_BLOCKING_COUNT,
		}
	);

	jobs::JobSystem* systemPointer = &system;
	CHECK(jobs::ScratchSlotCount(system) == 1 + SCRATCH_TEST_WORKER_COUNT + SCRATCH_TEST_BLOCKING_COUNT);

	CHECK(jobs::CurrentScratchSlot(system) == 0);

	// What the blocking jobs record; one pointer to it keeps each job within the 40-byte payload.
	struct BlockingRecord
	{
		jobs::JobSystem* m_System = nullptr;
		std::atomic<u32> m_Slots[SCRATCH_TEST_BLOCKING_COUNT] = {};
		std::atomic<u32> m_ThreadIndices[SCRATCH_TEST_BLOCKING_COUNT] = {};
		std::atomic<u32> m_ArrivedCount{ 0 };
		std::atomic<bool> m_DidAllArrive{ true };
	} record;

	record.m_System = &system;
	jobs::Counter blocking;

	for (u32 i = 0; i < SCRATCH_TEST_BLOCKING_COUNT; ++i)
	{
		jobs::SubmitBlocking
		(
			system,
			"scratch slot",
			&blocking,
			[&record, i]()
			{
				record.m_Slots[i].store(jobs::CurrentScratchSlot(*record.m_System));
				record.m_ThreadIndices[i].store(jobs::CurrentThreadIndex(*record.m_System));

				if (!ArriveAndWaitForAll(record.m_ArrivedCount, SCRATCH_TEST_BLOCKING_COUNT))
				{
					record.m_DidAllArrive.store(false);
				}
			}
		);
	}

	jobs::Wait(system, blocking);
	REQUIRE(record.m_DidAllArrive.load());
	const u32 firstBlockingSlot = 1 + SCRATCH_TEST_WORKER_COUNT;

	for (u32 i = 0; i < SCRATCH_TEST_BLOCKING_COUNT; ++i)
	{
		// CurrentThreadIndex: the same as the main thread's
		CHECK(record.m_ThreadIndices[i].load() == 0u);

		CHECK(record.m_Slots[i].load() >= firstBlockingSlot);
		CHECK(record.m_Slots[i].load() < jobs::ScratchSlotCount(system));
	}

	CHECK(record.m_Slots[0].load() != record.m_Slots[1].load());

	// Workers keep their thread index as their slot.
	std::atomic<u32> workerSlotMismatchCount{ 0 };
	jobs::ParallelFor
	(
		system,
		"worker slots",
		64,
		1,
		[systemPointer, &workerSlotMismatchCount](u32 begin, u32 end, u32 chunk)
		{
			MARK_UNUSED(begin);
			MARK_UNUSED(end);
			MARK_UNUSED(chunk);

			if (jobs::CurrentScratchSlot(*systemPointer) != jobs::CurrentThreadIndex(*systemPointer))
			{
				workerSlotMismatchCount.fetch_add(1, std::memory_order_relaxed);
			}
		}
	);

	CHECK(workerSlotMismatchCount.load() == 0u);

	u32 foreignSlot = 0;
	std::thread
	(
		[systemPointer, &foreignSlot]()
		{
			foreignSlot = jobs::CurrentScratchSlot(*systemPointer);
		}
	).join();

	CHECK(foreignSlot == core::NO_SCRATCH_SLOT);

	// A thread without a slot gets the persistent heap, not somebody else's arena.
	core::ScratchArenas scratch;
	REQUIRE(core::CreateScratchArenas(scratch, core::HeapAllocator(), jobs::ScratchSlotCount(system), TEST_SCRATCH_RESERVE));

	const core::MemoryContext memory = MakeScratchMemory(scratch);
	{
		core::ScratchScope scope(memory, core::NO_SCRATCH_SLOT);
		CHECK(scope.m_Arena == nullptr);
		void* memoryBlock = core::Allocate(scope.m_Allocator, 64);
		CHECK(memoryBlock != nullptr);
		core::Free(scope.m_Allocator, memoryBlock, 64);
	}
	core::DestroyScratchArenas(scratch);

	jobs::JobSystem inlineSystem(0u);
	CHECK(jobs::ScratchSlotCount(inlineSystem) == 1u); // inline mode starts no blocking threads
}

#if CORE_ASSERTS_ENABLED
// Two threads with a scope open on one slot at the same time is reported; one after the other, or on their own slots,
// is fine.
TEST_CASE("JobsScratchSlotSharedByTwoThreadsAsserts")
{
	core::ScratchArenas scratch;
	REQUIRE(core::CreateScratchArenas(scratch, core::HeapAllocator(), 2, TEST_SCRATCH_RESERVE));
	const core::MemoryContext memory = MakeScratchMemory(scratch);
	const core::AssertHandler previousHandler = core::SetAssertHandler(CountAssert);
	g_ReportedAssertCount.store(0);
	{
		core::ScratchScope mainScope(memory, 0);
		{
			core::ScratchScope nestedScope(memory, 0); // the same thread may nest
		}
		std::thread
		(
			[&memory]()
			{
				core::ScratchScope otherThreadScope(memory, 0); // slot 0 is held by the main thread
			}
		).join();

		CHECK(g_ReportedAssertCount.load() == 1u);
		std::thread
		(
			[&memory]()
			{
				core::ScratchScope ownSlotScope(memory, 1);
			}
		).join();

		CHECK(g_ReportedAssertCount.load() == 1u);
	}
	std::thread
	(
		[&memory]()
		{
			// released when the main thread's scopes ended
			core::ScratchScope laterScope(memory, 0);
		}
	).join();

	core::SetAssertHandler(previousHandler);
	CHECK(g_ReportedAssertCount.load() == 1u);
	core::DestroyScratchArenas(scratch);
}
#endif

#if JOBS_ENABLE_VARIANTS && JOBS_HAS_FIBERS
// A scratch scope rewinds like a stack, but parked fibers resume in any order, so a job with a scope open must not
// park: its wait helps on its own stack in every build, and asserts where asserts are on. The job here waits on a
// blocking job, which is never on its own deque, so the wait really parks when no scope is open.
TEST_CASE("JobsFiberWaitWithAnOpenScratchScopeDoesNotPark")
{
	jobs::JobSystem system
	(
		{
			.m_WorkerThreadCount = 1,
			.m_WaitType = jobs::JobWaitType::SUSPEND_FIBER,
			.m_BlockingThreadCount = 1,
		}
	);

	jobs::JobSystem* systemPointer = &system;
	core::ScratchArenas scratch;
	REQUIRE(core::CreateScratchArenas(scratch, core::HeapAllocator(), jobs::ScratchSlotCount(system), TEST_SCRATCH_RESERVE));

	const core::MemoryContext memory = MakeScratchMemory(scratch);
	const core::AssertHandler previousHandler = core::SetAssertHandler(CountAssert);
	g_ReportedAssertCount.store(0);

	for (bool isScopeOpen : { false, true })
	{
		jobs::Counter outer;
		std::atomic<bool> hasParked{ false };
		jobs::Submit
		(
			system,
			"parks",
			&outer,
			[systemPointer, &memory, &hasParked, isScopeOpen]()
			{
				std::optional<core::ScratchScope> scope;

				if (isScopeOpen)
				{
					scope.emplace(memory, jobs::CurrentScratchSlot(*systemPointer));
				}

				jobs::Counter slow;
				jobs::SubmitBlocking
				(
					*systemPointer,
					"slow",
					&slow,
					[&slow, &hasParked, isScopeOpen]()
					{
						const auto deadline =
							std::chrono::steady_clock::now() +
							std::chrono::milliseconds
							(
								isScopeOpen ? PARKED_ABSENCE_WINDOW_MILLISECONDS : PARKED_WAIT_DEADLINE_MILLISECONDS
							);

						while (slow.m_SuspendedWaiter.load() == nullptr && std::chrono::steady_clock::now() < deadline)
						{
							std::this_thread::yield();
						}

						hasParked.store(slow.m_SuspendedWaiter.load() != nullptr);
					}
				);

				jobs::Wait(*systemPointer, slow);
			}
		);

		jobs::Wait(system, outer);
		CHECK(hasParked.load() == !isScopeOpen);
		CHECK(g_ReportedAssertCount.load() == (isScopeOpen && CORE_ASSERTS_ENABLED ? 1u : 0u));
	}

	core::SetAssertHandler(previousHandler);
	core::DestroyScratchArenas(scratch);
}
#endif

// The job system is a public record: its queue rows can be read the way Jobs.natvis and GDB/JobsPrinters.py read
// them. The one worker is held in a job, so the jobs submitted next stay in the creating thread's deque (queue 0): its
// live range [m_Top, m_Bottom) holds them, oldest first, and each JobSlot's words read back as the submitted Job.
TEST_CASE("JobsQueueRowsShowQueuedJobs")
{
	constexpr u32 QUEUED_JOB_COUNT = 5;
	// The queue type is named: the process default may be another one (PRISMLAB_JOB_POLICY=queue=spin).
	jobs::JobSystem system
	(
		{
			.m_WorkerThreadCount = 1,
			.m_QueueType = jobs::JobQueueType::CHASE_LEV_DEQUE,
			.m_BlockingThreadCount = 0,
		}
	);

	REQUIRE(system.m_Queues != nullptr);
	std::atomic<bool> isHolderRunning{ false };
	std::atomic<bool> shouldRelease{ false };
	jobs::Counter holder;
	jobs::Submit
	(
		system,
		"holder",
		&holder,
		[&isHolderRunning, &shouldRelease]()
		{
			isHolderRunning.store(true);

			while (!shouldRelease.load())
			{
				std::this_thread::yield();
			}
		}
	);

	// The worker steals the holder; until it does, queue 0 still holds it.
	while (!isHolderRunning.load())
	{
		std::this_thread::yield();
	}

	std::atomic<u32> ranCount{ 0 };
	jobs::Counter queued;

	for (u32 i = 0; i < QUEUED_JOB_COUNT; ++i)
	{
		jobs::Submit
		(
			system,
			"queued",
			&queued,
			[&ranCount]()
			{
				ranCount.fetch_add(1);
			}
		);
	}

	const jobs::JobQueue& creatorQueue = system.m_Queues[0];
	const i64 top = creatorQueue.m_Top.load();
	const i64 bottom = creatorQueue.m_Bottom.load();
	CHECK(bottom - top == QUEUED_JOB_COUNT);

	for (i64 index = top; index < bottom; ++index)
	{
		jobs::Job job;
		const jobs::JobSlot& slot = creatorQueue.m_Slots[static_cast<u64>(index) & creatorQueue.m_IndexMask];

		for (u32 word = 0; word < jobs::JOB_WORD_COUNT; ++word)
		{
			const u64 value = slot.m_Words[word].load();
			std::memcpy(reinterpret_cast<u8*>(&job) + word * sizeof(u64), &value, sizeof(u64));
		}

		CHECK(std::strcmp(job.m_Name, "queued") == 0);
		CHECK(job.m_Counter == &queued);
	}

	shouldRelease.store(true);
	jobs::Wait(system, queued);
	jobs::Wait(system, holder);
	CHECK(ranCount.load() == QUEUED_JOB_COUNT);
	CHECK(creatorQueue.m_Bottom.load() - creatorQueue.m_Top.load() == 0);
}

// ---- Method selection: policy text and the process default ---------------------------------------------------------------
namespace
{
	std::string PolicyText(const jobs::JobPolicy& policy)
	{
		char buffer[jobs::JOB_POLICY_TEXT_CAPACITY];

		return jobs::DescribeJobPolicy(policy, buffer, sizeof(buffer));
	}
} // namespace

TEST_CASE("JobsPolicyDefaultsAreTheMeasuredBest")
{
	const jobs::JobPolicy policy;
	CHECK(PolicyText(policy) == "queue=chase_lev,wake=futex,pfor=lazy,wait=help,blocking=2,background=1024");
	// the wake backstop is off by default and named in the text only when it is on
	CHECK(policy.m_WakeBackstopMilliseconds == 0);
	jobs::JobPolicy withBackstop = policy;
	REQUIRE(jobs::ParseJobPolicy("backstop=5", policy, withBackstop));
	CHECK(withBackstop.m_WakeBackstopMilliseconds == 5);
	CHECK(PolicyText(withBackstop) == "queue=chase_lev,wake=futex,pfor=lazy,wait=help,blocking=2,background=1024,backstop=5");
	jobs::JobPolicy untouchedByBackstop = policy;
	CHECK_FALSE(jobs::ParseJobPolicy("backstop=1001", untouchedByBackstop, untouchedByBackstop));
	CHECK_FALSE(jobs::ParseJobPolicy("backstop=-1", untouchedByBackstop, untouchedByBackstop));
	CHECK(untouchedByBackstop.m_WakeBackstopMilliseconds == 0);
	CHECK(jobs::ParseJobPolicy("backstop=1000", untouchedByBackstop, untouchedByBackstop));

	// A desc that names nothing takes the process default, which is the record above unless PRISMLAB_JOB_POLICY changed it.
	const jobs::JobSystemDesc desc;
	const jobs::JobPolicy& processDefault = jobs::DefaultJobPolicy();
	CHECK(desc.m_QueueType == processDefault.m_QueueType);
	CHECK(desc.m_WakeType == processDefault.m_WakeType);
	CHECK(desc.m_ParallelForType == processDefault.m_ParallelForType);
	CHECK(desc.m_WaitType == processDefault.m_WaitType);
	CHECK(desc.m_BlockingThreadCount == processDefault.m_BlockingThreadCount);
	CHECK(desc.m_BackgroundQueueCapacity == processDefault.m_BackgroundQueueCapacity);
}

TEST_CASE("JobSystemLowersLaneSizesFromAHandBuiltDesc")
{
	// Lane sizes this large must be lowered: the allocation of the size as written (64 GB) fails and the system aborts.
	jobs::JobSystem system(jobs::JobSystemDesc
	{
		.m_WorkerThreadCount = 2,
		.m_BlockingThreadCount = 1000000,
		.m_BlockingQueueCapacity = 0xffffffffu,
		.m_BackgroundQueueCapacity = 0xffffffffu,
	});

	jobs::Counter counter;
	std::atomic<int> ran{ 0 };
	jobs::SubmitBackground
	(
		system,
		"lowered lane",
		&counter,
		[&ran]
		{
			ran.fetch_add(1);
		}
	);

	jobs::Wait(system, counter);
	CHECK(ran.load() == 1);
}

namespace
{
	// An allocator that counts what a job system takes and gives back; atomics, because workers allocate too.
	struct AllocationCounts
	{
		std::atomic<u64> m_AllocationCount{ 0 };
		std::atomic<u64> m_OutstandingBytes{ 0 };
	};

	void* AllocateCounted(void* context, u64 size, u64 alignment)
	{
		AllocationCounts& counts = *static_cast<AllocationCounts*>(context);
		counts.m_AllocationCount.fetch_add(1);
		counts.m_OutstandingBytes.fetch_add(size);

		return core::Allocate(core::HeapAllocator(), size, alignment);
	}

	bool ResizeCounted(void*, void*, u64, u64, u64)
	{
		return false;
	}

	void FreeCounted(void* context, void* memory, u64 size, u64 alignment)
	{
		static_cast<AllocationCounts*>(context)->m_OutstandingBytes.fetch_sub(size);
		core::Free(core::HeapAllocator(), memory, size, alignment);
	}

	constexpr core::AllocatorFunctions COUNTING_ALLOCATOR_FUNCTIONS =
	{
		.m_Allocate = AllocateCounted,
		.m_Resize = ResizeCounted,
		.m_Free = FreeCounted,
	};
} // namespace

TEST_CASE("JobSystemTakesItsMemoryFromTheDescAllocator")
{
	const jobs::JobSystemDesc defaultDesc;
	CHECK(defaultDesc.m_Allocator.m_Context == core::HeapAllocator().m_Context);
	CHECK(defaultDesc.m_Allocator.m_Functions == core::HeapAllocator().m_Functions);

	// More jobs than the queues of 8 hold, so the overflow list allocates too.
	constexpr u32 JOB_COUNT = 64;
	AllocationCounts counts;

	for (jobs::JobSystemDesc desc : MakeAllVariantDescs(2, 8))
	{
		desc.m_BlockingThreadCount = 1;
		desc.m_BackgroundQueueCapacity = 8;
		desc.m_Allocator = core::Allocator{ .m_Context = &counts, .m_Functions = &COUNTING_ALLOCATOR_FUNCTIONS };

		const u64 countBefore = counts.m_AllocationCount.load();
		{
			jobs::JobSystem system(desc);
			std::atomic<u32> ran{ 0 };
			jobs::Counter counter;
			const auto count = [&ran]
			{
				ran.fetch_add(1);
			};

			for (u32 i = 0; i < JOB_COUNT; ++i)
			{
				jobs::Submit(system, "counted", &counter, count);
			}

			jobs::SubmitBlocking(system, "counted blocking", &counter, count);
			jobs::SubmitBackground(system, "counted background", &counter, count);
			jobs::Wait(system, counter);
			CHECK(ran.load() == JOB_COUNT + 2);

			// Jobs that wait inside jobs create fibers under SUSPEND_FIBER; the shared ring cannot run them.
			if (!IsSharedRingQueue(desc.m_QueueType))
			{
				CHECK(Fibonacci(system, 10) == 55);
			}
		}
		CHECK(counts.m_AllocationCount.load() > countBefore);
		CHECK(counts.m_OutstandingBytes.load() == 0);
	}
}

// The creator's fiber record is the one row a thread other than the creator cannot release by converting back.
TEST_CASE("JobSystemDestroyedOffItsCreatorThreadGivesEveryByteBack")
{
	AllocationCounts counts;
	jobs::JobSystemDesc desc;
	desc.m_WorkerThreadCount = 1;
	desc.m_WaitType = jobs::JobWaitType::SUSPEND_FIBER;
	desc.m_Allocator = core::Allocator{ .m_Context = &counts, .m_Functions = &COUNTING_ALLOCATOR_FUNCTIONS };

	std::unique_ptr<jobs::JobSystem> system;
	std::thread creator
	(
		[&system, &desc]
		{
			system = std::make_unique<jobs::JobSystem>(desc);
		}
	);

	creator.join();
	CHECK(counts.m_OutstandingBytes.load() > 0);
	system.reset();
	CHECK(counts.m_OutstandingBytes.load() == 0);
}

// The same with the creating thread still running: it keeps its record of the destroyed system (the thread-local slot,
// and on Windows its fiber), and the next system it makes must work as on a new thread.
TEST_CASE("JobSystemDestroyedWhileItsCreatorThreadRuns")
{
	constexpr u32 JOB_COUNT = 64;
	AllocationCounts counts;

	for (jobs::JobSystemDesc desc : MakeAllVariantDescs(2, 8))
	{
		desc.m_Allocator = core::Allocator{ .m_Context = &counts, .m_Functions = &COUNTING_ALLOCATOR_FUNCTIONS };

		std::unique_ptr<jobs::JobSystem> system;
		std::atomic<bool> isFirstSystemUsed{ false };
		std::atomic<bool> isFirstSystemDestroyed{ false };
		std::atomic<u32> ran{ 0 };
		bool isCreatorOfNextSystem = false;
		// Jobs, and jobs that wait inside jobs (they create fibers under SUSPEND_FIBER; the shared ring cannot run them).
		const auto useSystem = [&desc, &ran](jobs::JobSystem& used)
		{
			jobs::Counter counter;

			for (u32 i = 0; i < JOB_COUNT; ++i)
			{
				jobs::Submit
				(
					used,
					"counted",
					&counter,
					[&ran]()
					{
						ran.fetch_add(1);
					}
				);
			}

			jobs::Wait(used, counter);

			if (!IsSharedRingQueue(desc.m_QueueType) && Fibonacci(used, 10) == 55)
			{
				ran.fetch_add(1);
			}
		};

		std::thread creator
		(
			[&system, &desc, &useSystem, &isFirstSystemUsed, &isFirstSystemDestroyed, &isCreatorOfNextSystem]()
			{
				system = std::make_unique<jobs::JobSystem>(desc);
				useSystem(*system);
				isFirstSystemUsed = true;
				isFirstSystemUsed.notify_one();
				isFirstSystemDestroyed.wait(false);
				jobs::JobSystem next(desc);
				isCreatorOfNextSystem = jobs::CurrentThreadIndex(next) == 0 && jobs::CurrentScratchSlot(next) == 0;
				useSystem(next);
			}
		);

		isFirstSystemUsed.wait(false);
		system.reset();
		CHECK(counts.m_OutstandingBytes.load() == 0); // the creator thread is alive and idle
		isFirstSystemDestroyed = true;
		isFirstSystemDestroyed.notify_one();
		creator.join();
		const u32 ranPerSystem = JOB_COUNT + (IsSharedRingQueue(desc.m_QueueType) ? 0 : 1);
		CHECK(ran.load() == 2 * ranPerSystem);
		CHECK(isCreatorOfNextSystem);
		CHECK(counts.m_OutstandingBytes.load() == 0);
	}
}

TEST_CASE("JobsPolicyTextRoundTripsAndRejectsUnknownNames")
{
	jobs::JobPolicy policy;
	REQUIRE(jobs::ParseJobPolicy("blocking=0,background=7", policy, policy));
	CHECK(policy.m_BlockingThreadCount == 0);
	CHECK(policy.m_BackgroundQueueCapacity == 7);
	jobs::JobPolicy again;
	REQUIRE(jobs::ParseJobPolicy(PolicyText(policy).c_str(), again, again));
	CHECK(PolicyText(again) == PolicyText(policy));
	// The empty text is a valid policy that changes nothing.
	REQUIRE(jobs::ParseJobPolicy("", again, again));
	CHECK(PolicyText(again) == PolicyText(policy));
	// A bad key or value changes nothing, even when an earlier item was fine.
	jobs::JobPolicy untouched = policy;
	CHECK_FALSE(jobs::ParseJobPolicy("blocking=5,wait=bogus", untouched, untouched));
	CHECK_FALSE(jobs::ParseJobPolicy("queue", untouched, untouched));
	CHECK_FALSE(jobs::ParseJobPolicy("blocking=-1", untouched, untouched));
	CHECK_FALSE(jobs::ParseJobPolicy("blocking=", untouched, untouched));
	CHECK_FALSE(jobs::ParseJobPolicy("blocking=12345678901", untouched, untouched));
	CHECK_FALSE(jobs::ParseJobPolicy("colour=red", untouched, untouched));
	// A count that parses but would make the job system request gigabytes (or thousands of threads) is refused too.
	CHECK_FALSE(jobs::ParseJobPolicy("background=999999999", untouched, untouched));
	CHECK_FALSE(jobs::ParseJobPolicy("blocking=999999", untouched, untouched));
	CHECK(jobs::ParseJobPolicy("blocking=64,background=1048576", untouched, untouched));
	untouched = policy;
	CHECK(PolicyText(untouched) == PolicyText(policy));

	// Every name the build offers parses back to the enumerator it names.
	for (const jobs::JobQueueType queueType : QUEUE_TYPES)
	{
		jobs::JobPolicy parsed;
		const std::string text = std::string("queue=") + jobs::JobQueueTypeName(queueType);
		REQUIRE(jobs::ParseJobPolicy(text.c_str(), parsed, parsed));
		CHECK(parsed.m_QueueType == queueType);
	}

	for (const jobs::ParallelForType parallelForType : PARALLEL_FOR_TYPES)
	{
		jobs::JobPolicy parsed;
		const std::string text = std::string("pfor=") + jobs::ParallelForTypeName(parallelForType);
		REQUIRE(jobs::ParseJobPolicy(text.c_str(), parsed, parsed));
		CHECK(parsed.m_ParallelForType == parallelForType);
	}

	for (const jobs::JobWakeType wakeType : WAKE_TYPES)
	{
		jobs::JobPolicy parsed;
		const std::string text = std::string("wake=") + jobs::JobWakeTypeName(wakeType);
		REQUIRE(jobs::ParseJobPolicy(text.c_str(), parsed, parsed));
		CHECK(parsed.m_WakeType == wakeType);
	}

	for (const jobs::JobWaitType waitType : WAIT_TYPES)
	{
		jobs::JobPolicy parsed;
		const std::string text = std::string("wait=") + jobs::JobWaitTypeName(waitType);
		REQUIRE(jobs::ParseJobPolicy(text.c_str(), parsed, parsed));
		CHECK(parsed.m_WaitType == waitType);
	}
}

// The benchmark-only names exist only when the build has them, so a production build cannot be switched onto them by the
// environment variable.
TEST_CASE("JobsPolicyVariantNamesFollowTheBuild")
{
	jobs::JobPolicy policy;
#if JOBS_ENABLE_VARIANTS
	REQUIRE
	(
		jobs::ParseJobPolicy("queue=shared_ring,wake=condvar,pfor=batched,wait=fiber,blocking=0,background=0", policy, policy)
	);

	CHECK(policy.m_QueueType == jobs::JobQueueType::SHARED_RING_BUFFER);
	CHECK(policy.m_WakeType == jobs::JobWakeType::CONDITION_VARIABLE);
	CHECK(policy.m_ParallelForType == jobs::ParallelForType::ONE_JOB_PER_CHUNK_BATCHED);
	CHECK(policy.m_WaitType == jobs::JobWaitType::SUSPEND_FIBER);
#else
	const std::string before = PolicyText(policy);

	for (const char* text :
		 { "queue=spin", "queue=shared_ring", "wake=condvar", "pfor=per_chunk", "pfor=batched", "wait=fiber" })
	{
		CAPTURE(text);
		CHECK_FALSE(jobs::ParseJobPolicy(text, policy, policy));
	}

	CHECK(PolicyText(policy) == before);
	// A number that is not a method of this build prints as "unknown" and runs as the production method.
	constexpr u8 NOT_A_METHOD = 0;
	CHECK(std::string(jobs::JobQueueTypeName(static_cast<jobs::JobQueueType>(NOT_A_METHOD))) == "unknown");

	jobs::JobSystem system
	(
		{
			.m_WorkerThreadCount = 1,
			.m_QueueType = static_cast<jobs::JobQueueType>(NOT_A_METHOD),
		}
	);

	CHECK(system.m_QueueType == jobs::JobQueueType::CHASE_LEV_DEQUE);
#endif
}

TEST_CASE("JobsDescsTakeTheProcessDefaultPolicyForFieldsTheyLeaveOut")
{
	const jobs::JobPolicy saved = jobs::DefaultJobPolicy();
	jobs::JobPolicy changed = saved;
	changed.m_BlockingThreadCount = 0;
	changed.m_BackgroundQueueCapacity = 0;
#if JOBS_ENABLE_VARIANTS
	changed.m_QueueType = jobs::JobQueueType::SPIN_LOCKED_DEQUE;
	changed.m_ParallelForType = jobs::ParallelForType::ONE_JOB_PER_CHUNK;
#endif
	jobs::SetDefaultJobPolicy(changed);
	{
		// the unsigned constructor leaves everything but the worker count to the default
		jobs::JobSystem system(3u);

		CHECK(system.m_QueueType == changed.m_QueueType);
		CHECK(system.m_ParallelForType == changed.m_ParallelForType);
		// no blocking threads: SubmitBlocking runs on the caller
		CHECK(system.m_BlockingLane == nullptr);

		// A field the desc names wins over the default.
		jobs::JobSystem named
		(
			{
				.m_WorkerThreadCount = 2,
				.m_QueueType = jobs::JobQueueType::CHASE_LEV_DEQUE,
				.m_BlockingThreadCount = 1,
			}
		);

		CHECK(named.m_QueueType == jobs::JobQueueType::CHASE_LEV_DEQUE);
		CHECK(named.m_BlockingLane != nullptr);
	}
	jobs::SetDefaultJobPolicy(saved);
	CHECK(PolicyText(jobs::DefaultJobPolicy()) == PolicyText(saved));
}

TEST_CASE("TrySubmitBackground refuses instead of running on the caller, and queues otherwise")
{
	const auto check = [](jobs::JobSystem& system, bool isQueueExpected)
	{
		std::atomic<int> runCount{ 0 };
		jobs::Counter counter;
		std::atomic<int>* const runs = &runCount;
		const bool isQueued = jobs::TrySubmitBackground
		(
			system,
			"try",
			&counter,
			[runs] { runs->fetch_add(1); }
		);

		CHECK(isQueued == isQueueExpected);

		if (!isQueued)
		{
			CHECK(runCount.load() == 0);
			CHECK(jobs::IsCounterDone(counter));

			return;
		}

		jobs::Wait(system, counter);
		CHECK(runCount.load() == 1);
	};

	jobs::JobSystem inlineSystem(0);
	check(inlineSystem, false);
	jobs::JobSystem noLane({ .m_WorkerThreadCount = 2, .m_BackgroundQueueCapacity = 0 });
	check(noLane, false);
	jobs::JobSystem normal(2);
	check(normal, true);
}
