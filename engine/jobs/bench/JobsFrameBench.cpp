// engine/jobs/bench/JobsFrameBench.cpp
// Frame-shaped workloads for JobWaitType::HELP against JobWaitType::SUSPEND_FIBER: latency and stack, not throughput
// of tiny jobs (that is jobs_bench). Prints Markdown tables for engine/jobs/BENCHMARKS.md ("Frame-shaped work").
// Paradigm: DOD. A plain measuring program: plain structs, free functions, no classes of its own.
// Usage: engine_jobs_frame_bench [--threads 2,4,8,...] [--frames N] [--rounds N]
//   frame      one main job per frame fans out long jobs (0.5 to 2 ms) and short jobs (5 to 50 us); every long job
//              forks children (one nested long job and short ones) and waits for them, 2 to 4 levels deep.
//              Reported: frame time (median, 99th, 99.9th percentile), wait-to-resume latency of the waits inside
//              the long jobs (99th percentile and worst), peak stack in use by a job, and jobs per second.
//   inversion  one parent per four threads forks four 50 us children, works 100 us, then waits. Idle threads take
//              the children, and each child first queues an unrelated 2 ms job on its own thread's deque. The waiting
//              parent, its own deque empty, finds those: with HELP it runs one on its stack and returns from Wait only
//              after it, although its children ended long before. Reported: the parents' wait-to-resume latency
//              (median, 99th percentile, worst).
// Wait-to-resume latency = the time from the moment the last child of a wait finished its body to the moment the
// Wait call returned in the parent. Job durations are spun on the clock, so they do not depend on the CPU speed.
// Peak stack: bytes between the base of the running stack and a local of the job body, the largest seen; Windows
// only (the thread information block, which fiber switches update), n/a elsewhere.
#if !JOBS_ENABLE_VARIANTS
#error "This benchmark compares the benchmark-only job methods: build with ENGINE_JOBS_ENABLE_VARIANTS=ON"
#endif

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#include "jobs/JobSystem.h"

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace
{
using Clock = std::chrono::steady_clock;

// The frame (see the header comment). Durations in microseconds.
constexpr u32 FRAME_LONG_JOB_COUNT = 8;
constexpr u32 FRAME_SHORT_JOB_COUNT = 64;
constexpr u32 LONG_JOB_MIN_MICROSECONDS = 500;
constexpr u32 LONG_JOB_MAX_MICROSECONDS = 2000;
constexpr u32 SHORT_JOB_MIN_MICROSECONDS = 5;
constexpr u32 SHORT_JOB_MAX_MICROSECONDS = 50;
constexpr u32 WAIT_MIN_DEPTH = 2;  // a long job's chain of nested waits is 2 to 4 levels deep
constexpr u32 WAIT_MAX_DEPTH = 4;
constexpr u32 SHORT_CHILDREN_PER_WAIT = 3;  // children of one wait besides its nested long job
constexpr u32 DEFAULT_FRAME_COUNT = 1000;
constexpr u32 WARMUP_FRAME_COUNT = 50;

// The inversion case.
constexpr u32 UNRELATED_JOB_MICROSECONDS = 2000;
constexpr u32 INVERSION_THREADS_PER_PARENT = 4;  // most threads are idle when the parents fork, so they steal children
constexpr u32 INVERSION_PARENT_OWN_MICROSECONDS = 100;  // the parent's own work between forking and waiting
constexpr u32 INVERSION_CHILD_COUNT = 4;
constexpr u32 INVERSION_CHILD_MICROSECONDS = 50;
constexpr u32 DEFAULT_ROUND_COUNT = 200;

// Room for every wait latency of one run; a run that would exceed it keeps the first ones.
constexpr u32 MAX_RECORDED_WAITS = 1u << 20;
constexpr u32 MAX_THREAD_COUNT = 64;

u64 NowNanoseconds()
{
    return static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now().time_since_epoch()).count());
}

// Burns the CPU for `microseconds` of wall time: a job of a given length on any machine.
void SpinFor(u32 microseconds)
{
    const u64 end = NowNanoseconds() + static_cast<u64>(microseconds) * 1000u;
    while (NowNanoseconds() < end)
    {
    }
}

