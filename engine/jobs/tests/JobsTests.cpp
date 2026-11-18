// engine/jobs/tests/JobsTests.cpp
// JobSystem tests: inline order, counters, nested ParallelFor, help-while-wait, ring overflow, stats; 0/1/8 workers.
// Paradigm: DOD. Plain test cases (TEST_CASE) over local data; the classes under test are in JobSystem.h.
// Each test pins one rule of the model: inline mode runs in submission order, a Counter reads zero exactly when all
// its jobs finished, ParallelFor covers every index once, Wait() helps (so nesting and a parked worker cannot
// deadlock), a full ring queues the rest in the overflow list instead of losing it, the steal seed changes order but
// never results, and the 64-byte Job record. Run with 0, 1 and 8 workers so inline mode, one thread and real stealing are all hit.
// These tests assert correctness only, no timing; the timing numbers live in engine/jobs/bench and the README.
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <optional>
#include <string>
#include <thread>
#include <type_traits>
#include <vector>

#include <core/Assert.h>
#include <core/MemoryContext.h>
#include <doctest/doctest.h>
#include <jobs/JobSystem.h>
#include <profile/Profile.h>

#include "../Fiber.h"

#if JOBS_FIBER_HAS_STACK_GUARD && defined(__linux__)
#include <csignal>

#include <sys/wait.h>
#include <unistd.h>
#endif

namespace
{
constexpr u32 WORKER_COUNTS[] = { 0, 1, 8 };

// Shared workload for the help-while-wait tests below (same shape as the Fib in bench/JobsBench.cpp).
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
    system.Submit
    (
        "fib",
        &counter,
        [&system, &a, n]()
        {
            a = Fibonacci(system, n - 1);
        }
    );
    system.Submit
    (
        "fib",
        &counter,
        [&system, &b, n]()
        {
            b = Fibonacci(system, n - 2);
        }
    );
    system.Wait(counter);
    return a + b;
}
}  // namespace

TEST_CASE("JobsInlineModeRunsInSubmissionOrder")
{
    jobs::JobSystem system(0u);
    CHECK(system.IsInlineMode());
    CHECK(system.ThreadCount() == 1);
    std::vector<int> order;
    jobs::Counter counter;
    for (int i = 0; i < 16; ++i)
    {
        system.Submit
        (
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
    system.Wait(counter);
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
            system.Submit
            (
                "add",
                &counter,
                [&sum, i]()
                {
                    sum.fetch_add(i, std::memory_order_relaxed);
                }
            );
        }
        system.Wait(counter);
        CHECK(jobs::IsCounterDone(counter));
        CHECK(sum.load() == 1000u * 1001u / 2u);
        CHECK(system.Stats().m_ExecutedCount == 1000);
    }
}

