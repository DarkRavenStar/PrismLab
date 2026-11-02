// engine/jobs/bench/jobs_bench.cpp
// Throughput of tiny jobs, ParallelFor with small chunks, fan-out / fan-in and recursive fork-join, per variant.
// Paradigm: DOD. A plain measuring program: free functions and local data, no classes of its own.
// Usage: jobs_bench <workers> [spin|chaselev|ring] [condvar|futex] [eager|split|batches]
//   (defaults: 7 workers and the JobSystemDesc defaults). Best of REPEATS for each test:
//   tiny        one producer submits 2^20 jobs whose body is one atomic add on a SHARED counter, then waits (ns/job);
//               the body itself bounces a cache line between all threads, so this is the original, pessimistic test
//   tiny-own    the same, but each job adds to its own thread's padded counter: scheduler cost only (ns/job)
//   tiny-batch  tiny-own, submitted 256 at a time through SubmitBatch (ns/job)
//   pfor        ParallelFor over 2^20 items in 16-item chunks = 65,536 chunks (ns/chunk)
//   fan         2000 rounds of "submit 64 jobs of about 1 us, wait" (us/round): fork / join latency
//   fib         recursive fork-join fib(27): 635,621 jobs, each job submits two and waits (ns/job, ms total)
// The last line, starting with "CSV,", is what jobs/bench/jobs_sweep.py collects for engine/jobs/BENCHMARKS.md.
// Built with ENGINE_JOBS_MUTEX_QUEUES=ON the spin queue uses std::mutex (README "Measurements").
// It also checks the results, so a scheduling bug prints WRONG RESULT instead of a fast but meaningless number.
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include <jobs/jobs.h>