// Deterministic per-job randomness: the same frame shape for both wait kinds.
u32 HashToRange(u32 seed, u32 low, u32 high)
{
    u32 x = seed * 2654435761u + 0x9E3779B9u;
    x ^= x >> 15;
    x *= 0x85EBCA6Bu;
    x ^= x >> 13;
    return low + x % (high - low + 1);
}

// Everything one run collects. Waits record into one preallocated array through an atomic index.
struct RunMetrics
{
    std::vector<u32> m_WaitLatencyNanoseconds = std::vector<u32>(MAX_RECORDED_WAITS);
    std::atomic<u32> m_WaitCount{ 0 };
    std::atomic<u64> m_PeakStackBytes{ 0 };
    std::atomic<u64> m_JobCount{ 0 };
};
RunMetrics* g_Metrics = nullptr;

void RecordStackUse()
{
#if defined(_WIN32)
    volatile unsigned char marker = 0;
    const NT_TIB* threadInformation = reinterpret_cast<const NT_TIB*>(NtCurrentTeb());
    const u64 used = reinterpret_cast<std::uintptr_t>(threadInformation->StackBase) -
                     reinterpret_cast<std::uintptr_t>(&marker);
    u64 peak = g_Metrics->m_PeakStackBytes.load(std::memory_order_relaxed);
    while (used > peak && !g_Metrics->m_PeakStackBytes.compare_exchange_weak(peak, used, std::memory_order_relaxed))
    {
    }
#endif
    g_Metrics->m_JobCount.fetch_add(1, std::memory_order_relaxed);
}

// One Wait and the moment its last child finished (children raise it to their own end time).
struct WaitPoint
{
    jobs::Counter m_Counter;
    std::atomic<u64> m_LastChildEndNanoseconds{ 0 };
};

void MarkChildEnd(WaitPoint* waitPoint)
{
    const u64 now = NowNanoseconds();
    u64 last = waitPoint->m_LastChildEndNanoseconds.load(std::memory_order_relaxed);
    while (now > last &&
           !waitPoint->m_LastChildEndNanoseconds.compare_exchange_weak(last, now, std::memory_order_relaxed))
    {
    }
}

void WaitAndRecord(jobs::JobSystem& system, WaitPoint& waitPoint)
{
    jobs::Wait(system, waitPoint.m_Counter);
    const u64 resumed = NowNanoseconds();
    const u64 lastEnd = waitPoint.m_LastChildEndNanoseconds.load(std::memory_order_relaxed);
    const u64 latency = resumed > lastEnd ? resumed - lastEnd : 0;
    const u32 slot = g_Metrics->m_WaitCount.fetch_add(1, std::memory_order_relaxed);
    if (slot < MAX_RECORDED_WAITS)
    {
        g_Metrics->m_WaitLatencyNanoseconds[slot] = latency > 0xFFFFFFFFu ? 0xFFFFFFFFu : static_cast<u32>(latency);
    }
}

void ShortJob(u32 microseconds, WaitPoint* parent)
{
    RecordStackUse();
    SpinFor(microseconds);
    if (parent != nullptr)
    {
        MarkChildEnd(parent);
    }
}

// A long job: half its work, then (above the last level) a wait on one nested long job and a few short ones, then
// the other half.
void LongJob(jobs::JobSystem& system, u32 seed, u32 depth, u32 maxDepth, u32 microseconds, WaitPoint* parent)
{
    RecordStackUse();
    SpinFor(microseconds / 2);
    if (depth < maxDepth)
    {
        WaitPoint waitPoint;
        const u32 nestedMicroseconds = microseconds / 2;
        jobs::Submit
        (
            system,
            "frame-nested-long",
            &waitPoint.m_Counter,
            [&system, &waitPoint, seed, depth, maxDepth, nestedMicroseconds]()
            {
                LongJob(system, seed * 31u + 7u, depth + 1, maxDepth, nestedMicroseconds, &waitPoint);
            }
        );
        for (u32 i = 0; i < SHORT_CHILDREN_PER_WAIT; ++i)
        {
            const u32 shortMicroseconds =
                HashToRange(seed * 131u + depth * 17u + i, SHORT_JOB_MIN_MICROSECONDS, SHORT_JOB_MAX_MICROSECONDS);
            WaitPoint* waitPointPointer = &waitPoint;
            jobs::Submit
            (
                system,
                "frame-child",
                &waitPoint.m_Counter,
                [shortMicroseconds, waitPointPointer]()
                {
                    ShortJob(shortMicroseconds, waitPointPointer);
                }
            );
        }
        WaitAndRecord(system, waitPoint);
    }
    SpinFor(microseconds - microseconds / 2);
    if (parent != nullptr)
    {
        MarkChildEnd(parent);
    }
}

