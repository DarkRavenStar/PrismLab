// Engine/Jobs/Tests/JobsStressTests.cpp
// Job-system stress scenarios that take the method (queue, wait, parallel-for, lanes) from the process default policy, so the
// same code runs under any combination without a rebuild: PRISMLAB_JOB_POLICY="pfor=lazy,blocking=0" engine_jobs_stress_tests
// (more names with ENGINE_JOBS_ENABLE_VARIANTS, see JobPolicy in JobSystem.h). Every scenario compares its result with the
// serial computation (determinism: the result of a parallel run equals the serial order) and returns, or the test timeout
// fails the run (no deadlock). A hang found this way once: SUSPEND_FIBER with a shared FIFO queue.
// Paradigm: DOD. Plain records and free functions.
#include <atomic>
#include <chrono>
#include <thread>
#include <vector>

#include "doctest/doctest.h"

#include "Jobs/JobSystem.h"

namespace
{
constexpr u32 STRESS_WORKER_COUNTS[] = { 0, 1, 3, 8 };
constexpr u32 TINY_JOB_COUNT = 4000;
constexpr u32 ITEM_COUNT = 5003;  // prime, so no chunk size divides it
constexpr u32 ITEMS_PER_CHUNK = 13;
constexpr u32 LEVEL_WIDTH = 24;
constexpr u32 LEVEL_COUNT = 40;
constexpr u32 FORK_JOIN_DEPTH = 14;  // fib(14) = 377: shallow enough for the FIFO queues' stack growth
constexpr u32 FOREIGN_THREAD_COUNT = 3;

// The value item i contributes: a cheap mix, so a lost or doubled item changes the total.
u64 ItemValue(u32 i)
{
    return (static_cast<u64>(i) * 0x9E3779B97F4A7C15ull) >> 40;
}

// The shared FIFO ring cannot run recursive fork-join (see JobQueueType::SHARED_RING_BUFFER); it exists only in the benchmark set.
bool IsSharedQueue(const jobs::JobSystem& system)
{
#if JOBS_ENABLE_VARIANTS
    return system.m_QueueType == jobs::JobQueueType::SHARED_RING_BUFFER;
#else
    MARK_UNUSED(system);
    return false;
#endif
}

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
}  // namespace

TEST_CASE("StressManyTinyJobsSumToTheSerialTotal")
{
    for (u32 workers : STRESS_WORKER_COUNTS)
    {
        jobs::JobSystem system(workers);
        std::atomic<u64> sum{ 0 };
        jobs::Counter counter;
        u64 expected = 0;
        for (u32 i = 0; i < TINY_JOB_COUNT; ++i)
        {
            expected += ItemValue(i);
            jobs::Submit
            (
                system,
                "tiny",
                &counter,
                [&sum, i]()
                {
                    sum.fetch_add(ItemValue(i), std::memory_order_relaxed);
                }
            );
        }
        jobs::Wait(system, counter);
        CHECK(sum.load() == expected);
        CHECK(jobs::IsCounterDone(counter));
    }
}

TEST_CASE("StressParallelForVisitsEveryItemOnceWithTheSerialChunkBounds")
{
    for (u32 workers : STRESS_WORKER_COUNTS)
    {
        jobs::JobSystem system(workers);
        std::vector<u64> out(ITEM_COUNT, 0);
        const u32 chunkCount = (ITEM_COUNT + ITEMS_PER_CHUNK - 1) / ITEMS_PER_CHUNK;
        std::vector<u32> chunkRuns(chunkCount, 0);
        std::atomic<u32> badBounds{ 0 };
        jobs::ParallelFor
        (
            system,
            "stress fill",
            ITEM_COUNT,
            ITEMS_PER_CHUNK,
            [&](u32 begin, u32 end, u32 chunk)
            {
                const u32 expectedEnd = begin + ITEMS_PER_CHUNK < ITEM_COUNT ? begin + ITEMS_PER_CHUNK : ITEM_COUNT;
                if (begin != chunk * ITEMS_PER_CHUNK || end != expectedEnd)
                {
                    badBounds.fetch_add(1);
                }
                ++chunkRuns[chunk];  // one writer per chunk index: a doubled chunk shows as 2
                for (u32 i = begin; i < end; ++i)
                {
                    out[i] += ItemValue(i);
                }
            }
        );
        CHECK(badBounds.load() == 0);
        u32 wrong = 0;
        for (u32 i = 0; i < ITEM_COUNT; ++i)
        {
            wrong += out[i] != ItemValue(i);
        }
        CHECK(wrong == 0);
        for (u32 runs : chunkRuns)
        {
            CHECK(runs == 1);
        }
    }
}

