// Source/Jobs/Bench/FalseSharingBench.cpp
// What two threads cost each other when their counters share a cache line.
//   - Every thread does N relaxed fetch_add on its own 8-byte counter.
//   - The counters of neighbouring threads lie `spacing` bytes apart.
//
// Usage: EngineJobsFalseSharingBench [--threads 2,4,8] [--spacing 8,64,128] [--increments N] [--repeat N] [--stride K]
//        [--no-pin]
//
// Output, one row per thread count:
//   - Nanoseconds per increment for every spacing: the wall time of the slowest thread over N, best of --repeat runs.
//   - The ratio of the first spacing to the second (8 bytes apart over 64 bytes apart by default).
//
// Options:
//   - --spacing takes multiples of 8 bytes, 8 or more.
//     A counter is one 8-byte atomic: a smaller step would overlap the counters.
//
// Where --stride K puts the threads:
//   - --stride K pins thread i to logical processor i * K.
//   - A K is refused when the largest thread count needs more logical processors than the machine has.
//   - The default 2 puts the threads on distinct physical cores where hyper-thread siblings are numbered next to each other.
//     That is the Windows numbering.
//   - Where the siblings are numbered half the processor count apart (usual on Linux with Intel CPUs), look at "pinned".
//     There every K gives distinct cores while i * K stays below that half.
//   - --no-pin leaves the placement to the operating system.
//
// Pinning:
//   - It moves only this process's own threads and works on Windows and Linux.
//   - A pin the system refuses (a restricted process affinity, a processor that does not exist) is counted.
//   - The "pinned" column shows how many threads of the worst run were pinned.
//   - The table understates contention when it is lower than the thread count.
//
// Exit code: 0 on success, 1 for a bad argument or when a counter ended with the wrong total.
//
// Why it exists:
//   - The job system keeps every per-thread record on its own cache line.
//   - JobQueue, JobThreadStats and FiberThread are aligned to jobs::CACHE_LINE_BYTES.
//   - This is the measurement behind that rule.
//   - The table "Per-thread records" in Docs/Benchmarks/Jobs.md quotes 2.8, 7.5 and 10 times.
//     Those are for 2, 4 and 8 threads sharing a line. This program reproduces it.
//   - The 128-byte column asks whether a pair of lines (the adjacent-line prefetcher) matters: the job system uses 64.

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <new>
#include <thread>
#include <vector>

#include "Jobs/JobSystem.h"

#if defined(_WIN32)
#if !defined(WIN32_LEAN_AND_MEAN)
#define WIN32_LEAN_AND_MEAN
#endif
#if !defined(NOMINMAX)
#define NOMINMAX
#endif
#include <windows.h>
#elif defined(__linux__)
#include <pthread.h>
#include <sched.h>
#endif

namespace
{
	using Clock = std::chrono::steady_clock;

	constexpr u32 DEFAULT_THREAD_COUNTS[] = { 2, 4, 8 };
	constexpr u32 DEFAULT_SPACINGS[] = { 8, 64, 128 };
	constexpr u64 DEFAULT_INCREMENTS = 20'000'000; // per thread, as the table in Docs/Benchmarks/Jobs.md
	constexpr u32 DEFAULT_REPEAT = 5;
	constexpr u32 MAXIMUM_REPEAT = 50;
	constexpr u32 DEFAULT_STRIDE = 2;
	constexpr u32 MAXIMUM_THREAD_COUNT = 64;
	constexpr u32 MAXIMUM_SPACING = 4096;
	constexpr u32 SPACING_UNIT_BYTES = sizeof(std::atomic<u64>); // counters are 8-byte atomics: a spacing is a multiple of this
	constexpr size_t BUFFER_ALIGNMENT = 256; // a multiple of every spacing's pair of lines, so thread 0 starts a fresh line
	// storage = the counters plus BUFFER_ALIGNMENT bytes below them and, after the rounding of the start, more than one line
	// above
	constexpr size_t BUFFER_SPARE_COUNT = 3;
	constexpr f64 NANOSECONDS_PER_SECOND = 1.0e9;
	constexpr size_t MAXIMUM_LIST_ENTRIES = 16;