// The frame's main job: fan out, wait (the frame's own wait is not one of the measured long-job waits).
void FrameMainJob(jobs::JobSystem& system, u32 frameIndex)
{
    RecordStackUse();
    jobs::Counter frameCounter;
    for (u32 i = 0; i < FRAME_LONG_JOB_COUNT; ++i)
    {
        const u32 seed = frameIndex * 977u + i;
        const u32 microseconds = HashToRange(seed, LONG_JOB_MIN_MICROSECONDS, LONG_JOB_MAX_MICROSECONDS);
        const u32 maxDepth = HashToRange(seed + 5u, WAIT_MIN_DEPTH, WAIT_MAX_DEPTH);
        jobs::Submit
        (
            system,
            "frame-long",
            &frameCounter,
            [&system, seed, maxDepth, microseconds]()
            {
                LongJob(system, seed, 1, maxDepth, microseconds, nullptr);
            }
        );
    }
    for (u32 i = 0; i < FRAME_SHORT_JOB_COUNT; ++i)
    {
        const u32 microseconds =
            HashToRange(frameIndex * 7919u + i, SHORT_JOB_MIN_MICROSECONDS, SHORT_JOB_MAX_MICROSECONDS);
        jobs::Submit
        (
            system,
            "frame-short",
            &frameCounter,
            [microseconds]()
            {
                ShortJob(microseconds, nullptr);
            }
        );
    }
    jobs::Wait(system, frameCounter);
}

double Percentile(std::vector<double>& values, double fraction)
{
    if (values.empty())
    {
        return 0.0;
    }
    std::sort(values.begin(), values.end());
    const size_t index = static_cast<size_t>(fraction * static_cast<double>(values.size() - 1) + 0.5);
    return values[std::min(index, values.size() - 1)];
}

std::vector<double> WaitLatenciesMicroseconds(const RunMetrics& metrics)
{
    const u32 count = std::min(metrics.m_WaitCount.load(), MAX_RECORDED_WAITS);
    std::vector<double> values(count);
    for (u32 i = 0; i < count; ++i)
    {
        values[i] = metrics.m_WaitLatencyNanoseconds[i] / 1000.0;
    }
    return values;
}

struct FrameResult
{
    double m_MedianFrameMilliseconds = 0;
    double m_P99FrameMilliseconds = 0;
    double m_P999FrameMilliseconds = 0;
    double m_P99WaitMicroseconds = 0;
    double m_WorstWaitMicroseconds = 0;
    double m_PeakStackKilobytes = 0;
    double m_JobsPerSecond = 0;
};

FrameResult RunFrames(u32 workerCount, jobs::JobWaitType waitType, u32 frameCount)
{
    RunMetrics metrics;
    g_Metrics = &metrics;
    jobs::JobSystem system({
        .m_WorkerThreadCount = workerCount,
        .m_WaitType = waitType,
        .m_BlockingThreadCount = 0,
        .m_ShouldRecordJobZones = false,
    });
    std::vector<double> frameMilliseconds;
    frameMilliseconds.reserve(frameCount);
    u64 measuredNanoseconds = 0;
    for (u32 frame = 0; frame < WARMUP_FRAME_COUNT + frameCount; ++frame)
    {
        if (frame == WARMUP_FRAME_COUNT)
        {
            metrics.m_WaitCount.store(0);
            metrics.m_JobCount.store(0);
            metrics.m_PeakStackBytes.store(0);
        }
        const u64 start = NowNanoseconds();
        jobs::Counter mainCounter;
        jobs::Submit
        (
            system,
            "frame-main",
            &mainCounter,
            [&system, frame]()
            {
                FrameMainJob(system, frame);
            }
        );
        jobs::Wait(system, mainCounter);
        const u64 elapsed = NowNanoseconds() - start;
        if (frame >= WARMUP_FRAME_COUNT)
        {
            frameMilliseconds.push_back(elapsed / 1e6);
            measuredNanoseconds += elapsed;
        }
    }
    std::vector<double> waits = WaitLatenciesMicroseconds(metrics);
    FrameResult result;
    result.m_MedianFrameMilliseconds = Percentile(frameMilliseconds, 0.5);
    result.m_P99FrameMilliseconds = Percentile(frameMilliseconds, 0.99);
    result.m_P999FrameMilliseconds = Percentile(frameMilliseconds, 0.999);
    result.m_P99WaitMicroseconds = Percentile(waits, 0.99);
    result.m_WorstWaitMicroseconds = waits.empty() ? 0.0 : *std::max_element(waits.begin(), waits.end());
    result.m_PeakStackKilobytes = metrics.m_PeakStackBytes.load() / 1024.0;
    result.m_JobsPerSecond = metrics.m_JobCount.load() / (measuredNanoseconds / 1e9);
    g_Metrics = nullptr;
    return result;
}

