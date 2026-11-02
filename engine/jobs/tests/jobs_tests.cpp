// engine/jobs/tests/jobs_tests.cpp
// JobSystem tests: inline order, counters, nested ParallelFor, help-while-wait, ring overflow, stats; 0/1/8 workers.
// Paradigm: DOD. Plain test cases (TEST_CASE) over local data; the classes under test are in jobs.h.
// Each test pins one rule of the model: inline mode runs in submission order, a Counter reads zero exactly when all
// its jobs finished, ParallelFor covers every index once, Wait() helps (so nesting and a parked worker cannot
// deadlock), a full ring runs the job inline instead of losing it, the steal seed changes order but never results,
// and the 64-byte Job record. Run with 0, 1 and 8 workers so inline mode, one thread and real stealing are all hit.
// These tests assert correctness only, no timing; the timing numbers live in engine/jobs/bench and the README.
#include <atomic>
#include <chrono>
#include <thread>
#include <type_traits>
#include <vector>

#include <doctest/doctest.h>
#include <jobs/jobs.h>

namespace
{
constexpr u32 WORKER_COUNTS[] = { 0, 1, 8 };

// Shared workload for the help-while-wait tests below (same shape as the Fib in bench/jobs_bench.cpp).
// Recursive fork-join: the parent submits two children and waits for them from inside a job.
u64 Fib(jobs::JobSystem& system, u32 n)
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
            a = Fib(system, n - 1);
        }
    );
    system.Submit
    (
        "fib",
        &counter,
        [&system, &b, n]()
        {
            b = Fib(system, n - 2);
        }
    );
    system.Wait(counter);
    return a + b;
}
}  // namespace

TEST_CASE("JobsInlineModeRunsInSubmissionOrder")
{
    jobs::JobSystem system(0u);
    CHECK(system.InlineMode());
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
        CHECK(jobs::IsDone(counter));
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
    for (u32 workers : WORKER_COUNTS)
    {
        jobs::JobSystem system(workers);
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
        CHECK(jobs::IsDone(counter));
        CHECK(sum.load() == 1000u * 1001u / 2u);
        CHECK(system.Stats().m_Executed == 1000);
    }
}

TEST_CASE("JobsParallelForCoversEveryIndexOnce")
{
    for (u32 workers : WORKER_COUNTS)
    {
        jobs::JobSystem system(workers);
        constexpr u32 COUNT = 10007;  // prime: the last chunk is short
        std::vector<u8> hits(COUNT, 0);
        std::atomic<u32> chunkMask{ 0 };
        system.ParallelFor
        (
            "fill",
            COUNT,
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
        u32 wrong = 0;
        for (u8 h : hits)
        {
            wrong += h != 1;
        }
        CHECK(wrong == 0);
        CHECK(chunkMask.load() == 0xffffffffu);  // 157 chunks: the first 32 chunk indices were all seen
    }
}

TEST_CASE("JobsParallelForEdgeCases")
{
    jobs::JobSystem system(4u);
    u32 calls = 0;
    system.ParallelFor
    (
        "zero",
        0,
        8,
        [&](u32, u32, u32)
        {
            ++calls;
        }
    );
    CHECK(calls == 0);
    system.ParallelFor
    (
        "one",
        5,
        100,
        [&](u32 b, u32 e, u32 c)
        {
            calls += (b == 0 && e == 5 && c == 0) ? 1 : 100;
        }
    );
    CHECK(calls == 1);  // a single chunk runs on the caller, no job
    std::atomic<u32> total{ 0 };
    system.ParallelFor
    (
        "grain0",
        100,
        0,
        [&](u32 b, u32 e, u32)
        {
            total.fetch_add(e - b);
        }
    );  // grain 0 acts as 1
    CHECK(total.load() == 100);
}

// Guards the help-while-wait rule (see JobSystem::Wait in jobs.cpp).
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
                for (u32 o = begin; o < end; ++o)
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
        CHECK(Fib(system, 20) == 6765);
    }
}

// Guards that Wait(counter) runs any queued job, not only the jobs of `counter`: the worker is parked, so only the
// waiting main thread (popping its own queue) can run the second job.
TEST_CASE("JobsWaitHelpsWithUnrelatedJobs")
{
    jobs::JobSystem system(1u);
    std::atomic<bool> release{ false };
    std::atomic<bool> parked{ false };
    jobs::Counter blocker;
    // The only worker is parked on `release`, so the second job can only run if the main thread's Wait() takes it.
    system.Submit
    (
        "park",
        &blocker,
        [&release, &parked]()
        {
            parked = true;
            while (!release.load())
            {
                std::this_thread::yield();
            }
        }
    );
    while (!parked.load())
    {
        std::this_thread::yield();
    }
    std::atomic<bool> unrelatedRan{ false };
    jobs::Counter unrelated;
    system.Submit
    (
        "unrelated",
        &unrelated,
        [&unrelatedRan]()
        {
            unrelatedRan = true;
        }
    );
    system.Wait(unrelated);
    CHECK(unrelatedRan.load());
    release = true;
    system.Wait(blocker);
}