	struct Options
	{
		std::vector<u32> m_ThreadCounts{ std::begin(DEFAULT_THREAD_COUNTS), std::end(DEFAULT_THREAD_COUNTS) };
		std::vector<u32> m_Spacings{ std::begin(DEFAULT_SPACINGS), std::end(DEFAULT_SPACINGS) };
		u64 m_Increments = DEFAULT_INCREMENTS;
		u32 m_Repeat = DEFAULT_REPEAT;
		u32 m_Stride = DEFAULT_STRIDE;
		bool m_ShouldPin = true;
	};

	bool PinCurrentThread(u32 logicalProcessor)
	{
#if defined(_WIN32)
		// one 64-bit group is enough for the machines this runs on; a higher processor number is left unpinned
		if (logicalProcessor >= 8 * sizeof(DWORD_PTR))
		{
			return false;
		}

		return SetThreadAffinityMask(GetCurrentThread(), static_cast<DWORD_PTR>(1) << logicalProcessor) != 0;
#elif defined(__linux__)
		// CPU_SET writes outside the set for a higher number than the set holds
		if (logicalProcessor >= CPU_SETSIZE)
		{
			return false;
		}

		cpu_set_t set;
		CPU_ZERO(&set);
		CPU_SET(logicalProcessor, &set);

		return pthread_setaffinity_np(pthread_self(), sizeof(set), &set) == 0;
#else
		MARK_UNUSED(logicalProcessor);

		return false;
#endif
	}

	bool IsPinningSupported()
	{
#if defined(_WIN32) || defined(__linux__)
		return true;
#else
		return false;
#endif
	}

	// A list of whole numbers from 1 to `maximum`, separated by commas; false for anything else.
	bool ParseList(const char* text, u32 maximum, std::vector<u32>& list)
	{
		list.clear();
		const char* cursor = text;

		while (*cursor != '\0')
		{
			char* end = nullptr;
			const unsigned long value = std::strtoul(cursor, &end, 10);

			if (end == cursor || value == 0 || value > maximum || list.size() >= MAXIMUM_LIST_ENTRIES)
			{
				return false;
			}

			list.push_back(static_cast<u32>(value));
			cursor = end;

			if (*cursor == ',')
			{
				++cursor;

				if (*cursor == '\0')
				{
					return false; // a trailing comma
				}
			}
			else if (*cursor != '\0')
			{
				return false;
			}
		}

		return !list.empty();
	}

	bool ParseNumber(const char* text, u64 maximum, u64& value)
	{
		char* end = nullptr;
		const unsigned long long parsed = std::strtoull(text, &end, 10);

		if (end == text || *end != '\0' || parsed == 0 || parsed > maximum)
		{
			return false;
		}

		value = parsed;

		return true;
	}

	struct RunResult
	{
		f64 m_Nanoseconds = 0.0; // the slowest thread; negative when a total is wrong
		u32 m_PinnedCount = 0; // threads whose pin the system accepted
	};