struct InversionResult
{
    double m_MedianWaitMicroseconds = 0;
    double m_P99WaitMicroseconds = 0;
    double m_WorstWaitMicroseconds = 0;
};

// How the unrelated long job of the inversion case is submitted.
enum class UnrelatedJobLane : u8
{
    ORDINARY,  // Submit: on the deque of the thread that made it, where a waiting parent can pick it up
    BACKGROUND,  // SubmitBackground: in the lane, which Wait does not take from
};

InversionResult RunInversion(u32 workerCount, jobs::JobWaitType waitType, u32 roundCount, UnrelatedJobLane lane)
{
    RunMetrics metrics;
    g_Metrics = &metrics;
    jobs::JobSystem system({
        .m_WorkerThreadCount = workerCount,
        .m_WaitType = waitType,
        .m_BlockingThreadCount = 0,
        .m_ShouldRecordJobZones = false,
    });
    const u32 threadCount = workerCount + 1;
    const u32 parentCount = std::max(1u, threadCount / INVERSION_THREADS_PER_PARENT);
    jobs::JobSystem* systemPointer = &system;
    for (u32 round = 0; round < roundCount; ++round)
    {
        jobs::Counter unrelated;
        jobs::Counter* unrelatedPointer = &unrelated;
        jobs::Counter parents;
        for (u32 i = 0; i < parentCount; ++i)
        {
            jobs::Submit
            (
                system,
                "parent",
                &parents,
                [systemPointer, unrelatedPointer, lane]()
                {
                    RecordStackUse();
                    WaitPoint waitPoint;
                    WaitPoint* waitPointPointer = &waitPoint;
                    for (u32 child = 0; child < INVERSION_CHILD_COUNT; ++child)
                    {
                        jobs::Submit
                        (
                            *systemPointer,
                            "parent-child",
                            &waitPoint.m_Counter,
                            [systemPointer, unrelatedPointer, waitPointPointer, lane]()
                            {
                                // Leaves unrelated long work on this (the thief's) deque, where a waiting parent
                                // with an empty deque of its own finds it, unless it went to the background lane.
                                const auto unrelatedBody = []()
                                {
                                    ShortJob(UNRELATED_JOB_MICROSECONDS, nullptr);
                                };
                                if (lane == UnrelatedJobLane::BACKGROUND)
                                {
                                    jobs::SubmitBackground(*systemPointer, "unrelated-long", unrelatedPointer, unrelatedBody);
                                }
                                else
                                {
                                    jobs::Submit(*systemPointer, "unrelated-long", unrelatedPointer, unrelatedBody);
                                }
                                ShortJob(INVERSION_CHILD_MICROSECONDS, waitPointPointer);
                            }
                        );
                    }
                    SpinFor(INVERSION_PARENT_OWN_MICROSECONDS);  // idle threads take the children meanwhile
                    WaitAndRecord(*systemPointer, waitPoint);
                }
            );
        }
        jobs::Wait(system, parents);
        jobs::Wait(system, unrelated);
    }
    std::vector<double> waits = WaitLatenciesMicroseconds(metrics);
    InversionResult result;
    result.m_MedianWaitMicroseconds = Percentile(waits, 0.5);
    result.m_P99WaitMicroseconds = Percentile(waits, 0.99);
    result.m_WorstWaitMicroseconds = waits.empty() ? 0.0 : *std::max_element(waits.begin(), waits.end());
    g_Metrics = nullptr;
    return result;
}