// Capacity 8 with 10000 submits forces the ring-full path in SubmitJob (job runs on the submitter, counted in
// JobStats::m_InlineOverflow); the test checks that no job is lost.
TEST_CASE("JobsFullRingRunsOverflowInline")
{
    jobs::JobSystem system(jobs::JobSystemDesc{ .m_WorkerThreads = 2, .m_QueueCapacity = 8 });
    std::atomic<u32> ran{ 0 };
    jobs::Counter counter;
    for (u32 i = 0; i < 10000; ++i)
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
    system.Wait(counter);
    CHECK(ran.load() == 10000);  // nothing is lost when a ring is full
}

// Determinism guard: m_StealSeed only changes which victim a thief picks first, so the result must be identical.
TEST_CASE("JobsStealSeedsChangeOrderNotResult")
{
    for (u32 seed : { 1u, 7u, 12345u })
    {
        jobs::JobSystem system(jobs::JobSystemDesc{ .m_WorkerThreads = 8, .m_StealSeed = seed });
        std::vector<u64> partial(256, 0);
        system.ParallelFor
        (
            "square",
            256,
            1,
            [&](u32 b, u32 e, u32)
            {
                for (u32 i = b; i < e; ++i)
                {
                    partial[i] = static_cast<u64>(i) * i;
                }
            }
        );
        u64 sum = 0;
        for (u64 v : partial)
        {
            sum += v;
        }
        CHECK(sum == 255ull * 256ull * 511ull / 6ull);
    }
}

// Guards the thread_local ThreadSlot (system pointer + index): a worker of A is thread 0 as far as B is concerned.
TEST_CASE("JobsSecondSystemOnAWorkerThread")
{
    // A job of system A uses system B: B must treat that thread as an external thread and still make progress.
    jobs::JobSystem a(2u);
    jobs::JobSystem b(2u);
    std::atomic<u32> total{ 0 };
    a.ParallelFor
    (
        "a",
        16,
        1,
        [&](u32, u32, u32)
        {
            b.ParallelFor
            (
                "b",
                100,
                10,
                [&](u32 s, u32 e, u32)
                {
                    total.fetch_add(e - s);
                }
            );
        }
    );
    CHECK(total.load() == 1600);
}

// Indices are 0 (creating thread) and 1..N (workers); see CurrentThreadIndex in jobs.cpp.
TEST_CASE("JobsCurrentThreadIndexIsWorkerIndex")
{
    jobs::JobSystem system(3u);
    CHECK(system.CurrentThreadIndex() == 0);
    std::atomic<u32> mask{ 0 };
    jobs::Counter counter;
    for (int i = 0; i < 200; ++i)
    {
        system.Submit
        (
            "idx",
            &counter,
            [&system, &mask]()
            {
                mask.fetch_or(1u << system.CurrentThreadIndex());
            }
        );
    }
    system.Wait(counter);
    CHECK((mask.load() & ~0xfu) == 0);  // only indices 0..3 exist
}

// The record layout is a contract: queues copy it with plain assignment and Submit memcpy-moves the payload.
TEST_CASE("JobsRecordIsOneCacheLine")
{
    static_assert(sizeof(jobs::Job) == 64);
    static_assert(std::is_trivially_copyable_v<jobs::Job>);
    CHECK(jobs::JOB_PAYLOAD_BYTES == 40);
}