// A chain of levels, each a ParallelFor that reads the previous level's output: the result is the serial fold only if every
// level finished before the next began (a graph of dependent jobs, like an entity store schedule with edges).
TEST_CASE("StressDependentLevelsEqualTheSerialFold")
{
    for (u32 workers : STRESS_WORKER_COUNTS)
    {
        jobs::JobSystem system(workers);
        std::vector<u64> current(LEVEL_WIDTH);
        std::vector<u64> serial(LEVEL_WIDTH);
        for (u32 i = 0; i < LEVEL_WIDTH; ++i)
        {
            current[i] = serial[i] = ItemValue(i);
        }
        for (u32 level = 0; level < LEVEL_COUNT; ++level)
        {
            std::vector<u64> next(LEVEL_WIDTH);
            jobs::ParallelFor
            (
                system,
                "level",
                LEVEL_WIDTH,
                1,
                [&](u32 begin, u32 end, u32)
                {
                    for (u32 i = begin; i < end; ++i)
                    {
                        next[i] = current[i] * 31 + current[(i + 1) % LEVEL_WIDTH] + level;
                    }
                }
            );
            current.swap(next);
            std::vector<u64> serialNext(LEVEL_WIDTH);
            for (u32 i = 0; i < LEVEL_WIDTH; ++i)
            {
                serialNext[i] = serial[i] * 31 + serial[(i + 1) % LEVEL_WIDTH] + level;
            }
            serial.swap(serialNext);
        }
        CHECK(current == serial);
    }
}

TEST_CASE("StressNestedParallelForAndForkJoinFinish")
{
    for (u32 workers : STRESS_WORKER_COUNTS)
    {
        jobs::JobSystem system(workers);
        std::atomic<u64> total{ 0 };
        jobs::ParallelFor
        (
            system,
            "outer",
            40,
            1,
            [&](u32, u32, u32)
            {
                jobs::ParallelFor
                (
                    system,
                    "inner",
                    90,
                    7,
                    [&](u32 b, u32 e, u32)
                    {
                        total.fetch_add(e - b, std::memory_order_relaxed);
                    }
                );
            }
        );
        CHECK(total.load() == 40u * 90u);
        // Recursive fork-join needs a LIFO queue: the shared FIFO queues are not run on it (see IsSharedQueue).
        if (!IsSharedQueue(system))
        {
            CHECK(Fibonacci(system, FORK_JOIN_DEPTH) == 377);
        }
    }
}

// Threads that are not workers submit and wait on their own counters at the same time (editor threads, test threads).
TEST_CASE("StressForeignThreadsShareTheSystem")
{
    for (u32 workers : { 1u, 3u })
    {
        jobs::JobSystem system(workers);
        std::atomic<u32> failures{ 0 };
        std::vector<std::thread> threads;
        for (u32 t = 0; t < FOREIGN_THREAD_COUNT; ++t)
        {
            threads.emplace_back
            (
                [&system, &failures, t]()
                {
                    for (u32 round = 0; round < 60; ++round)
                    {
                        std::atomic<u64> sum{ 0 };
                        jobs::Counter counter;
                        u64 expected = 0;
                        for (u32 i = 0; i < 40; ++i)
                        {
                            const u32 value = t * 1000 + round * 40 + i;
                            expected += ItemValue(value);
                            jobs::Submit
                            (
                                system,
                                "foreign",
                                &counter,
                                [&sum, value]()
                                {
                                    sum.fetch_add(ItemValue(value), std::memory_order_relaxed);
                                }
                            );
                        }
                        jobs::Wait(system, counter);
                        failures.fetch_add(sum.load() != expected ? 1u : 0u);
                    }
                }
            );
        }
        for (std::thread& thread : threads)
        {
            thread.join();
        }
        CHECK(failures.load() == 0);
    }
}

// The blocking and background lanes, with the lane policy of the run (threads or inline, a queue or none): a lane job counts
// into the same counter as an ordinary job and Wait covers all three, whether the lane runs it on its own thread or on the
// caller.
TEST_CASE("StressLanesRunTheirJobsWhateverThePolicy")
{
    for (u32 workers : { 1u, 3u })
    {
        jobs::JobSystem system(workers);
        std::atomic<u64> sum{ 0 };
        jobs::Counter counter;
        u64 expected = 0;
        for (u32 i = 0; i < 30; ++i)
        {
            expected += 3 * ItemValue(i);
            jobs::Submit
            (
                system,
                "frame",
                &counter,
                [&sum, i]()
                {
                    sum.fetch_add(ItemValue(i), std::memory_order_relaxed);
                }
            );
            jobs::SubmitBlocking
            (
                system,
                "blocking",
                &counter,
                [&sum, i]()
                {
                    std::this_thread::sleep_for(std::chrono::microseconds(100));
                    sum.fetch_add(ItemValue(i), std::memory_order_relaxed);
                }
            );
            jobs::SubmitBackground
            (
                system,
                "background",
                &counter,
                [&sum, i]()
                {
                    sum.fetch_add(ItemValue(i), std::memory_order_relaxed);
                }
            );
        }
        jobs::Wait(system, counter);
        CHECK(sum.load() == expected);
        CHECK(jobs::IsCounterDone(counter));
    }
}
