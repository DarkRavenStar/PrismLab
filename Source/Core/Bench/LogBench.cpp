// Source/Core/Bench/LogBench.cpp
// Not a CTest test: how core::LogTo scales with the number of threads logging at once. With the default arguments every line
// goes to a sink that drops it, so the time is the formatting and whatever the threads contend on; `--stderr` uses the default
// sink (redirect stderr to a file or NUL). Run the Release build: engine_core_log_bench [--stderr] [lines per thread].
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>
#include <vector>

#include "Core/Log.h"

namespace
{
	constexpr u32 DEFAULT_LINES_PER_THREAD = 200000;
	constexpr u32 THREAD_COUNTS[] = { 1, 2, 4, 8, 16 };
	constexpr u32 REPEATS = 3; // the best of these is printed
	constexpr u32 FILTERED_CALLS = 10000000;
	constexpr f64 HALF = 0.5;

	thread_local volatile char t_LastCharacter = 0;

	void DropSink(void*, core::LogLevel, const char* message)
	{
		t_LastCharacter = message[0];
	}
} // namespace

int main(int argc, char** argv)
{
	bool usesStderr = false;
	u32 linesPerThread = DEFAULT_LINES_PER_THREAD;

	for (int i = 1; i < argc; ++i)
	{
		if (std::strcmp(argv[i], "--stderr") == 0)
		{
			usesStderr = true;
		}
		else
		{
			linesPerThread = static_cast<u32>(std::strtoul(argv[i], nullptr, 10));
		}
	}

	core::LogContext context;

	if (!usesStderr)
	{
		core::SetLogSink(context, DropSink, nullptr);
	}

	for (const u32 threadCount : THREAD_COUNTS)
	{
		f64 best = 1e30;

		for (u32 repeat = 0; repeat < REPEATS; ++repeat)
		{
			const auto start = std::chrono::steady_clock::now();
			std::vector<std::thread> threads;

			for (u32 t = 0; t < threadCount; ++t)
			{
				threads.emplace_back
				(
					[&context, t, linesPerThread]
					{
						for (u32 line = 0; line < linesPerThread; ++line)
						{
							core::LogTo
							(
								context,
								core::LogLevel::INFO,
								"thread %u line %u value %f",
								t,
								line,
								line * HALF
							);
						}
					}
				);
			}

			for (std::thread& thread : threads)
			{
				thread.join();
			}

			best = std::min
			(
				best,
				std::chrono::duration<f64, std::micro>(std::chrono::steady_clock::now() - start)
					.count()
			);
		}

		std::printf
		(
			"%2u threads x %u lines (%s): %.1f ms, %.0f ns per line per thread, %.0f lines per ms in all\n",
			threadCount,
			linesPerThread,
			usesStderr ? "default sink" : "dropping sink",
			best / 1000.0,
			best * 1000.0 / linesPerThread,
			threadCount * linesPerThread / (best / 1000.0)
		);
	}

	const auto start = std::chrono::steady_clock::now();

	for (u32 i = 0; i < FILTERED_CALLS; ++i)
	{
		core::LogTo(context, core::LogLevel::DEBUG, "filtered %u", i);
	}

	const f64 nanoseconds =
		std::chrono::duration<f64, std::nano>(std::chrono::steady_clock::now() - start).count();

	std::printf("below the minimum level: %.2f ns per call\n", nanoseconds / FILTERED_CALLS);

	return 0;
}