std::vector<u32> ParseThreadCounts(const char* text)
{
    std::vector<u32> counts;
    while (*text != '\0')
    {
        counts.push_back(static_cast<u32>(std::strtoul(text, const_cast<char**>(&text), 10)));
        if (*text == ',')
        {
            ++text;
        }
    }
    return counts;
}
}  // namespace

int main(int argc, char** argv)
{
    std::vector<u32> threadCounts = { 2, 4, 8, 12, 16, 20, 24, 28 };
    u32 frameCount = DEFAULT_FRAME_COUNT;
    u32 roundCount = DEFAULT_ROUND_COUNT;
    for (int i = 1; i + 1 < argc; i += 2)
    {
        if (!std::strcmp(argv[i], "--threads"))
        {
            threadCounts = ParseThreadCounts(argv[i + 1]);
        }
        else if (!std::strcmp(argv[i], "--frames"))
        {
            frameCount = static_cast<u32>(std::atoi(argv[i + 1]));
        }
        else if (!std::strcmp(argv[i], "--rounds"))
        {
            roundCount = static_cast<u32>(std::atoi(argv[i + 1]));
        }
    }
    const jobs::JobWaitType waitTypes[] = { jobs::JobWaitType::HELP, jobs::JobWaitType::SUSPEND_FIBER };
    const char* waitNames[] = { "HELP", "SUSPEND_FIBER" };
    std::printf("### Frame: %u frames per cell after %u warm-up frames\n\n", frameCount, WARMUP_FRAME_COUNT);
    std::printf
    (
        "| Threads | Wait | median (ms) | p99 (ms) | p99.9 (ms) | wait p99 (us) | wait worst (us) | peak stack (KB) | "
        "jobs/s |\n|---|---|---|---|---|---|---|---|---|\n"
    );
    for (u32 threads : threadCounts)
    {
        if (threads < 2 || threads > MAX_THREAD_COUNT)
        {
            continue;
        }
        for (u32 k = 0; k < 2; ++k)
        {
            const FrameResult r = RunFrames(threads - 1, waitTypes[k], frameCount);
            std::printf
            (
                "| %u | %s | %.2f | %.2f | %.2f | %.0f | %.0f | %.1f | %.0f |\n",
                threads,
                waitNames[k],
                r.m_MedianFrameMilliseconds,
                r.m_P99FrameMilliseconds,
                r.m_P999FrameMilliseconds,
                r.m_P99WaitMicroseconds,
                r.m_WorstWaitMicroseconds,
                r.m_PeakStackKilobytes,
                r.m_JobsPerSecond
            );
            std::fflush(stdout);
        }
    }
    std::printf("\n### Latency inversion: %u rounds per cell\n\n", roundCount);
    std::printf("| Threads | Wait | wait median (us) | wait p99 (us) | wait worst (us) |\n|---|---|---|---|---|\n");
    for (u32 threads : threadCounts)
    {
        if (threads < 2 || threads > MAX_THREAD_COUNT)
        {
            continue;
        }
        for (u32 k = 0; k < 2; ++k)
        {
            const InversionResult r = RunInversion(threads - 1, waitTypes[k], roundCount, UnrelatedJobLane::ORDINARY);
            std::printf
            (
                "| %u | %s | %.0f | %.0f | %.0f |\n",
                threads,
                waitNames[k],
                r.m_MedianWaitMicroseconds,
                r.m_P99WaitMicroseconds,
                r.m_WorstWaitMicroseconds
            );
            std::fflush(stdout);
        }
        const InversionResult lane = RunInversion
        (
            threads - 1,
            jobs::JobWaitType::HELP,
            roundCount,
            UnrelatedJobLane::BACKGROUND
        );
        std::printf
        (
            "| %u | HELP, background lane | %.0f | %.0f | %.0f |\n",
            threads,
            lane.m_MedianWaitMicroseconds,
            lane.m_P99WaitMicroseconds,
            lane.m_WorstWaitMicroseconds
        );
        std::fflush(stdout);
    }
    return 0;
}
