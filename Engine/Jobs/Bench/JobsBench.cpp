// Engine/Jobs/Bench/JobsBench.cpp
// Throughput of tiny jobs, ParallelFor with small chunks, fan-out / fan-in and recursive fork-join, per variant.
// Paradigm: DOD. A plain measuring program: free functions and local data, no classes of its own.
// Usage: jobs_bench <workers> [spin|chaselev|ring] [condvar|futex] [eager|split|batches] [help|fiber]
//   (defaults: 7 workers and the JobSystemDesc defaults). Best of REPEAT_COUNT for each test:
//   tiny        one producer submits 2^20 jobs whose body is one atomic add on a SHARED counter, then waits (ns/job);
//               the body itself bounces a cache line between all threads, so this is the original, pessimistic test
//   tiny-own    the same, but each job adds to its own thread's padded counter: scheduler cost only (ns/job)
//   tiny-batch  tiny-own, submitted 256 at a time through SubmitBatch (ns/job)
//   pfor        ParallelFor over 2^20 items in 16-item chunks = 65,536 chunks (ns/chunk)
//   fan         2000 rounds of "submit 64 jobs of about 1 us, wait" (us/round): fork / join latency
//   fib         recursive fork-join fib(27): 635,621 jobs, each job submits two and waits (ns/job, ms total)
// The last line, starting with "CSV,", is what Jobs/Bench/jobs_sweep.py collects for Engine/Jobs/BENCHMARKS.md.
// Built with ENGINE_JOBS_MUTEX_QUEUES=ON the spin queue uses std::mutex (README "Measurements").
// It also checks the results, so a scheduling bug prints WRONG RESULT instead of a fast but meaningless number.
#if !JOBS_ENABLE_VARIANTS
#error "This benchmark compares the benchmark-only job methods: build with ENGINE_JOBS_ENABLE_VARIANTS=ON"
#endif

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "Jobs/JobSystem.h"