TEST_CASE("JobsParallelForCoversEveryIndexOnce")
{
    for (u32 workers : WORKER_COUNTS)
    {
        jobs::JobSystem system(workers);
        constexpr u32 STRING_COUNT = 10007;  // prime: the last chunk is short
        std::vector<u8> hits(STRING_COUNT, 0);
        std::atomic<u32> chunkMask{ 0 };
        system.ParallelFor
        (
            "fill",
            STRING_COUNT,
            64,
            [&](u32 begin, u32 end, u32 chunk)
            {
                for (u32 i = begin; i < end; ++i)
                {
                    ++hits[i];  // each index belongs to exactly one chunk, so no atomics are needed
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
        CHECK(chunkMask.load() == 0xffffffffu);  // 157 chunks: the first 32 chunk indices were all seen
    }
}

TEST_CASE("JobsParallelForEdgeCases")
{
    jobs::JobSystem system(4u);
    u32 callCount = 0;
    system.ParallelFor
    (
        "zero",
        0,
        8,
        [&](u32, u32, u32)
        {
            ++callCount;
        }
    );
    CHECK(callCount == 0);
    system.ParallelFor
    (
        "one",
        5,
        100,
        [&](u32 begin, u32 end, u32 chunk)
        {
            callCount += (begin == 0 && end == 5 && chunk == 0) ? 1 : 100;
        }
    );
    CHECK(callCount == 1);  // a single chunk runs on the caller, no job
    std::atomic<u32> total{ 0 };
    system.ParallelFor
    (
        "grain0",
        100,
        0,
        [&](u32 begin, u32 end, u32)
        {
            total.fetch_add(end - begin);
        }
    );  // minimumItemsPerJob 0 acts as 1
    CHECK(total.load() == 100);
}

// Guards the help-while-wait rule (see JobSystem::Wait in JobSystem.cpp).
TEST_CASE("JobsNestedParallelForDoesNotDeadlock")
{
    // Every outer chunk runs an inner ParallelFor and waits. With 1-2 workers and 64 outer jobs that deadlocks a pool
    // whose Wait() sleeps; help-while-wait keeps it moving.
    for (u32 workers : { 1u, 2u, 8u })
    {
        jobs::JobSystem system(workers);
        std::atomic<u64> total{ 0 };
        system.ParallelFor
        (
            "outer",
            64,
            1,
            [&](u32 begin, u32 end, u32)
            {
                for (u32 outerIndex = begin; outerIndex < end; ++outerIndex)
                {
                    system.ParallelFor
                    (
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
    system.Submit
    (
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
    system.Submit
    (
        "unrelated",
        &unrelatedCounter,
        [&hasUnrelatedRun]()
        {
            hasUnrelatedRun = true;
        }
    );
    system.Wait(unrelatedCounter);
    CHECK(hasUnrelatedRun.load());
    shouldRelease = true;
    system.Wait(parkedCounter);
}

// Capacity 8 with 10000 submits forces the ring-full path in SubmitJob (the job goes to the overflow list, counted in
// JobStats::m_RanInPlaceBecauseQueueFullCount); the test checks that no job is lost.
TEST_CASE("JobsFullRingLosesNoJob")
{
    jobs::JobSystem system(jobs::JobSystemDesc{ .m_WorkerThreadCount = 2, .m_QueueCapacity = 8 });
    std::atomic<u32> runCount{ 0 };
    jobs::Counter counter;
    for (u32 i = 0; i < 10000; ++i)
    {
        system.Submit
        (
            "tiny",
            &counter,
            [&runCount]()
            {
                runCount.fetch_add(1, std::memory_order_relaxed);
            }
        );
    }
    system.Wait(counter);
    CHECK(runCount.load() == 10000);  // nothing is lost when a ring is full
}

// Determinism guard: m_RandomSeedForTakingJobs only changes which victim a thief picks first, so the result must be identical.
TEST_CASE("JobsStealSeedsChangeOrderNotResult")
{
    std::vector<u64> firstSquares;
    for (u32 seed : { 1u, 7u, 12345u })
    {
        jobs::JobSystem system(jobs::JobSystemDesc{ .m_WorkerThreadCount = 8, .m_RandomSeedForTakingJobs = seed });
        std::vector<u64> squares(256, 0);
        system.ParallelFor
        (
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

// Guards the thread_local ThreadSlot (system pointer + index): a worker of A is thread 0 as far as B is concerned.
TEST_CASE("JobsSecondSystemOnAWorkerThread")
{
    // A job of system A uses system B: B must treat that thread as an external thread and still make progress.
    jobs::JobSystem outerSystem(2u);
    jobs::JobSystem innerSystem(2u);
    std::atomic<u32> total{ 0 };
    outerSystem.ParallelFor
    (
        "a",
        16,
        1,
        [&](u32, u32, u32)
        {
            innerSystem.ParallelFor
            (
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
    CHECK(system.CurrentThreadIndex() == 0);
    std::atomic<u32> seenThreadMask{ 0 };
    jobs::Counter counter;
    for (int i = 0; i < 200; ++i)
    {
        system.Submit
        (
            "idx",
            &counter,
            [&system, &seenThreadMask]()
            {
                seenThreadMask.fetch_or(1u << system.CurrentThreadIndex());
            }
        );
    }
    system.Wait(counter);
    CHECK((seenThreadMask.load() & ~0xfu) == 0);  // only indices 0..3 exist
}

// The record layout is a contract: queues copy it with plain assignment and Submit memcpy-moves the payload.
TEST_CASE("JobsRecordIsOneCacheLine")
{
    static_assert(sizeof(jobs::Job) == 64);
    static_assert(std::is_trivially_copyable_v<jobs::Job>);
    CHECK(jobs::JOB_CAPTURED_DATA_BYTES == 40);
}

// Bursts after idle gaps long enough for every worker to sleep: all jobs must run and Wait must return.
// Exercises the single-notification wake path; its latency is measured by jobs_burst_bench, not asserted here.
TEST_CASE("JobsBurstsAfterIdleGapsRunEverything")
{
    constexpr u32 ROUND_COUNT = 40;
    constexpr u32 BURST_JOB_COUNT = 64;
    constexpr auto GAP = std::chrono::milliseconds(3);  // longer than the worker sleep timeout, so workers are asleep
    jobs::JobSystem system(8u);
    std::atomic<u32> total{ 0 };
    for (u32 round = 0; round < ROUND_COUNT; ++round)
    {
        std::this_thread::sleep_for(GAP);
        jobs::Counter counter;
        for (u32 i = 0; i < BURST_JOB_COUNT; ++i)
        {
            system.Submit
            (
                "burst",
                &counter,
                [&total]()
                {
                    total.fetch_add(1, std::memory_order_relaxed);
                }
            );
        }
        system.Wait(counter);
    }
    CHECK(total.load() == ROUND_COUNT * BURST_JOB_COUNT);
}

// ---- Variants (JobQueueKind x JobWakeKind x ParallelForKind x JobWaitKind) --------------------------------------
// Every combination must give the same results; these run the scenarios above on each of them.
namespace
{
constexpr jobs::JobQueueKind QUEUE_KINDS[] = {
    jobs::JobQueueKind::LOCKED_QUEUE_PER_THREAD,
    jobs::JobQueueKind::LOCK_FREE_WORK_STEALING_QUEUE,
    jobs::JobQueueKind::SHARED_CIRCULAR_QUEUE,
};
constexpr jobs::JobWakeKind WAKE_KINDS[] = { jobs::JobWakeKind::CONDITION_VARIABLE, jobs::JobWakeKind::WAIT_ON_ADDRESS };
constexpr jobs::ParallelForKind PARALLEL_FOR_KINDS[] = {
    jobs::ParallelForKind::ONE_JOB_PER_CHUNK,
    jobs::ParallelForKind::SPLIT_RANGE_WHEN_IDLE,
    jobs::ParallelForKind::ONE_JOB_PER_CHUNK_SUBMITTED_IN_GROUPS,
};
// PAUSE_JOB_AND_RUN_OTHERS runs as HELP where the platform has no fiber backend, so both are valid everywhere.
constexpr jobs::JobWaitKind WAIT_KINDS[] = { jobs::JobWaitKind::HELP, jobs::JobWaitKind::PAUSE_JOB_AND_RUN_OTHERS };

std::vector<jobs::JobSystemDesc> MakeAllVariantDescs(u32 workerCount, u32 capacity = jobs::DEFAULT_QUEUE_CAPACITY)
{
    std::vector<jobs::JobSystemDesc> descs;
    for (jobs::JobQueueKind queueKind : QUEUE_KINDS)
    {
        for (jobs::JobWakeKind wakeKind : WAKE_KINDS)
        {
            for (jobs::ParallelForKind parallelForKind : PARALLEL_FOR_KINDS)
            {
                for (jobs::JobWaitKind waitKind : WAIT_KINDS)
                {
                    descs.push_back(jobs::JobSystemDesc{
                        .m_WorkerThreadCount = workerCount,
                        .m_QueueCapacity = capacity,
                        .m_QueueKind = queueKind,
                        .m_WakeKind = wakeKind,
                        .m_ParallelForKind = parallelForKind,
                        .m_WaitKind = waitKind,
                    });
                }
            }
        }
    }
    return descs;
}
}  // namespace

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
                system.Submit
                (
                    "add",
                    &counter,
                    [&sum, i]()
                    {
                        sum.fetch_add(i, std::memory_order_relaxed);
                    }
                );
            }
            system.Wait(counter);
            CHECK(sum.load() == 5000u * 5001u / 2u);
            // ParallelFor covers every index exactly once, with the same chunk bounds in every mode.
            constexpr u32 STRING_COUNT = 10007;
            constexpr u32 ITEMS_PER_JOB = 16;
            std::vector<u8> hits(STRING_COUNT, 0);
            std::atomic<u32> badChunkCount{ 0 };
            system.ParallelFor
            (
                "fill",
                STRING_COUNT,
                ITEMS_PER_JOB,
                [&](u32 begin, u32 end, u32 chunk)
                {
                    if (begin != chunk * ITEMS_PER_JOB || end != (begin + ITEMS_PER_JOB < STRING_COUNT ? begin + ITEMS_PER_JOB : STRING_COUNT))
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
            system.ParallelFor
            (
                "outer",
                32,
                1,
                [&](u32, u32, u32)
                {
                    system.ParallelFor
                    (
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
            // SharedCircularQueue cannot run recursive fork-join (help-while-wait takes the oldest job; see JobSystem.h).
            if (desc.m_QueueKind != jobs::JobQueueKind::SHARED_CIRCULAR_QUEUE)
            {
                CHECK(Fibonacci(system, 18) == 2584);
            }
            CHECK(system.Stats().m_ExecutedCount >= 5000);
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
            system.Submit
            (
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
            system.Submit
            (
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
                job = jobs::JobSystem::MakeJob
                (
                    "batched",
                    &counter,
                    [&ran]()
                    {
                        ran.fetch_add(1, std::memory_order_relaxed);
                    }
                );
            }
            system.SubmitBatch(batch, 100);
        }
        isReleased.store(true, std::memory_order_release);
        system.Wait(counter);
        CHECK(ran.load() == 6000);
        CHECK(system.Stats().m_RanInPlaceBecauseQueueFullCount > 0);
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
            batch[i] = jobs::JobSystem::MakeJob
            (
                "batch",
                counter,
                [target]()
                {
                    target->fetch_add(1, std::memory_order_relaxed);
                }
            );
        }
        system.SubmitBatch(batch, 10);
        system.Wait(firstCounter);
        CHECK(firstRunCount.load() == 4);
        system.Wait(secondCounter);
        CHECK(secondRunCount.load() >= 4);  // the two counter-less jobs may still be queued or running
        if (workers == 0)
        {
            CHECK(secondRunCount.load() == 6);  // inline mode ran everything before SubmitBatch returned
        }
        system.SubmitBatch(batch, 0);  // empty batch: nothing happens
        // Drain the counter-less jobs before `b` goes out of scope.
        while (secondRunCount.load() != 6)
        {
            system.RunOneQueuedJob();
        }
    }
}

// ChaseLev deques have one owner each: a thread that is neither the creator nor a worker must use the locked foreign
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
                        system.Submit
                        (
                            "foreign",
                            &counter,
                            [&total]()
                            {
                                total.fetch_add(1, std::memory_order_relaxed);
                            }
                        );
                    }
                    system.Wait(counter);
                    system.ParallelFor
                    (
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
            system.Submit
            (
                "creator",
                &creatorCounter,
                [&total]()
                {
                    total.fetch_add(1, std::memory_order_relaxed);
                }
            );
        }
        system.Wait(creatorCounter);
        for (std::thread& thread : threads)
        {
            thread.join();
        }
        CHECK(total.load() == 3 * 1500 + 500);
    }
}

// Every wake kind must pick bursts up after the workers went to sleep (the Futex path has no timeout to fall back on).
TEST_CASE("JobsEveryWakeKindRunsBurstsAfterSleep")
{
    constexpr auto GAP = std::chrono::milliseconds(3);  // longer than the idle polls and the CondVar sleep timeout
    for (jobs::JobWakeKind wake : WAKE_KINDS)
    {
        for (jobs::JobQueueKind queue : QUEUE_KINDS)
        {
            jobs::JobSystem system
            (
                jobs::JobSystemDesc{ .m_WorkerThreadCount = 8, .m_QueueKind = queue, .m_WakeKind = wake }
            );
            std::atomic<u32> total{ 0 };
            for (u32 round = 0; round < 8; ++round)
            {
                std::this_thread::sleep_for(GAP);
                jobs::Counter counter;
                for (u32 i = 0; i < 64; ++i)
                {
                    system.Submit
                    (
                        "burst",
                        &counter,
                        [&total]()
                        {
                            total.fetch_add(1, std::memory_order_relaxed);
                        }
                    );
                }
                system.Wait(counter);
            }
            CHECK(total.load() == 8 * 64);
            // A fire-and-forget job (nobody helps by waiting) must still be run by a sleeping worker.
            std::this_thread::sleep_for(GAP);
            std::atomic<bool> hasRun{ false };
            system.Submit
            (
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

// ---- Fiber wait (JobWaitKind::PAUSE_JOB_AND_RUN_OTHERS) ------------------------------------------------------------------------
// The counter handshake (COUNTER_HAS_SUSPENDED_WAITER_FLAG) must leave every counter clean, the pool limit must fall back to
// helping instead of failing, and deep fork-join must give the same results as help-while-wait.
TEST_CASE("JobsFiberWaitRunsForkJoin")
{
    for (u32 workers : WORKER_COUNTS)
    {
        for (u32 fibersPerThread : { 2u, jobs::DEFAULT_FIBERS_PER_THREAD })
        {
            jobs::JobSystem system({
                .m_WorkerThreadCount = workers,
                .m_WaitKind = jobs::JobWaitKind::PAUSE_JOB_AND_RUN_OTHERS,
                .m_FibersPerThread = fibersPerThread,
            });
            CHECK(Fibonacci(system, 22) == 17711);
        }
    }
}

// One counter waited on again and again: after each Wait it must read zero with no waiter left behind.
TEST_CASE("JobsFiberWaitLeavesCountersClean")
{
    jobs::JobSystem system({ .m_WorkerThreadCount = 4, .m_WaitKind = jobs::JobWaitKind::PAUSE_JOB_AND_RUN_OTHERS });
    jobs::Counter counter;
    std::atomic<u32> total{ 0 };
    for (u32 round = 0; round < 2000; ++round)
    {
        for (u32 i = 0; i < 8; ++i)
        {
            system.Submit
            (
                "round",
                &counter,
                [&total]()
                {
                    std::this_thread::yield();  // long enough that the waiter usually parks before the last job ends
                    total.fetch_add(1, std::memory_order_relaxed);
                }
            );
        }
        system.Wait(counter);
        CHECK(counter.m_PendingCount.load() == 0);
        CHECK(counter.m_SuspendedWaiter.load() == nullptr);
    }
    CHECK(total.load() == 2000u * 8u);
}

// Jobs on a worker wait on one shared counter at the same time: only one fiber may park on a counter, the others
// must fall back to helping, and every wait must still end.
TEST_CASE("JobsFiberWaitSharedCounter")
{
    jobs::JobSystem system({ .m_WorkerThreadCount = 4, .m_WaitKind = jobs::JobWaitKind::PAUSE_JOB_AND_RUN_OTHERS });
    jobs::Counter shared;
    std::atomic<u32> total{ 0 };
    for (u32 i = 0; i < 256; ++i)
    {
        system.Submit
        (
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
        system.Submit
        (
            "waiter",
            &waiters,
            [&system, &shared]()
            {
                system.Wait(shared);
            }
        );
    }
    system.Wait(waiters);
    system.Wait(shared);
    CHECK(total.load() == 256u);
    CHECK(shared.m_PendingCount.load() == 0);
}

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
    volatile unsigned char frame[512];
    frame[0] = static_cast<unsigned char>(depth);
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

void IgnoreFiberEntry(void*)
{
}

[[noreturn]] void RunOverflowInThisProcess()
{
    static unsigned char handlerStack[FAULT_HANDLER_STACK_SIZE];
    stack_t alternateStack{};
    alternateStack.ss_sp = handlerStack;
    alternateStack.ss_size = sizeof(handlerStack);
    sigaltstack(&alternateStack, nullptr);
    struct sigaction action{};
    action.sa_sigaction = ReportFaultAddress;
    action.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigaction(SIGSEGV, &action, nullptr);
    sigaction(SIGBUS, &action, nullptr);
    jobs::fiber::PausableJobContext* const threadFiber = jobs::fiber::AcquireThreadFiber();
    jobs::fiber::PausableJobContext* const overflowing =
        jobs::fiber::CreateFiberContext(GUARD_TEST_FIBER_STACK_SIZE, OverflowingFiberEntry, nullptr);
    g_GuardUnderTest = jobs::fiber::GetFiberStackGuard(overflowing);
    jobs::fiber::SwitchFiber(threadFiber, overflowing);
    _exit(CHILD_EXIT_NO_FAULT);
}
}  // namespace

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
    jobs::fiber::PausableJobContext* const fiber =
        jobs::fiber::CreateFiberContext(GUARD_TEST_FIBER_STACK_SIZE, IgnoreFiberEntry, nullptr);
    REQUIRE(fiber != nullptr);
    const jobs::fiber::StackOverflowGuard guard = jobs::fiber::GetFiberStackGuard(fiber);
    CHECK(guard.m_End > guard.m_Begin);
    volatile unsigned char* const lowestUsableByte = static_cast<volatile unsigned char*>(guard.m_End);
    *lowestUsableByte = 0x5A;
    CHECK(*lowestUsableByte == 0x5A);
    lowestUsableByte[GUARD_TEST_FIBER_STACK_SIZE - 1] = 0xA5;
    CHECK(lowestUsableByte[GUARD_TEST_FIBER_STACK_SIZE - 1] == 0xA5);
    jobs::fiber::DestroyFiberContext(fiber);
}
#endif

// ---- Isolation (OwnJobsOnlyScope) ---------------------------------------------------------------------------------------------
// Each test runs once without OwnJobsOnlyScope as the control: the hazard must really happen there, or the isolated run would
// prove nothing. The one worker is kept busy or the steal order forced, so neither run depends on timing.
namespace
{
constexpr u32 ISOLATION_CONTROL_WAIT_MILLISECONDS = 30;  // long enough for an unrelated job to be picked up if it can be

void SpinUntil(const std::atomic<bool>& flag)
{
    while (!flag.load(std::memory_order_acquire))
    {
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
LockThenWaitResult RunLockThenWait(bool useIsolate, jobs::JobWaitKind waitKind)
{
    jobs::JobSystem system({ .m_WorkerThreadCount = 1, .m_WaitKind = waitKind, .m_BlockingThreadCount = 1 });
    std::atomic<bool> isBlockerRunning{ false };
    std::atomic<bool> isBlockerReleased{ false };
    jobs::Counter blocker;
    system.Submit
    (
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
    jobs::Counter unrelated;
    system.Submit
    (
        "unrelated",
        &unrelated,
        [&isHoldingLock, &wasRunInsideLock, holderThread]()
        {
            if (std::this_thread::get_id() == holderThread && isHoldingLock.load(std::memory_order_acquire))
            {
                wasRunInsideLock.store(true, std::memory_order_release);
            }
        }
    );
    {
        std::optional<jobs::OwnJobsOnlyScope> isolate;
        if (useIsolate)
        {
            isolate.emplace(system);
        }
        isHoldingLock.store(true, std::memory_order_release);
        jobs::Counter awaited;
        system.SubmitBlocking
        (
            "awaited",
            &awaited,
            []()
            {
                std::this_thread::sleep_for(std::chrono::milliseconds(ISOLATION_CONTROL_WAIT_MILLISECONDS));
            }
        );
        system.Wait(awaited);
        isHoldingLock.store(false, std::memory_order_release);
    }
    LockThenWaitResult result;
    result.m_WasUnrelatedRunInsideLock = wasRunInsideLock.load(std::memory_order_acquire);
    system.Wait(unrelated);  // the worker is still held: only the end of the region lets this thread help again
    result.m_WasUnrelatedHelpedAfterTheRegion = jobs::IsCounterDone(unrelated);
    isBlockerReleased.store(true, std::memory_order_release);
    system.Wait(blocker);
    return result;
}

// A job of the region is stolen by the worker, whose nested Wait must not help with an unrelated job. The unrelated
// job is queued only once the worker is inside the stolen job, so the worker's steal cannot reach it first.
bool RunStolenJobWait(bool useIsolate, jobs::JobWaitKind waitKind)
{
    jobs::JobSystem system({ .m_WorkerThreadCount = 1, .m_WaitKind = waitKind, .m_BlockingThreadCount = 1 });
    struct StolenJobState  // one pointer in the job's capture: its payload is 40 bytes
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
        std::optional<jobs::OwnJobsOnlyScope> isolate;
        if (useIsolate)
        {
            isolate.emplace(system);
        }
        jobs::JobSystem* const systemPointer = &system;
        system.Submit
        (
            "stolen",
            &stolen,
            [systemPointer, statePointer]()
            {
                statePointer->m_Thread.store(std::this_thread::get_id(), std::memory_order_release);
                statePointer->m_IsRunning.store(true, std::memory_order_release);
                SpinUntil(statePointer->m_IsUnrelatedQueued);
                jobs::Counter awaited;
                systemPointer->SubmitBlocking
                (
                    "awaited",
                    &awaited,
                    [statePointer]()
                    {
                        const auto deadline = std::chrono::steady_clock::now() +
                                              std::chrono::milliseconds(ISOLATION_CONTROL_WAIT_MILLISECONDS);
                        while (!statePointer->m_WasUnrelatedRun.load(std::memory_order_acquire) &&
                               std::chrono::steady_clock::now() < deadline)
                        {
                            std::this_thread::yield();
                        }
                    }
                );
                statePointer->m_IsWaiting.store(true, std::memory_order_release);
                systemPointer->Wait(awaited);
                statePointer->m_IsWaiting.store(false, std::memory_order_release);
            }
        );
    }
    SpinUntil(state.m_IsRunning);
    jobs::Counter unrelated;
    system.Submit
    (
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
    while (!jobs::IsCounterDone(stolen))  // poll: this thread must not help, or it would take the unrelated job itself
    {
        std::this_thread::yield();
    }
    system.Wait(unrelated);
    return state.m_WasRunInside.load(std::memory_order_acquire);
}
}  // namespace

TEST_CASE("JobsIsolationKeepsUnrelatedJobsOffALockHolder")
{
    for (jobs::JobWaitKind waitKind : { jobs::JobWaitKind::HELP, jobs::JobWaitKind::PAUSE_JOB_AND_RUN_OTHERS })
    {
        CAPTURE(static_cast<int>(waitKind));
        const LockThenWaitResult control = RunLockThenWait(false, waitKind);
        CHECK(control.m_WasUnrelatedRunInsideLock);
        const LockThenWaitResult isolated = RunLockThenWait(true, waitKind);
        CHECK_FALSE(isolated.m_WasUnrelatedRunInsideLock);
        CHECK(isolated.m_WasUnrelatedHelpedAfterTheRegion);
    }
}

TEST_CASE("JobsIsolationCoversStolenJobs")
{
    for (jobs::JobWaitKind waitKind : { jobs::JobWaitKind::HELP, jobs::JobWaitKind::PAUSE_JOB_AND_RUN_OTHERS })
    {
        CAPTURE(static_cast<int>(waitKind));
        CHECK(RunStolenJobWait(false, waitKind));
        CHECK_FALSE(RunStolenJobWait(true, waitKind));
    }
}

// The inner region leaves the outer region's job queued, and RunOneQueuedJob obeys the region like Wait.
TEST_CASE("JobsNestedIsolationIsStricter")
{
    jobs::JobSystem system({ .m_WorkerThreadCount = 1 });
    std::atomic<bool> isBlockerRunning{ false };
    std::atomic<bool> isBlockerReleased{ false };
    jobs::Counter blocker;
    system.Submit
    (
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
        jobs::OwnJobsOnlyScope outerRegion(system);
        jobs::Counter outer;
        system.Submit
        (
            "outer",
            &outer,
            [&wasOuterRun]()
            {
                wasOuterRun.store(true, std::memory_order_release);
            }
        );
        {
            jobs::OwnJobsOnlyScope innerRegion(system);
            CHECK_FALSE(system.RunOneQueuedJob());
            std::atomic<bool> wasInnerRun{ false };
            jobs::Counter inner;
            system.Submit
            (
                "inner",
                &inner,
                [&wasInnerRun]()
                {
                    wasInnerRun.store(true, std::memory_order_release);
                }
            );
            system.Wait(inner);
            CHECK(wasInnerRun.load(std::memory_order_acquire));
            CHECK_FALSE(wasOuterRun.load(std::memory_order_acquire));
        }
        system.Wait(outer);  // back in the outer region, where this job belongs
        CHECK(wasOuterRun.load(std::memory_order_acquire));
    }
    isBlockerReleased.store(true, std::memory_order_release);
    system.Wait(blocker);
}

// A region must not turn into serial work on the variant that can queue, and must finish on every variant.
TEST_CASE("JobsIsolationCompletesOnEveryVariant")
{
    const jobs::JobQueueKind queueKinds[] = {
        jobs::JobQueueKind::LOCK_FREE_WORK_STEALING_QUEUE,
        jobs::JobQueueKind::LOCKED_QUEUE_PER_THREAD,
        jobs::JobQueueKind::SHARED_CIRCULAR_QUEUE,
    };
    const jobs::ParallelForKind parallelForKinds[] = {
        jobs::ParallelForKind::SPLIT_RANGE_WHEN_IDLE,
        jobs::ParallelForKind::ONE_JOB_PER_CHUNK,
        jobs::ParallelForKind::ONE_JOB_PER_CHUNK_SUBMITTED_IN_GROUPS,
    };
    constexpr u32 ITEM_COUNT = 64;
    for (jobs::JobQueueKind queueKind : queueKinds)
    {
        for (jobs::ParallelForKind parallelForKind : parallelForKinds)
        {
            for (u32 workers : WORKER_COUNTS)
            {
                CAPTURE(static_cast<int>(queueKind));
                CAPTURE(static_cast<int>(parallelForKind));
                CAPTURE(workers);
                jobs::JobSystem system({
                    .m_WorkerThreadCount = workers,
                    .m_QueueKind = queueKind,
                    .m_ParallelForKind = parallelForKind,
                });
                jobs::OwnJobsOnlyScope isolate(system);
                std::atomic<u32> visitedCount{ 0 };
                std::atomic<u64> threadMask{ 0 };
                jobs::JobSystem* const systemPointer = &system;
                system.ParallelFor
                (
                    "isolated",
                    ITEM_COUNT,
                    1,
                    [&visitedCount, &threadMask, systemPointer](u32 begin, u32 end, u32)
                    {
                        const auto deadline = std::chrono::steady_clock::now() + std::chrono::microseconds(100);
                        while (std::chrono::steady_clock::now() < deadline)
                        {
                        }
                        threadMask.fetch_or(u64{ 1 } << systemPointer->CurrentThreadIndex(), std::memory_order_relaxed);
                        visitedCount.fetch_add(end - begin, std::memory_order_relaxed);
                    }
                );
                CHECK(visitedCount.load() == ITEM_COUNT);
                if (queueKind == jobs::JobQueueKind::LOCK_FREE_WORK_STEALING_QUEUE && workers == 8)
                {
                    CHECK((threadMask.load() & (threadMask.load() - 1)) != 0);  // more than one thread took a chunk
                }
                if (queueKind != jobs::JobQueueKind::SHARED_CIRCULAR_QUEUE)
                {
                    CHECK(Fibonacci(system, 15) == 610u);  // a recursive fork-join stays bounded inside a region
                }
            }
        }
    }
}

// ---- Background lane (SubmitBackground) ------------------------------------------------------------------------------
namespace
{
constexpr u32 BACKGROUND_TEST_WAIT_MILLISECONDS = 30;
constexpr u32 SLEEP_PAST_WORKER_IDLE_MILLISECONDS = 20;  // long enough for the workers to be asleep

// Holds the one worker of a system until `release` is set, so nothing can leave a queue on its own.
struct BlockedWorker
{
    std::atomic<bool> m_IsRunning{ false };
    std::atomic<bool> m_IsReleased{ false };
    jobs::Counter m_Counter;

    void Block(jobs::JobSystem& system)
    {
        BlockedWorker* const self = this;
        system.Submit
        (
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
        system.Wait(m_Counter);
    }
};
}  // namespace

// The claim of the lane: a thread waiting for something else does not pick up a long job, and a plain Submit of the
// same job in the same position is exactly what it picks up (the control).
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
            system.SubmitBackground("long", &longJob, body);
        }
        else
        {
            system.Submit("long", &longJob, body);
        }
        jobs::Counter awaited;
        system.SubmitBlocking
        (
            "awaited",
            &awaited,
            []()
            {
                std::this_thread::sleep_for(std::chrono::milliseconds(BACKGROUND_TEST_WAIT_MILLISECONDS));
            }
        );
        system.Wait(awaited);
        CHECK(wasRun.load(std::memory_order_acquire) == !useBackgroundLane);
        worker.Release(system);
        system.Wait(longJob);
        CHECK(wasRun.load(std::memory_order_acquire));
    }
}

// A Wait on a background counter must help, or a pool whose workers are all busy or waiting would never reach the job.
TEST_CASE("JobsWaitOnABackgroundCounterRunsTheJob")
{
    for (jobs::JobWaitKind waitKind : { jobs::JobWaitKind::HELP, jobs::JobWaitKind::PAUSE_JOB_AND_RUN_OTHERS })
    {
        CAPTURE(static_cast<int>(waitKind));
        jobs::JobSystem system({ .m_WorkerThreadCount = 1, .m_WaitKind = waitKind });
        BlockedWorker worker;
        worker.Block(system);
        jobs::Counter longJob;
        BlockedWorker* const workerPointer = &worker;
        system.SubmitBackground
        (
            "long",
            &longJob,
            [workerPointer]()
            {
                workerPointer->m_IsReleased.store(true, std::memory_order_release);  // only this job frees the worker
            }
        );
        system.Wait(longJob);
        CHECK(jobs::IsCounterDone(longJob));
        CHECK(longJob.m_BackgroundPendingCount.load() == 0);
        worker.Release(system);
    }
}

TEST_CASE("JobsBackgroundWorkersStayWithinTheLimit")
{
    struct LimitCase
    {
        u32 m_WorkerCount;
        u32 m_RequestedLimit;
        u32 m_ExpectedLimit;
    };
    const LimitCase limitCases[] = {
        { 1, 0, 1 },
        { 2, 0, 1 },
        { 4, 0, 3 },
        { 8, 0, 6 },
        { 4, 2, 2 },
    };
    constexpr u32 JOB_COUNT = 24;
    for (const LimitCase limitCase : limitCases)
    {
        CAPTURE(limitCase.m_WorkerCount);
        CAPTURE(limitCase.m_RequestedLimit);
        jobs::JobSystem system({
            .m_WorkerThreadCount = limitCase.m_WorkerCount,
            .m_BackgroundWorkerLimit = limitCase.m_RequestedLimit,
        });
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
            system.SubmitBackground
            (
                "long",
                &longJobs,
                [runningPointer]()
                {
                    const u32 count = runningPointer->m_Count.fetch_add(1, std::memory_order_relaxed) + 1;
                    u32 peak = runningPointer->m_Peak.load(std::memory_order_relaxed);
                    while (peak < count && !runningPointer->m_Peak.compare_exchange_weak(peak, count))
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
        CHECK(system.Stats().m_BackgroundExecutedCount == JOB_COUNT);
        CHECK(system.Stats().m_ExecutedCount == JOB_COUNT);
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
    system.SubmitBackground
    (
        "background",
        &counter,
        [&nextRank, &backgroundRank]()
        {
            backgroundRank.store(nextRank.fetch_add(1) + 1);
        }
    );
    system.Submit
    (
        "ordinary",
        &counter,
        [&nextRank, &ordinaryRank]()
        {
            ordinaryRank.store(nextRank.fetch_add(1) + 1);
        }
    );
    worker.m_IsReleased.store(true, std::memory_order_release);
    while (!jobs::IsCounterDone(counter))  // poll: this thread must not run either job itself
    {
        std::this_thread::yield();
    }
    system.Wait(worker.m_Counter);
    CHECK(ordinaryRank.load() == 1u);
    CHECK(backgroundRank.load() == 2u);
}

// A background job waiting for another one, with one slot of the limit: the waiter must take the nested job itself.
TEST_CASE("JobsNestedBackgroundJobsFinishAtALimitOfOne")
{
    for (jobs::JobWaitKind waitKind : { jobs::JobWaitKind::HELP, jobs::JobWaitKind::PAUSE_JOB_AND_RUN_OTHERS })
    {
        CAPTURE(static_cast<int>(waitKind));
        jobs::JobSystem system({ .m_WorkerThreadCount = 2, .m_WaitKind = waitKind, .m_BackgroundWorkerLimit = 1 });
        std::atomic<bool> wasNestedRun{ false };
        jobs::Counter outer;
        jobs::JobSystem* const systemPointer = &system;
        std::atomic<bool>* const wasNestedRunPointer = &wasNestedRun;
        system.SubmitBackground
        (
            "outer",
            &outer,
            [systemPointer, wasNestedRunPointer]()
            {
                jobs::Counter nested;
                systemPointer->SubmitBackground
                (
                    "nested",
                    &nested,
                    [wasNestedRunPointer]()
                    {
                        wasNestedRunPointer->store(true, std::memory_order_release);
                    }
                );
                systemPointer->Wait(nested);
            }
        );
        system.Wait(outer);
        CHECK(wasNestedRun.load(std::memory_order_acquire));
    }
}

// A worker asleep must be woken by a background submit; nothing else would ever run the job (this thread only polls).
TEST_CASE("JobsBackgroundSubmitWakesASleepingWorker")
{
    for (jobs::JobWakeKind wakeKind : { jobs::JobWakeKind::WAIT_ON_ADDRESS, jobs::JobWakeKind::CONDITION_VARIABLE })
    {
        CAPTURE(static_cast<int>(wakeKind));
        jobs::JobSystem system({ .m_WorkerThreadCount = 2, .m_WakeKind = wakeKind });
        for (u32 round = 0; round < 10; ++round)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(SLEEP_PAST_WORKER_IDLE_MILLISECONDS));
            std::atomic<bool> wasRun{ false };
            jobs::Counter counter;
            system.SubmitBackground
            (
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

// Where SubmitBackground runs the job on the caller: inline mode, capacity 0, a full lane, inside an OwnJobsOnlyScope.
TEST_CASE("JobsBackgroundJobsOnTheCaller")
{
    const std::thread::id caller = std::this_thread::get_id();
    const auto runsOnCaller = [caller](jobs::JobSystem& system)
    {
        std::thread::id ranOn;
        jobs::Counter counter;
        system.SubmitBackground
        (
            "long",
            &counter,
            [&ranOn]()
            {
                ranOn = std::this_thread::get_id();
            }
        );
        const bool wasDoneAtOnce = jobs::IsCounterDone(counter);
        system.Wait(counter);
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
        jobs::OwnJobsOnlyScope isolate(regionSystem);
        CHECK(runsOnCaller(regionSystem));
    }
    {
        jobs::JobSystem fullLane({ .m_WorkerThreadCount = 1, .m_BackgroundQueueCapacity = 1 });
        BlockedWorker worker;
        worker.Block(fullLane);
        std::atomic<bool> wasQueuedRun{ false };
        jobs::Counter queued;
        fullLane.SubmitBackground
        (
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
        fullLane.Wait(queued);
        CHECK(wasQueuedRun.load(std::memory_order_acquire));
    }
}

// The profiler's per-name summary sees every job by its Submit name: exact counts, durations at least the time spent.
TEST_CASE("JobsZoneSummaryCountsJobsPerName")
{
    const char* path = "engine_jobs_test_zone_summary.json";
    REQUIRE(profile::BeginCapture(path, 4096));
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
            system.Submit("alpha", &counter, spinTwentyMicroseconds);
        }
        for (u32 i = 0; i < 40; ++i)
        {
            system.Submit("beta", &counter, spinTwentyMicroseconds);
        }
        system.Wait(counter);
    }
    profile::ZoneSummary lines[8];
    const u32 nameCount = profile::SummarizeZones(lines, 8);
    u32 alphaCount = 0;
    u32 betaCount = 0;
    u64 alphaMinimum = 0;
    for (u32 i = 0; i < std::min(nameCount, 8u); ++i)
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
    CHECK(profile::DroppedEventCount() == 0);
    REQUIRE(profile::EndCapture());
    std::filesystem::remove(path);
    CHECK(alphaCount == 100u);
    CHECK(betaCount == 40u);
    CHECK(alphaMinimum >= 19u);  // the clock truncates each end to whole microseconds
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
        system.SubmitBlocking
        (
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
        system.Submit
        (
            "short",
            &shortJobs,
            [&shortDoneCount]()
            {
                shortDoneCount.fetch_add(1, std::memory_order_relaxed);
            }
        );
    }
    system.Wait(shortJobs);  // must not depend on the blocked jobs
    CHECK(shortDoneCount.load() == 1000u);
    CHECK_FALSE(jobs::IsCounterDone(blocking));
    isReleased.store(true, std::memory_order_release);
    system.Wait(blocking);
    CHECK(blockingDoneCount.load() == 2u);
    CHECK(system.Stats().m_BlockingExecutedCount == 2u);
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
        system.SubmitBlocking
        (
            "here",
            &counter,
            [&ranOn]()
            {
                ranOn = std::this_thread::get_id();
            }
        );
        system.Wait(counter);
        CHECK(ranOn == caller);
    }
    jobs::JobSystem system({ .m_WorkerThreadCount = 2, .m_BlockingThreadCount = 1, .m_BlockingQueueCapacity = 2 });
    std::atomic<u32> total{ 0 };
    jobs::Counter counter;
    for (u32 i = 0; i < 20; ++i)
    {
        system.SubmitBlocking
        (
            "slow",
            &counter,
            [&total, &system]()
            {
                std::this_thread::sleep_for(std::chrono::microseconds(200));
                // A blocking job may submit normal jobs and wait for them.
                jobs::Counter inner;
                system.Submit
                (
                    "inner",
                    &inner,
                    [&total]()
                    {
                        total.fetch_add(1, std::memory_order_relaxed);
                    }
                );
                system.Wait(inner);
            }
        );
    }
    system.Wait(counter);
    CHECK(total.load() == 20u);
}

// While engine/profile captures, every job records a zone named after it.
TEST_CASE("JobsRecordAZonePerJob")
{
    const std::filesystem::path tracePath = std::filesystem::temp_directory_path() / "engine_jobs_zone_test.json";
    REQUIRE(profile::BeginCapture(tracePath.string().c_str()));
    {
        jobs::JobSystem system({ .m_WorkerThreadCount = 2 });
        jobs::Counter counter;
        for (u32 i = 0; i < 8; ++i)
        {
            system.Submit
            (
                "ZoneTestJob",
                &counter,
                []()
                {
                }
            );
        }
        system.SubmitBlocking
        (
            "ZoneTestBlockingJob",
            &counter,
            []()
            {
            }
        );
        system.Wait(counter);
    }
    REQUIRE(profile::EndCapture());
    std::ifstream file(tracePath);
    const std::string trace((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
    file.close();
    std::filesystem::remove(tracePath);
    CHECK(trace.find("ZoneTestJob") != std::string::npos);
    CHECK(trace.find("ZoneTestBlockingJob") != std::string::npos);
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
        record->m_CallCount.fetch_add(1);
        record->m_IndexBits.fetch_or(1u << workerIndex);
        if (std::this_thread::get_id() == record->m_CreatorThreadId)
        {
            record->m_OnCreatorThread = true;
        }
    }
}  // namespace

TEST_CASE("JobsWorkerStartCallbackRunsOncePerWorkerOnTheWorkerThread")
{
    constexpr u32 WORKER_COUNT = 4;
    WorkerStartRecord record;
    record.m_CreatorThreadId = std::this_thread::get_id();
    {
        const jobs::JobSystemDesc desc = { .m_WorkerThreadCount = WORKER_COUNT,
                                           .m_WorkerStartCallback = RecordWorkerStart,
                                           .m_WorkerStartUserData = &record };
        jobs::JobSystem system(desc);
        // Workers start asynchronously: wait for all hook calls with a deadline instead of a fixed sleep.
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (record.m_CallCount.load() < WORKER_COUNT && std::chrono::steady_clock::now() < deadline)
        {
            std::this_thread::yield();
        }
        CHECK(record.m_CallCount.load() == WORKER_COUNT);
        CHECK(record.m_IndexBits.load() == 0x1Eu);  // workers 1..4
        CHECK_FALSE(record.m_OnCreatorThread.load());
    }
    // Inline mode (0 workers) has no worker threads, so the hook is never called.
    WorkerStartRecord inlineRecord;
    {
        const jobs::JobSystemDesc inlineDesc = { .m_WorkerThreadCount = 0,
                                                 .m_WorkerStartCallback = RecordWorkerStart,
                                                 .m_WorkerStartUserData = &inlineRecord };
        jobs::JobSystem system(inlineDesc);
    }
    CHECK(inlineRecord.m_CallCount.load() == 0);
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
// How long the shutdown test's job sleeps before it submits, so the destructor has started by then.
constexpr std::chrono::milliseconds LATE_SUBMIT_DELAY{ 20 };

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
}  // namespace

// A minimumItemsPerJob larger than the count is one chunk. With minimumItemsPerJob near UINT32_MAX, `count + minimumItemsPerJob - 1` wrapped to a small number
// and the chunk count became 0, so nothing ran.
TEST_CASE("JobsParallelForWithAHugeMinimumItemsPerJobVisitsEveryItemOnce")
{
    constexpr u32 MAX_ITEM_COUNT = 100;
    for (u32 workers : WORKER_COUNTS)
    {
        for (jobs::ParallelForKind parallelForKind : PARALLEL_FOR_KINDS)
        {
            jobs::JobSystem system({ .m_WorkerThreadCount = workers, .m_ParallelForKind = parallelForKind });
            for (u32 minimumItemsPerJob : HUGE_ITEMS_PER_JOB_VALUES)
            {
                for (u32 itemCount : { 10u, MAX_ITEM_COUNT })
                {
                    CAPTURE(minimumItemsPerJob);
                    CAPTURE(itemCount);
                    std::atomic<u32> visitCounts[MAX_ITEM_COUNT] = {};
                    system.ParallelFor
                    (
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
    for (jobs::ParallelForKind parallelForKind : PARALLEL_FOR_KINDS)
    {
        jobs::JobSystem system({ .m_WorkerThreadCount = 4, .m_ParallelForKind = parallelForKind });
        for (u32 round = 0; round < CHUNK_PROPERTY_ROUND_COUNT; ++round)
        {
            const u32 count = UINT32_MAX - static_cast<u32>(NextTestRandom(randomState) % CHUNK_PROPERTY_COUNT_SPREAD);
            // Any minimumItemsPerJob from count / 64 (64 chunks) up to UINT32_MAX (one chunk).
            const u64 smallestItemsPerJob = count / CHUNK_PROPERTY_MAX_CHUNK_COUNT;
            const u32 minimumItemsPerJob = static_cast<u32>(smallestItemsPerJob + NextTestRandom(randomState) % (u64{ UINT32_MAX } - smallestItemsPerJob + 1));
            const u64 expectedChunkCount = (u64{ count } + minimumItemsPerJob - 1) / minimumItemsPerJob;
            std::atomic<u64> itemTotal{ 0 };
            std::atomic<u64> chunkTotal{ 0 };
            std::atomic<u32> badRangeCount{ 0 };
            system.ParallelFor
            (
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
// rest was queued made it wait for a job that could never be queued; the watchdog turns that hang into a failure.
TEST_CASE("JobsFullRingQueuesEveryJobBeforeRunningAny")
{
    for (jobs::JobQueueKind queueKind : { jobs::JobQueueKind::LOCKED_QUEUE_PER_THREAD, jobs::JobQueueKind::LOCK_FREE_WORK_STEALING_QUEUE })
    {
        for (bool useBatch : { true, false })
        {
            CAPTURE(static_cast<u32>(queueKind));
            CAPTURE(useBatch);
            jobs::JobSystem system({ .m_WorkerThreadCount = 1, .m_QueueCapacity = SMALL_QUEUE_CAPACITY, .m_QueueKind = queueKind });
            std::atomic<bool> isGateRunning{ false };
            std::atomic<bool> isGateReleased{ false };
            jobs::Counter gate;
            system.Submit
            (
                "gate",
                &gate,
                [&isGateRunning, &isGateReleased]()
                {
                    isGateRunning.store(true, std::memory_order_release);
                    SpinUntil(isGateReleased);
                }
            );
            SpinUntil(isGateRunning);  // the worker took the gate: the creator's ring is empty and nobody drains it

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
                    jobList.push_back(jobs::JobSystem::MakeJob("filler", &counter, filler));
                }
                jobList.push_back(jobs::JobSystem::MakeJob("waits for the next job", &counter, waitsForNextJob));
                jobList.push_back(jobs::JobSystem::MakeJob("next job", &counter, nextJob));
                system.SubmitBatch(jobList.data(), static_cast<u32>(jobList.size()));
            }
            else
            {
                for (u32 i = 0; i < SMALL_QUEUE_CAPACITY; ++i)
                {
                    system.Submit("filler", &counter, filler);
                }
                system.Submit("waits for the next job", &counter, waitsForNextJob);
                system.Submit("next job", &counter, nextJob);
            }
            isGateReleased.store(true, std::memory_order_release);
            system.Wait(counter);
            system.Wait(gate);
            CHECK_FALSE(didWaitTimeOut.load());
            CHECK(fillerRunCount.load() == SMALL_QUEUE_CAPACITY);
            CHECK(system.Stats().m_RanInPlaceBecauseQueueFullCount > 0);  // the ring really was full
        }
    }
}

// Destroying the system while a running job is about to call SubmitBlocking. The destructor used to free the blocking
// lane before it told the workers to stop, so the job read freed memory (meaningful under AddressSanitizer; the MSVC
// debug heap usually crashes on it). Submitting during destruction breaks the contract and asserts; it must still be
// safe: the late job runs and its counter reaches zero.
TEST_CASE("JobsDestroyWhileAJobSubmitsBlockingWork")
{
    const core::AssertHandler previousHandler = core::SetAssertHandler(CountAssert);
    g_ReportedAssertCount.store(0);
    std::atomic<bool> isJobRunning{ false };
    std::atomic<bool> hasLateJobRun{ false };
    std::atomic<bool> hasSubmitReturned{ false };
    jobs::Counter lateCounter;  // outlives the system, as the counter rules require
    {
        jobs::JobSystem system({ .m_WorkerThreadCount = 1, .m_BlockingThreadCount = 1 });
        jobs::JobSystem* systemPointer = &system;
        system.Submit
        (
            "submits late",
            nullptr,
            [systemPointer, &isJobRunning, &hasLateJobRun, &hasSubmitReturned, &lateCounter]()
            {
                isJobRunning.store(true, std::memory_order_release);
                std::this_thread::sleep_for(LATE_SUBMIT_DELAY);
                systemPointer->SubmitBlocking
                (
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
    }  // the destructor runs while the job sleeps
    core::SetAssertHandler(previousHandler);
    CHECK(hasSubmitReturned.load());
    CHECK(hasLateJobRun.load());
    CHECK(jobs::IsCounterDone(lateCounter));
#if CORE_ASSERTS_ENABLED
    CHECK(g_ReportedAssertCount.load() == 1u);  // the late submit is reported
#endif
}

// ---- Scratch slots (core::ScratchArenas indexed by CurrentScratchSlot) ----------------------------------------------
namespace
{
// Address space reserved per scratch arena in these tests; pages are committed only when used.
constexpr u64 TEST_SCRATCH_RESERVE = 1ull << 20;
constexpr u32 SCRATCH_TEST_WORKER_COUNT = 2;
constexpr u32 SCRATCH_TEST_BLOCKING_COUNT = 2;
// How long the fiber test's blocking job keeps its counter pending, so the waiting job really parks.
constexpr std::chrono::milliseconds PARKED_WAIT_DELAY{ 20 };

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
    return core::MemoryContext{
        .m_Mode = core::AllocatorMode::PASSED,
        .m_Persistent = core::HeapAllocator(),
        .m_Frames = nullptr,
        .m_Scratch = &scratch,
    };
}
}  // namespace

// The material compile used CurrentThreadIndex as its scratch index, which is 0 for the main thread and for every
// blocking or foreign thread, so they shared one arena without a lock. CurrentScratchSlot gives the creator 0, the
// workers 1..N and the blocking threads N + 1 .. N + B; any other thread gets NO_SCRATCH_SLOT and the heap.
// (Written with the fix: before it, CurrentScratchSlot and ScratchSlotCount did not exist.)
TEST_CASE("JobsScratchSlotsGiveEveryThreadItsOwnArena")
{
    jobs::JobSystem system({ .m_WorkerThreadCount = SCRATCH_TEST_WORKER_COUNT, .m_BlockingThreadCount = SCRATCH_TEST_BLOCKING_COUNT });
    jobs::JobSystem* systemPointer = &system;
    CHECK(system.ScratchSlotCount() == 1 + SCRATCH_TEST_WORKER_COUNT + SCRATCH_TEST_BLOCKING_COUNT);
    CHECK(system.CurrentScratchSlot() == 0);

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
        system.SubmitBlocking
        (
            "scratch slot",
            &blocking,
            [&record, i]()
            {
                record.m_Slots[i].store(record.m_System->CurrentScratchSlot());
                record.m_ThreadIndices[i].store(record.m_System->CurrentThreadIndex());
                if (!ArriveAndWaitForAll(record.m_ArrivedCount, SCRATCH_TEST_BLOCKING_COUNT))
                {
                    record.m_DidAllArrive.store(false);
                }
            }
        );
    }
    system.Wait(blocking);
    REQUIRE(record.m_DidAllArrive.load());
    const u32 firstBlockingSlot = 1 + SCRATCH_TEST_WORKER_COUNT;
    for (u32 i = 0; i < SCRATCH_TEST_BLOCKING_COUNT; ++i)
    {
        CHECK(record.m_ThreadIndices[i].load() == 0u);  // the old index: the same as the main thread's
        CHECK(record.m_Slots[i].load() >= firstBlockingSlot);
        CHECK(record.m_Slots[i].load() < system.ScratchSlotCount());
    }
    CHECK(record.m_Slots[0].load() != record.m_Slots[1].load());

    // Workers keep their thread index as their slot.
    std::atomic<u32> workerSlotMismatchCount{ 0 };
    system.ParallelFor
    (
        "worker slots",
        64,
        1,
        [systemPointer, &workerSlotMismatchCount](u32 begin, u32 end, u32 chunk)
        {
            MARK_UNUSED(begin);
            MARK_UNUSED(end);
            MARK_UNUSED(chunk);
            if (systemPointer->CurrentScratchSlot() != systemPointer->CurrentThreadIndex())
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
            foreignSlot = systemPointer->CurrentScratchSlot();
        }
    ).join();
    CHECK(foreignSlot == core::NO_SCRATCH_SLOT);

    // A thread without a slot gets the persistent heap, not somebody else's arena.
    core::ScratchArenas scratch = core::CreateScratchArenas(system.ScratchSlotCount(), TEST_SCRATCH_RESERVE);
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
    CHECK(inlineSystem.ScratchSlotCount() == 1u);  // inline mode starts no blocking threads
}

#if CORE_ASSERTS_ENABLED
// Two threads with a scope open on one slot at the same time is reported; one after the other, or on their own slots,
// is fine.
TEST_CASE("JobsScratchSlotSharedByTwoThreadsAsserts")
{
    core::ScratchArenas scratch = core::CreateScratchArenas(2, TEST_SCRATCH_RESERVE);
    const core::MemoryContext memory = MakeScratchMemory(scratch);
    const core::AssertHandler previousHandler = core::SetAssertHandler(CountAssert);
    g_ReportedAssertCount.store(0);
    {
        core::ScratchScope mainScope(memory, 0);
        {
            core::ScratchScope nestedScope(memory, 0);  // the same thread may nest
        }
        std::thread
        (
            [&memory]()
            {
                core::ScratchScope otherThreadScope(memory, 0);  // slot 0 is held by the main thread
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
            core::ScratchScope laterScope(memory, 0);  // released when the main thread's scopes ended
        }
    ).join();
    core::SetAssertHandler(previousHandler);
    CHECK(g_ReportedAssertCount.load() == 1u);
    core::DestroyScratchArenas(scratch);
}
#endif

#if JOBS_HAS_FIBERS && CORE_ASSERTS_ENABLED
// A scratch scope rewinds like a stack, but parked fibers resume in any order, so a job must not park with a scope
// open. The job here waits on a blocking job, which is never on its own deque, so the wait really parks.
TEST_CASE("JobsFiberParkWithAnOpenScratchScopeAsserts")
{
    jobs::JobSystem system({ .m_WorkerThreadCount = 1, .m_WaitKind = jobs::JobWaitKind::PAUSE_JOB_AND_RUN_OTHERS, .m_BlockingThreadCount = 1 });
    jobs::JobSystem* systemPointer = &system;
    core::ScratchArenas scratch = core::CreateScratchArenas(system.ScratchSlotCount(), TEST_SCRATCH_RESERVE);
    const core::MemoryContext memory = MakeScratchMemory(scratch);
    const core::AssertHandler previousHandler = core::SetAssertHandler(CountAssert);
    g_ReportedAssertCount.store(0);
    for (bool isScopeOpen : { false, true })
    {
        jobs::Counter outer;
        system.Submit
        (
            "parks",
            &outer,
            [systemPointer, &memory, isScopeOpen]()
            {
                std::optional<core::ScratchScope> scope;
                if (isScopeOpen)
                {
                    scope.emplace(memory, systemPointer->CurrentScratchSlot());
                }
                jobs::Counter slow;
                systemPointer->SubmitBlocking
                (
                    "slow",
                    &slow,
                    []()
                    {
                        std::this_thread::sleep_for(PARKED_WAIT_DELAY);
                    }
                );
                systemPointer->Wait(slow);
            }
        );
        system.Wait(outer);
        CHECK(g_ReportedAssertCount.load() == (isScopeOpen ? 1u : 0u));
    }
    core::SetAssertHandler(previousHandler);
    core::DestroyScratchArenas(scratch);
}
#endif
