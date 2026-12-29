// Source/Jobs/Bench/JobsBurstBench.cpp
// Burst latency of the job system: submit N tiny jobs, Wait, repeat, with an idle gap between rounds.
//
// What it exposes:
//   - Sleep and wake-up cost.
//   - After a long gap the workers sleep, so the first jobs of the next burst pay the wake-up.
//
// Usage:
//   - EngineJobsBurstBench [workers] [rounds]
//   - It prints p50 / p99 / max of the round time (submit + Wait) in microseconds.
//   - Exit code: 0 on success, 1 for a bad argument or when the jobs left a zero checksum (none ran).
//
// Why it exists:
//   - JobsBench keeps the workers fed, so it never shows the cost of waking sleeping workers.
//   - This one varies burst size (1, 8, 64 jobs) and the idle gap between rounds (0, 50, 1000 us).
//   - That covers polling, just-asleep and fully asleep workers.
//
// Numbers:
//   - Its numbers for the wake-up handshake (m_IsWakePending) are in Docs/Modules/Jobs.md.
//     See "Wake-up cost: burst latency" there.

#if !JOBS_ENABLE_VARIANTS
#error "This benchmark compares the benchmark-only job methods: build with ENGINE_JOBS_ENABLE_VARIANTS=ON"
#endif

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <vector>

#include "Jobs/JobSystem.h"

namespace
{
	using Clock = std::chrono::steady_clock;

	constexpr u32 DEFAULT_WORKER_COUNT = 8;
	// Upper bound for the workers argument: a typo such as a huge number must not start billions of threads.
	constexpr u32 MAXIMUM_WORKER_COUNT = 256;
	constexpr u32 DEFAULT_ROUND_COUNT = 2000;
	constexpr u32 WARMUP_ROUND_COUNT = 50;
	constexpr u32 BURST_JOB_COUNTS[] = { 1, 8, 64 };
	constexpr u32 GAP_MICROSECONDS[] = { 0, 50, 1000 };
	// Work per job: a few dozen ALU operations, about 20 ns, so the burst cost is scheduling, not work.
	constexpr u32 JOB_SPIN_ITERATIONS = 16;

	double MicrosecondsSince(Clock::time_point start)
	{
		return std::chrono::duration<double, std::micro>(Clock::now() - start).count();
	}

	// Busy gap, not sleep_for: Windows sleeps in 1 to 15 ms steps, which would hide the 50 us case.
	void SpinForMicroseconds(u32 microseconds)
	{
		if (microseconds == 0)
		{
			return;
		}

		const auto start = Clock::now();

		while (MicrosecondsSince(start) < static_cast<double>(microseconds))
		{
		}
	}

	double Percentile(std::vector<double>& sorted, double fraction)
	{
		const size_t index = static_cast<size_t>(fraction * static_cast<double>(sorted.size() - 1));

		return sorted[index];
	}

	// True and `workerCount` set for a whole number from 0 (inline mode) to MAXIMUM_WORKER_COUNT; else refused.
	bool ParseWorkerCount(const char* text, u32& workerCount)
	{
		char* end = nullptr;
		const long value = std::strtol(text, &end, 10);

		if (end == text || *end != '\0' || value < 0 || value > static_cast<long>(MAXIMUM_WORKER_COUNT))
		{
			return false;
		}

		workerCount = static_cast<u32>(value);

		return true;
	}
} // namespace

int main(int argc, char** argv)
{
	u32 workerCount = DEFAULT_WORKER_COUNT;

	if (argc > 1 && !ParseWorkerCount(argv[1], workerCount))
	{
		std::printf("usage: EngineJobsBurstBench [workers 0 to %u] [rounds above 0]\n", MAXIMUM_WORKER_COUNT);

		return 1;
	}

	const int requestedRoundCount = argc > 2 ? std::atoi(argv[2]) : static_cast<int>(DEFAULT_ROUND_COUNT);

	if (requestedRoundCount <= 0)
	{
		std::printf("usage: EngineJobsBurstBench [workers] [rounds above 0]\n");

		return 1;
	}

	const u32 roundCount = static_cast<u32>(requestedRoundCount);
	std::printf("EngineJobsBurstBench workers=%u rounds=%u (round = submit N tiny jobs + Wait, us)\n", workerCount, roundCount);

	std::printf("%6s %8s %9s %9s %9s %9s\n", "jobs", "gap_us", "p50", "p90", "p99", "max");
	jobs::JobSystem system(workerCount);
	std::atomic<u64> sink{ 0 };

	for (u32 burstJobCount : BURST_JOB_COUNTS)
	{
		for (u32 gapMicroseconds : GAP_MICROSECONDS)
		{
			std::vector<double> samples;
			samples.reserve(roundCount);

			for (u32 roundIndex = 0; roundIndex < roundCount + WARMUP_ROUND_COUNT; ++roundIndex)
			{
				const auto start = Clock::now();
				jobs::Counter counter;

				for (u32 i = 0; i < burstJobCount; ++i)
				{
					jobs::Submit
					(
						system,
						"tiny",
						&counter,
						[&sink]()
						{
							u64 state = 1;

							for (u32 k = 0; k < JOB_SPIN_ITERATIONS; ++k)
							{
								state = state * 6364136223846793005ull + 1442695040888963407ull;
							}

							sink.fetch_add(state, std::memory_order_relaxed);
						}
					);
				}

				jobs::Wait(system, counter);
				const double roundMicroseconds = MicrosecondsSince(start);

				if (roundIndex >= WARMUP_ROUND_COUNT)
				{
					samples.push_back(roundMicroseconds);
				}

				SpinForMicroseconds(gapMicroseconds);
			}

			std::sort(samples.begin(), samples.end());
			std::printf
			(
				"%6u %8u %9.1f %9.1f %9.1f %9.1f\n",
				burstJobCount,
				gapMicroseconds,
				Percentile(samples, 0.50),
				Percentile(samples, 0.90),
				Percentile(samples, 0.99),
				samples.back()
			);
		}
	}

	return sink.load() == 0 ? 1 : 0;
}