// Bursts after idle gaps long enough for every worker to sleep: all jobs must run and Wait must return.
// Exercises the single-notification wake path; its latency is measured by jobs_burst_bench, not asserted here.
TEST_CASE("JobsBurstsAfterIdleGapsRunEverything")
{
    constexpr u32 ROUNDS = 40;
    constexpr u32 BURST = 64;
    constexpr auto GAP = std::chrono::milliseconds(3);  // longer than the worker sleep timeout, so workers are asleep
    jobs::JobSystem system(8u);
    std::atomic<u32> total{ 0 };
    for (u32 round = 0; round < ROUNDS; ++round)
    {
        std::this_thread::sleep_for(GAP);
        jobs::Counter counter;
        for (u32 i = 0; i < BURST; ++i)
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
    CHECK(total.load() == ROUNDS * BURST);
}

// ---- Variants (JobQueueKind x JobWakeKind x ParallelForKind) ----------------------------------------------------
// Every combination must give the same results; these run the scenarios above on each of them.
namespace
{
constexpr jobs::JobQueueKind QUEUE_KINDS[] = {
    jobs::JobQueueKind::SpinLock,
    jobs::JobQueueKind::ChaseLev,
    jobs::JobQueueKind::SharedRing,
};
constexpr jobs::JobWakeKind WAKE_KINDS[] = { jobs::JobWakeKind::CondVar, jobs::JobWakeKind::Futex };
constexpr jobs::ParallelForKind PARALLEL_FOR_KINDS[] = {
    jobs::ParallelForKind::EagerChunks,
    jobs::ParallelForKind::SplitHalves,
    jobs::ParallelForKind::EagerBatches,
};

std::vector<jobs::JobSystemDesc> AllVariants(u32 workers, u32 capacity = jobs::DEFAULT_QUEUE_CAPACITY)
{
    std::vector<jobs::JobSystemDesc> descs;
    for (jobs::JobQueueKind queue : QUEUE_KINDS)
    {
        for (jobs::JobWakeKind wake : WAKE_KINDS)
        {
            for (jobs::ParallelForKind pfor : PARALLEL_FOR_KINDS)
            {
                descs.push_back(jobs::JobSystemDesc{
                    .m_WorkerThreads = workers,
                    .m_QueueCapacity = capacity,
                    .m_Queue = queue,
                    .m_Wake = wake,
                    .m_ParallelFor = pfor,
                });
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
        for (const jobs::JobSystemDesc& desc : AllVariants(workers))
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
            constexpr u32 COUNT = 10007;
            constexpr u32 GRAIN = 16;
            std::vector<u8> hits(COUNT, 0);
            std::atomic<u32> badChunks{ 0 };
            system.ParallelFor
            (
                "fill",
                COUNT,
                GRAIN,
                [&](u32 begin, u32 end, u32 chunk)
                {
                    if (begin != chunk * GRAIN || end != (begin + GRAIN < COUNT ? begin + GRAIN : COUNT))
                    {
                        badChunks.fetch_add(1);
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
            CHECK(badChunks.load() == 0);
            // Nested ParallelFor and recursive fork-join (help-while-wait).
            std::atomic<u64> nested{ 0 };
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
                            nested.fetch_add(e - b, std::memory_order_relaxed);
                        }
                    );
                }
            );
            CHECK(nested.load() == 3200);
            // SharedRing cannot run recursive fork-join (help-while-wait takes the oldest job; see jobs.h).
            if (desc.m_Queue != jobs::JobQueueKind::SharedRing)
            {
                CHECK(Fib(system, 18) == 2584);
            }
            CHECK(system.Stats().m_Executed >= 5000);
        }
    }
}

// A ring of 8 forces the full-queue path (inline run) for single submits and batches, in every queue kind.
TEST_CASE("JobsEveryVariantSurvivesFullQueues")
{
    for (const jobs::JobSystemDesc& desc : AllVariants(2, 8))
    {
        jobs::JobSystem system(desc);
        std::atomic<u32> ran{ 0 };
        jobs::Counter counter;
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
        system.Wait(counter);
        CHECK(ran.load() == 6000);
        CHECK(system.Stats().m_InlineOverflow > 0);
    }
}

// SubmitBatch: mixed counters (one add per run of equal counters), null counters, and inline mode.
TEST_CASE("JobsSubmitBatchCountsEveryJob")
{
    for (u32 workers : WORKER_COUNTS)
    {
        jobs::JobSystem system(workers);
        std::atomic<u32> a{ 0 };
        std::atomic<u32> b{ 0 };
        jobs::Counter ca;
        jobs::Counter cb;
        jobs::Job batch[10];
        for (u32 i = 0; i < 10; ++i)
        {
            jobs::Counter* counter = i < 4 ? &ca : (i < 8 ? &cb : nullptr);
            std::atomic<u32>* target = i < 4 ? &a : &b;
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
        system.Wait(ca);
        CHECK(a.load() == 4);
        system.Wait(cb);
        CHECK(b.load() >= 4);  // the two counter-less jobs may still be queued or running
        if (workers == 0)
        {
            CHECK(b.load() == 6);  // inline mode ran everything before SubmitBatch returned
        }
        system.SubmitBatch(batch, 0);  // empty batch: nothing happens
        // Drain the counter-less jobs before `b` goes out of scope.
        while (b.load() != 6)
        {
            system.HelpOne();
        }
    }
}

// ChaseLev deques have one owner each: a thread that is neither the creator nor a worker must use the locked foreign
// queue. Several such threads submit, ParallelFor and wait at once, while the creator does the same.
TEST_CASE("JobsForeignThreadsShareTheSystem")
{
    for (const jobs::JobSystemDesc& desc : AllVariants(4))
    {
        jobs::JobSystem system(desc);
        std::atomic<u32> total{ 0 };
        std::vector<std::thread> threads;
        for (u32 t = 0; t < 3; ++t)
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
        jobs::Counter mine;
        for (u32 i = 0; i < 500; ++i)
        {
            system.Submit
            (
                "creator",
                &mine,
                [&total]()
                {
                    total.fetch_add(1, std::memory_order_relaxed);
                }
            );
        }
        system.Wait(mine);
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
            jobs::JobSystem system(jobs::JobSystemDesc{ .m_WorkerThreads = 8, .m_Queue = queue, .m_Wake = wake });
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
            std::atomic<bool> ran{ false };
            system.Submit
            (
                "lonely",
                nullptr,
                [&ran]()
                {
                    ran = true;
                }
            );
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
            while (!ran.load() && std::chrono::steady_clock::now() < deadline)
            {
                std::this_thread::yield();
            }
            CHECK(ran.load());
        }
    }
}