	// The wall time in nanoseconds of the slowest of `threadCount` threads, each adding `increments` times to its counter,
	// counters `spacing` bytes apart, and how many of them were pinned; checks every final total.
	RunResult RunOnce(const Options& options, u32 threadCount, u32 spacing)
	{
		// the counters start on a 256-byte boundary with at least 256 spare bytes below them and more than a line above the
		// last: no neighbour outside the test shares a line with a counter
		std::vector<u8> storage(static_cast<size_t>(threadCount) * spacing + BUFFER_SPARE_COUNT * BUFFER_ALIGNMENT);
		const size_t address = reinterpret_cast<size_t>(storage.data());
		u8* base = storage.data() + (BUFFER_ALIGNMENT - address % BUFFER_ALIGNMENT) % BUFFER_ALIGNMENT + BUFFER_ALIGNMENT;
		std::vector<std::atomic<u64>*> counters(threadCount);

		for (u32 thread = 0; thread < threadCount; ++thread)
		{
			counters[thread] = new (base + static_cast<size_t>(thread) * spacing) std::atomic<u64>(0);
		}

		std::atomic<u32> readyCount{ 0 };
		std::atomic<u32> pinnedCount{ 0 };
		std::atomic<bool> isGo{ false };
		std::vector<f64> nanoseconds(threadCount, 0.0);
		std::vector<std::thread> threads;

		for (u32 thread = 0; thread < threadCount; ++thread)
		{
			threads.emplace_back
			(
				[&, thread]()
				{
					if (options.m_ShouldPin && PinCurrentThread(thread * options.m_Stride))
					{
						pinnedCount.fetch_add(1, std::memory_order_relaxed);
					}

					std::atomic<u64>& counter = *counters[thread];
					readyCount.fetch_add(1, std::memory_order_acq_rel);

					while (!isGo.load(std::memory_order_acquire))
					{
					}

					const auto start = Clock::now();

					for (u64 i = 0; i < options.m_Increments; ++i)
					{
						counter.fetch_add(1, std::memory_order_relaxed);
					}

					nanoseconds[thread] = std::chrono::duration<f64>(Clock::now() - start).count() * NANOSECONDS_PER_SECOND;
				}
			);
		}

		while (readyCount.load(std::memory_order_acquire) != threadCount)
		{
		}

		isGo.store(true, std::memory_order_release);

		for (std::thread& thread : threads)
		{
			thread.join();
		}

		f64 slowest = 0.0;
		bool isTotalRight = true;

		for (u32 thread = 0; thread < threadCount; ++thread)
		{
			slowest = nanoseconds[thread] > slowest ? nanoseconds[thread] : slowest;
			isTotalRight = isTotalRight && counters[thread]->load(std::memory_order_relaxed) == options.m_Increments;
		}

		return { .m_Nanoseconds = isTotalRight ? slowest : -1.0, .m_PinnedCount = pinnedCount.load(std::memory_order_relaxed) };
	}

	void PrintUsage()
	{
		std::fprintf
		(
			stderr,
			"usage: EngineJobsFalseSharingBench [--threads 2,4,8] [--spacing 8,64,128] [--increments N] [--repeat N] "
			"[--stride K] [--no-pin]\n"
		);
	}

	// False and a message on stderr when the options contradict each other or the machine: a spacing that is not a multiple
	// of the counter size, a stride that needs more logical processors than exist.
	bool AreOptionsConsistent(const Options& options)
	{
		for (const u32 spacing : options.m_Spacings)
		{
			if (spacing < SPACING_UNIT_BYTES || spacing % SPACING_UNIT_BYTES != 0)
			{
				std::fprintf
				(
					stderr,
					"EngineJobsFalseSharingBench: --spacing %u: a counter is %u bytes, so a spacing is a multiple of "
					"%u, %u or more\n",
					spacing,
					SPACING_UNIT_BYTES,
					SPACING_UNIT_BYTES,
					SPACING_UNIT_BYTES
				);

				return false;
			}
		}

		const u32 processorCount = std::thread::hardware_concurrency(); // 0 when the system does not say
		u32 largestThreadCount = 0;

		for (const u32 threadCount : options.m_ThreadCounts)
		{
			largestThreadCount = threadCount > largestThreadCount ? threadCount : largestThreadCount;
		}

		const u64 neededProcessors = static_cast<u64>(largestThreadCount - 1) * options.m_Stride + 1;

		if (options.m_ShouldPin && processorCount != 0 && neededProcessors > processorCount)
		{
			std::fprintf
			(
				stderr,
				"EngineJobsFalseSharingBench: %u threads with --stride %u need %llu logical processors, this machine "
				"has %u: lower --stride or --threads, or pass --no-pin\n",
				largestThreadCount,
				options.m_Stride,
				static_cast<unsigned long long>(neededProcessors),
				processorCount
			);

			return false;
		}

		return true;
	}