namespace
{
using Clock = std::chrono::steady_clock;

// Per-thread counters for tiny-own, one cache line each so the job body touches no shared line.
#if defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable : 4324)  // "structure was padded due to alignment specifier": the padding is the point
#endif
struct alignas(jobs::CACHE_LINE_BYTES) PaddedCount
{
    u64 m_Value = 0;
};
#if defined(_MSC_VER)
#pragma warning(pop)
#endif
constexpr u32 MAX_THREADS = 64;
PaddedCount g_Counts[MAX_THREADS + 1];  // index = JobSystem::CurrentThreadIndex() (0..workers)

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

double Seconds(Clock::time_point start)
{
    return std::chrono::duration<double>(Clock::now() - start).count();
}

// Fork-join workload: each call submits two child jobs and Waits for them from inside a job (nested parallelism).
// It is deliberately tiny per job, so it measures scheduling cost, not work.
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

int main(int argc, char** argv)
{
    const u32 workers = argc > 1 ? static_cast<u32>(std::atoi(argv[1])) : 7;
    jobs::JobSystemDesc desc{ .m_WorkerThreads = workers };
    for (int a = 2; a < argc; ++a)
    {
        const char* arg = argv[a];
        if (!std::strcmp(arg, "spin"))
        {
            desc.m_Queue = jobs::JobQueueKind::SpinLock;
        }
        else if (!std::strcmp(arg, "chaselev"))
        {
            desc.m_Queue = jobs::JobQueueKind::ChaseLev;
        }
        else if (!std::strcmp(arg, "ring"))
        {
            desc.m_Queue = jobs::JobQueueKind::SharedRing;
        }
        else if (!std::strcmp(arg, "condvar"))
        {
            desc.m_Wake = jobs::JobWakeKind::CondVar;
        }
        else if (!std::strcmp(arg, "futex"))
        {
            desc.m_Wake = jobs::JobWakeKind::Futex;
        }
        else if (!std::strcmp(arg, "eager"))
        {
            desc.m_ParallelFor = jobs::ParallelForKind::EagerChunks;
        }
        else if (!std::strcmp(arg, "split"))
        {
            desc.m_ParallelFor = jobs::ParallelForKind::SplitHalves;
        }
        else if (!std::strcmp(arg, "batches"))
        {
            desc.m_ParallelFor = jobs::ParallelForKind::EagerBatches;
        }
        else
        {
            std::printf("unknown variant '%s'\n", arg);
            return 2;
        }
    }
    if (workers > MAX_THREADS)
    {
        std::printf("at most %u workers\n", MAX_THREADS);
        return 2;
    }
    constexpr u32 JOB_COUNT = 1u << 20;
    constexpr u32 BATCH = 256;
    constexpr u32 CHUNK_GRAIN = 16;
    constexpr u32 FAN_ROUNDS = 2000;
    constexpr u32 FAN_JOBS = 64;
    constexpr u32 FIB_N = 27;
    constexpr u64 FIB_RESULT = 196418;
    constexpr double FIB_JOBS = 635621.0;  // 2 * fib(28) - 1 jobs are submitted for fib(27)
    constexpr int REPEATS = 5;
    const char* queueNames[] = { "spin", "chaselev", "ring" };
    const char* wakeNames[] = { "condvar", "futex" };
    const char* forNames[] = { "eager", "split", "batches" };
    const char* queue = queueNames[static_cast<int>(desc.m_Queue)];
    const char* wake = wakeNames[static_cast<int>(desc.m_Wake)];
    const char* pfor = forNames[static_cast<int>(desc.m_ParallelFor)];
#if defined(JOBS_MUTEX_QUEUES)
    if (desc.m_Queue == jobs::JobQueueKind::SpinLock)
    {
        queue = "mutex";
    }
#endif
    std::printf("jobs_bench workers=%u queue=%s wake=%s pfor=%s (best of %d)\n", workers, queue, wake, pfor, REPEATS);
    jobs::JobSystem system(desc);
    jobs::JobSystem* sys = &system;
    // SharedRing cannot run recursive fork-join (see JobQueueKind::SharedRing): its fib result is reported as -1.
    const bool runFib = desc.m_Queue != jobs::JobQueueKind::SharedRing;

    double bestTiny = 1e9;
    double bestOwn = 1e9;
    double bestBatch = 1e9;
    double bestFor = 1e9;
    double bestFan = 1e9;
    double bestFib = 1e9;
    static jobs::Job batch[BATCH];
    for (int r = 0; r < REPEATS; ++r)
    {
        std::atomic<u64> sum{ 0 };
        auto start = Clock::now();
        {
            jobs::Counter counter;
            for (u32 i = 0; i < JOB_COUNT; ++i)
            {
                system.Submit
                (
                    "tiny",
                    &counter,
                    [&sum]()
                    {
                        sum.fetch_add(1, std::memory_order_relaxed);
                    }
                );
            }
            system.Wait(counter);
        }
        bestTiny = std::min(bestTiny, Seconds(start));

        for (PaddedCount& c : g_Counts)
        {
            c.m_Value = 0;
        }
        start = Clock::now();
        {
            jobs::Counter counter;
            for (u32 i = 0; i < JOB_COUNT; ++i)
            {
                system.Submit
                (
                    "tiny-own",
                    &counter,
                    [sys]()
                    {
                        ++g_Counts[sys->CurrentThreadIndex()].m_Value;
                    }
                );
            }
            system.Wait(counter);
        }
        bestOwn = std::min(bestOwn, Seconds(start));

        start = Clock::now();
        {
            jobs::Counter counter;
            for (u32 i = 0; i < JOB_COUNT; i += BATCH)
            {
                for (u32 k = 0; k < BATCH; ++k)
                {
                    batch[k] = jobs::JobSystem::MakeJob
                    (
                        "tiny-batch",
                        &counter,
                        [sys]()
                        {
                            ++g_Counts[sys->CurrentThreadIndex()].m_Value;
                        }
                    );
                }
                system.SubmitBatch(batch, BATCH);
            }
            system.Wait(counter);
        }
        bestBatch = std::min(bestBatch, Seconds(start));
        u64 ownTotal = 0;
        for (const PaddedCount& c : g_Counts)
        {
            ownTotal += c.m_Value;
        }

        start = Clock::now();
        system.ParallelFor
        (
            "chunks",
            JOB_COUNT,
            CHUNK_GRAIN,
            [&sum](u32 b, u32 e, u32)
            {
                sum.fetch_add(e - b, std::memory_order_relaxed);
            }
        );
        bestFor = std::min(bestFor, Seconds(start));

        std::atomic<u64> fanSink{ 0 };
        start = Clock::now();
        for (u32 round = 0; round < FAN_ROUNDS; ++round)
        {
            jobs::Counter counter;
            for (u32 j = 0; j < FAN_JOBS; ++j)
            {
                system.Submit
                (
                    "fan",
                    &counter,
                    [&fanSink, round, j]()
                    {
                        fanSink.fetch_add(BusyWork(round * FAN_JOBS + j) & 1, std::memory_order_relaxed);
                    }
                );
            }
            system.Wait(counter);
        }
        bestFan = std::min(bestFan, Seconds(start));

        u64 f = FIB_RESULT;
        if (runFib)
        {
            start = Clock::now();
            f = Fib(system, FIB_N);
            bestFib = std::min(bestFib, Seconds(start));
        }
        if (f != FIB_RESULT || sum.load() != 2ull * JOB_COUNT || ownTotal != 2ull * JOB_COUNT)
        {
            std::printf("WRONG RESULT\n");
            return 1;
        }
    }
    const double chunks = JOB_COUNT / CHUNK_GRAIN;
    const double tiny = bestTiny * 1e9 / JOB_COUNT;
    const double own = bestOwn * 1e9 / JOB_COUNT;
    const double batched = bestBatch * 1e9 / JOB_COUNT;
    const double perChunk = bestFor * 1e9 / chunks;
    const double fan = bestFan * 1e6 / FAN_ROUNDS;
    const double fib = runFib ? bestFib * 1e9 / FIB_JOBS : -1.0;
    const double fibMs = runFib ? bestFib * 1e3 : -1.0;
    std::printf("tiny        %u jobs : %8.2f ms  %7.1f ns/job\n", JOB_COUNT, bestTiny * 1e3, tiny);
    std::printf("tiny-own    %u jobs : %8.2f ms  %7.1f ns/job\n", JOB_COUNT, bestOwn * 1e3, own);
    std::printf("tiny-batch  %u jobs : %8.2f ms  %7.1f ns/job\n", JOB_COUNT, bestBatch * 1e3, batched);
    std::printf("ParallelFor %.0f chunks : %8.2f ms  %7.1f ns/chunk\n", chunks, bestFor * 1e3, perChunk);
    std::printf("fan-out/in  %u x %u jobs : %8.2f ms  %7.2f us/round\n", FAN_ROUNDS, FAN_JOBS, bestFan * 1e3, fan);
    if (runFib)
    {
        std::printf("fork-join fib(%u) : %8.2f ms  %7.1f ns/job\n", FIB_N, fibMs, fib);
    }
    else
    {
        std::printf("fork-join fib(%u) : skipped (SharedRing cannot run recursive fork-join)\n", FIB_N);
    }
    const jobs::JobStats stats = system.Stats();
    std::printf
    (
        "executed %llu stolen %llu steal-misses %llu inline-overflow %llu\n",
        static_cast<unsigned long long>(stats.m_Executed),
        static_cast<unsigned long long>(stats.m_Stolen),
        static_cast<unsigned long long>(stats.m_StealMisses),
        static_cast<unsigned long long>(stats.m_InlineOverflow)
    );
    // threads, queue, wake, pfor, tiny ns/job, tiny-own ns/job, tiny-batch ns/job, pfor ns/chunk, fan us/round,
    // fib ns/job, fib ms
    std::printf
    (
        "CSV,%u,%s,%s,%s,%.1f,%.1f,%.1f,%.1f,%.2f,%.1f,%.3f\n",
        workers + 1,
        queue,
        wake,
        pfor,
        tiny,
        own,
        batched,
        perChunk,
        fan,
        fib,
        fibMs
    );
    return 0;
}