namespace
{
using Clock = std::chrono::steady_clock;

// Per-thread counters for tiny-own, one cache line each so the job body touches no shared line.
#if defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable : 4324)  // "structure was padded due to alignment specifier": the padding is the point
#endif
struct alignas(jobs::CACHE_LINE_BYTES) PaddedJobCounter
{
    u64 m_Value = 0;
};
#if defined(_MSC_VER)
#pragma warning(pop)
#endif
constexpr u32 MAX_WORKER_COUNT = 64;
PaddedJobCounter g_ThreadJobCounts[MAX_WORKER_COUNT + 1];  // index = jobs::CurrentThreadIndex() (0..workers)

// About 1 us of arithmetic (a dependent LCG chain the compiler cannot shorten): the fan test needs real job bodies so
// that it measures fork / join latency rather than queue contention.
constexpr u32 FAN_WORK_STEPS = 400;
u64 BusyWork(u64 seed)
{
    for (u32 i = 0; i < FAN_WORK_STEPS; ++i)
    {
        seed = seed * 6364136223846793005ull + 1442695040888963407ull;
    }
    return seed;
}

double SecondsSince(Clock::time_point start)
{
    return std::chrono::duration<double>(Clock::now() - start).count();
}

// Fork-join workload: each call submits two child jobs and Waits for them from inside a job (nested parallelism).
// It is deliberately tiny per job, so it measures scheduling cost, not work.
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

int main(int argc, char** argv)
{
    const u32 workerCount = argc > 1 ? static_cast<u32>(std::atoi(argv[1])) : 7;
    jobs::JobSystemDesc desc{ .m_WorkerThreadCount = workerCount };
    for (int argumentIndex = 2; argumentIndex < argc; ++argumentIndex)
    {
        const char* argument = argv[argumentIndex];
        if (!std::strcmp(argument, "spin"))
        {
            desc.m_QueueType = jobs::JobQueueType::SPIN_LOCKED_DEQUE;
        }
        else if (!std::strcmp(argument, "chaselev"))
        {
            desc.m_QueueType = jobs::JobQueueType::CHASE_LEV_DEQUE;
        }
        else if (!std::strcmp(argument, "ring"))
        {
            desc.m_QueueType = jobs::JobQueueType::SHARED_RING_BUFFER;
        }
        else if (!std::strcmp(argument, "condvar"))
        {
            desc.m_WakeType = jobs::JobWakeType::CONDITION_VARIABLE;
        }
        else if (!std::strcmp(argument, "futex"))
        {
            desc.m_WakeType = jobs::JobWakeType::WAIT_ON_ADDRESS;
        }
        else if (!std::strcmp(argument, "eager"))
        {
            desc.m_ParallelForType = jobs::ParallelForType::ONE_JOB_PER_CHUNK;
        }
        else if (!std::strcmp(argument, "split"))
        {
            desc.m_ParallelForType = jobs::ParallelForType::LAZY_BINARY_SPLITTING;
        }
        else if (!std::strcmp(argument, "batches"))
        {
            desc.m_ParallelForType = jobs::ParallelForType::ONE_JOB_PER_CHUNK_BATCHED;
        }
        else if (!std::strcmp(argument, "help"))
        {
            desc.m_WaitType = jobs::JobWaitType::HELP;
        }
        else if (!std::strcmp(argument, "fiber"))
        {
            desc.m_WaitType = jobs::JobWaitType::SUSPEND_FIBER;
        }
        else
        {
            std::printf("unknown variant '%s'\n", argument);
            return 2;
        }
    }
    if (workerCount > MAX_WORKER_COUNT)
    {
        std::printf("at most %u workers\n", MAX_WORKER_COUNT);
        return 2;
    }
    constexpr u32 JOB_COUNT = 1u << 20;
    constexpr u32 BATCH_JOB_COUNT = 256;
    constexpr u32 CHUNK_ITEMS_PER_JOB = 16;
    constexpr u32 FAN_ROUND_COUNT = 2000;
    constexpr u32 FAN_JOB_COUNT = 64;
    constexpr u32 FIBONACCI_INDEX = 27;
    constexpr u64 FIBONACCI_RESULT = 196418;
    constexpr double FIBONACCI_JOB_COUNT = 635621.0;  // 2 * fib(28) - 1 jobs are submitted for fib(27)
    constexpr int REPEAT_COUNT = 5;
    const char* queueNames[] = { "spin", "chaselev", "ring" };
    const char* wakeNames[] = { "condvar", "futex" };
    const char* parallelForNames[] = { "eager", "split", "batches" };
    const char* queueName = queueNames[static_cast<int>(desc.m_QueueType)];
    const char* wakeName = wakeNames[static_cast<int>(desc.m_WakeType)];
    const char* parallelForName = parallelForNames[static_cast<int>(desc.m_ParallelForType)];
    const char* waitNames[] = { "help", "fiber" };
    const char* waitName = waitNames[static_cast<int>(desc.m_WaitType)];
#if defined(JOBS_MUTEX_QUEUES)
    if (desc.m_QueueType == jobs::JobQueueType::SPIN_LOCKED_DEQUE)
    {
        queueName = "mutex";
    }
#endif
    std::printf
    (
        "jobs_bench workers=%u queue=%s wake=%s pfor=%s wait=%s (best of %d)\n",
        workerCount,
        queueName,
        wakeName,
        parallelForName,
        waitName,
        REPEAT_COUNT
    );
    jobs::JobSystem system(desc);
    jobs::JobSystem* systemPointer = &system;
    // SharedRingBuffer cannot run recursive fork-join (see JobQueueType::SHARED_RING_BUFFER): its fib result is reported as -1.
    const bool shouldRunFibonacci = desc.m_QueueType != jobs::JobQueueType::SHARED_RING_BUFFER;

    double bestTiny = 1e9;
    double bestOwn = 1e9;
    double bestBatch = 1e9;
    double bestParallelFor = 1e9;
    double bestFan = 1e9;
    double bestFibonacci = 1e9;
    static jobs::Job batch[BATCH_JOB_COUNT];
    for (int repeat = 0; repeat < REPEAT_COUNT; ++repeat)
    {
        std::atomic<u64> sum{ 0 };
        auto start = Clock::now();
        {
            jobs::Counter counter;
            for (u32 i = 0; i < JOB_COUNT; ++i)
            {
                jobs::Submit
                (
                    system,
                    "tiny",
                    &counter,
                    [&sum]()
                    {
                        sum.fetch_add(1, std::memory_order_relaxed);
                    }
                );
            }
            jobs::Wait(system, counter);
        }
        bestTiny = std::min(bestTiny, SecondsSince(start));

        for (PaddedJobCounter& paddedCount : g_ThreadJobCounts)
        {
            paddedCount.m_Value = 0;
        }
        start = Clock::now();
        {
            jobs::Counter counter;
            for (u32 i = 0; i < JOB_COUNT; ++i)
            {
                jobs::Submit
                (
                    system,
                    "tiny-own",
                    &counter,
                    [systemPointer]()
                    {
                        ++g_ThreadJobCounts[jobs::CurrentThreadIndex(*systemPointer)].m_Value;
                    }
                );
            }
            jobs::Wait(system, counter);
        }
        bestOwn = std::min(bestOwn, SecondsSince(start));

        start = Clock::now();
        {
            jobs::Counter counter;
            for (u32 i = 0; i < JOB_COUNT; i += BATCH_JOB_COUNT)
            {
                for (u32 k = 0; k < BATCH_JOB_COUNT; ++k)
                {
                    batch[k] = jobs::MakeJob
                    (
                        "tiny-batch",
                        &counter,
                        [systemPointer]()
                        {
                            ++g_ThreadJobCounts[jobs::CurrentThreadIndex(*systemPointer)].m_Value;
                        }
                    );
                }
                jobs::SubmitBatch(system, batch, BATCH_JOB_COUNT);
            }
            jobs::Wait(system, counter);
        }
        bestBatch = std::min(bestBatch, SecondsSince(start));
        u64 ownTotal = 0;
        for (const PaddedJobCounter& paddedCount : g_ThreadJobCounts)
        {
            ownTotal += paddedCount.m_Value;
        }

        start = Clock::now();
        jobs::ParallelFor
        (
            system,
            "chunks",
            JOB_COUNT,
            CHUNK_ITEMS_PER_JOB,
            [&sum](u32 begin, u32 end, u32)
            {
                sum.fetch_add(end - begin, std::memory_order_relaxed);
            }
        );
        bestParallelFor = std::min(bestParallelFor, SecondsSince(start));

        std::atomic<u64> fanSink{ 0 };
        start = Clock::now();
        for (u32 round = 0; round < FAN_ROUND_COUNT; ++round)
        {
            jobs::Counter counter;
            for (u32 j = 0; j < FAN_JOB_COUNT; ++j)
            {
                jobs::Submit
                (
                    system,
                    "fan",
                    &counter,
                    [&fanSink, round, j]()
                    {
                        fanSink.fetch_add(BusyWork(round * FAN_JOB_COUNT + j) & 1, std::memory_order_relaxed);
                    }
                );
            }
            jobs::Wait(system, counter);
        }
        bestFan = std::min(bestFan, SecondsSince(start));

        u64 fibonacciResult = FIBONACCI_RESULT;
        if (shouldRunFibonacci)
        {
            start = Clock::now();
            fibonacciResult = Fibonacci(system, FIBONACCI_INDEX);
            bestFibonacci = std::min(bestFibonacci, SecondsSince(start));
        }
        if (fibonacciResult != FIBONACCI_RESULT || sum.load() != 2ull * JOB_COUNT || ownTotal != 2ull * JOB_COUNT)
        {
            std::printf("WRONG RESULT\n");
            return 1;
        }
    }
    const double chunkCount = JOB_COUNT / CHUNK_ITEMS_PER_JOB;
    const double tiny = bestTiny * 1e9 / JOB_COUNT;
    const double own = bestOwn * 1e9 / JOB_COUNT;
    const double batched = bestBatch * 1e9 / JOB_COUNT;
    const double perChunk = bestParallelFor * 1e9 / chunkCount;
    const double fan = bestFan * 1e6 / FAN_ROUND_COUNT;
    const double fibonacciNanosecondsPerJob = shouldRunFibonacci ? bestFibonacci * 1e9 / FIBONACCI_JOB_COUNT : -1.0;
    const double fibonacciMilliseconds = shouldRunFibonacci ? bestFibonacci * 1e3 : -1.0;
    std::printf("tiny        %u jobs : %8.2f ms  %7.1f ns/job\n", JOB_COUNT, bestTiny * 1e3, tiny);
    std::printf("tiny-own    %u jobs : %8.2f ms  %7.1f ns/job\n", JOB_COUNT, bestOwn * 1e3, own);
    std::printf("tiny-batch  %u jobs : %8.2f ms  %7.1f ns/job\n", JOB_COUNT, bestBatch * 1e3, batched);
    std::printf("ParallelFor %.0f chunks : %8.2f ms  %7.1f ns/chunk\n", chunkCount, bestParallelFor * 1e3, perChunk);
    std::printf
    (
        "fan-out/in  %u x %u jobs : %8.2f ms  %7.2f us/round\n",
        FAN_ROUND_COUNT,
        FAN_JOB_COUNT,
        bestFan * 1e3,
        fan
    );
    if (shouldRunFibonacci)
    {
        std::printf
        (
            "fork-join fib(%u) : %8.2f ms  %7.1f ns/job\n",
            FIBONACCI_INDEX,
            fibonacciMilliseconds,
            fibonacciNanosecondsPerJob
        );
    }
    else
    {
        std::printf("fork-join fib(%u) : skipped (SharedCircularQueue cannot run recursive fork-join)\n", FIBONACCI_INDEX);
    }
    const jobs::JobStats stats = jobs::GetJobStats(system);
    std::printf
    (
        "executed %llu stolen %llu steal-misses %llu overflow-queued %llu\n",
        static_cast<unsigned long long>(stats.m_ExecutedCount),
        static_cast<unsigned long long>(stats.m_StealCount),
        static_cast<unsigned long long>(stats.m_FailedStealCount),
        static_cast<unsigned long long>(stats.m_OverflowQueuedCount)
    );
    // threads, queue, wake, pfor, tiny ns/job, tiny-own ns/job, tiny-batch ns/job, pfor ns/chunk, fan us/round,
    // fib ns/job, fib ms, wait
    std::printf
    (
        "CSV,%u,%s,%s,%s,%.1f,%.1f,%.1f,%.1f,%.2f,%.1f,%.3f,%s\n",
        workerCount + 1,
        queueName,
        wakeName,
        parallelForName,
        tiny,
        own,
        batched,
        perChunk,
        fan,
        fibonacciNanosecondsPerJob,
        fibonacciMilliseconds,
        waitName
    );
    return 0;
}