	// False and a message on stderr when an argument is wrong.
	bool ParseArguments(int argc, char** argv, Options& options)
	{
		for (int i = 1; i < argc; ++i)
		{
			const char* name = argv[i];

			if (std::strcmp(name, "--no-pin") == 0)
			{
				options.m_ShouldPin = false;

				continue;
			}

			if (i + 1 >= argc)
			{
				std::fprintf(stderr, "EngineJobsFalseSharingBench: option %s needs a value\n", name);

				return false;
			}

			const char* value = argv[++i];
			u64 number = 0;
			bool isValid = false;

			if (std::strcmp(name, "--threads") == 0)
			{
				isValid = ParseList(value, MAXIMUM_THREAD_COUNT, options.m_ThreadCounts);
			}
			else if (std::strcmp(name, "--spacing") == 0)
			{
				isValid = ParseList(value, MAXIMUM_SPACING, options.m_Spacings);
			}
			else if (std::strcmp(name, "--increments") == 0)
			{
				isValid = ParseNumber(value, UINT64_MAX / 2, options.m_Increments);
			}
			else if (std::strcmp(name, "--repeat") == 0)
			{
				isValid = ParseNumber(value, MAXIMUM_REPEAT, number);
				options.m_Repeat = static_cast<u32>(number);
			}
			else if (std::strcmp(name, "--stride") == 0)
			{
				isValid = ParseNumber(value, MAXIMUM_THREAD_COUNT, number);
				options.m_Stride = static_cast<u32>(number);
			}

			if (!isValid)
			{
				std::fprintf(stderr, "EngineJobsFalseSharingBench: bad option or value: %s %s\n", name, value);
				PrintUsage();

				return false;
			}
		}

		if (!AreOptionsConsistent(options))
		{
			PrintUsage();

			return false;
		}

		return true;
	}
} // namespace

int main(int argc, char** argv)
{
	Options options;

	if (!ParseArguments(argc, argv, options))
	{
		return 1;
	}

	const bool isPinRequested = options.m_ShouldPin && IsPinningSupported();

	std::printf
	(
		"false sharing: %llu relaxed fetch_add per thread, best of %u, ns per increment; %s; cache line %u B\n",
		static_cast<unsigned long long>(options.m_Increments),
		options.m_Repeat,
		isPinRequested ? "pinning requested (see the pinned column)" : "threads not pinned",
		jobs::CACHE_LINE_BYTES
	);

	std::printf("%8s |", "threads");

	for (const u32 spacing : options.m_Spacings)
	{
		std::printf(" %6u B apart", spacing);
	}

	std::printf(" | pinned | ratio first/second\n");
	bool hasUnpinnedThreads = false;

	for (const u32 threadCount : options.m_ThreadCounts)
	{
		std::vector<f64> best(options.m_Spacings.size(), 0.0);
		u32 fewestPinned = threadCount; // of the worst run of this row

		for (size_t column = 0; column < options.m_Spacings.size(); ++column)
		{
			for (u32 repeat = 0; repeat < options.m_Repeat; ++repeat)
			{
				const RunResult run = RunOnce(options, threadCount, options.m_Spacings[column]);
				const f64 nanoseconds = run.m_Nanoseconds;
				fewestPinned = run.m_PinnedCount < fewestPinned ? run.m_PinnedCount : fewestPinned;

				if (nanoseconds < 0.0)
				{
					std::fprintf
					(
						stderr,
						"EngineJobsFalseSharingBench: WRONG RESULT (a counter total) at %u threads, %u B apart\n",
						threadCount,
						options.m_Spacings[column]
					);

					return 1;
				}

				best[column] = repeat == 0 || nanoseconds < best[column] ? nanoseconds : best[column];
			}
		}

		std::printf("%8u |", threadCount);

		for (const f64 nanoseconds : best)
		{
			std::printf(" %13.2f", nanoseconds / static_cast<f64>(options.m_Increments));
		}

		if (isPinRequested)
		{
			std::printf(" | %3u/%-2u", fewestPinned, threadCount);
			hasUnpinnedThreads = hasUnpinnedThreads || fewestPinned < threadCount;
		}
		else
		{
			std::printf(" | %6s", "-");
		}

		if (best.size() >= 2 && best[1] > 0.0)
		{
			std::printf(" | %6.1fx\n", best[0] / best[1]);
		}
		else
		{
			std::printf(" |\n");
		}
	}

	if (hasUnpinnedThreads)
	{
		std::printf
		(
			"warning: the system refused some pins (a restricted process affinity or a missing processor); those threads "
			"floated, so the table can understate the cost of sharing a line\n"
		);
	}

	return 0;
}
