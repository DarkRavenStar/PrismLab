// Source/Core/Tests/LogConcurrencyTests.cpp
// Logging from many threads at once: LogTo and Log share no mutable state (each call formats into its own stack buffer and
// calls the sink), so every line reaches the sink whole and in its thread's order, and lines below the minimum level never
// reach it. The sink here keeps one record per thread, so the test itself adds no lock either.

#include <atomic>
#include <cstdio>
#include <cstring>
#include <thread>
#include <vector>

#include "doctest/doctest.h"

#include "Core/Log.h"

namespace
{
	constexpr u32 THREAD_COUNT = 8;
	constexpr u32 LINES_PER_THREAD = 20000;
	thread_local bool g_IsTestLogThread = false;

	// What one thread's lines looked like when they reached the sink.
	struct ThreadRecord
	{
		u32 m_LineCount = 0;
		u32 m_NextExpected = 0;
		u32 m_OutOfOrder = 0;
		u32 m_Malformed = 0;
		u32 m_BelowMinimum = 0;
	};

	struct ThreadRecords
	{
		ThreadRecord m_Threads[THREAD_COUNT];
		std::atomic<u32> m_UnknownThread{ 0 };
	};

	// Lines are "thread <t> line <n> <padding>": the sink parses them back and checks the number and the padding.
	constexpr char PADDING[] = "abcdefghijklmnopqrstuvwxyz0123456789";

	void RecordSink(void* userData, core::LogLevel level, const char* message)
	{
		if (!g_IsTestLogThread)
		{
			return;
		}

		ThreadRecords& records = *static_cast<ThreadRecords*>(userData);
		u32 thread = 0;
		u32 line = 0;
		char padding[sizeof(PADDING)] = {};

		if (std::sscanf(message, "thread %u line %u %36s", &thread, &line, padding) != 3 ||
			thread >= THREAD_COUNT)
		{
			records.m_UnknownThread.fetch_add(1, std::memory_order_relaxed);

			return;
		}

		ThreadRecord& record = records.m_Threads[thread]; // only thread `thread` writes here
		++record.m_LineCount;
		record.m_Malformed += std::strcmp(padding, PADDING) != 0 ? 1u : 0u;
		record.m_BelowMinimum += level < core::LogLevel::INFO ? 1u : 0u;
		record.m_OutOfOrder += line != record.m_NextExpected ? 1u : 0u;
		record.m_NextExpected = line + 1;
	}

	void CheckRecords(const ThreadRecords& records)
	{
		CHECK(records.m_UnknownThread.load() == 0);

		for (const ThreadRecord& record : records.m_Threads)
		{
			CHECK(record.m_LineCount == LINES_PER_THREAD);
			CHECK(record.m_OutOfOrder == 0);
			CHECK(record.m_Malformed == 0);
			CHECK(record.m_BelowMinimum == 0);
		}
	}

	// Puts the process-wide sink and minimum level back when the test ends, also when a check ends it early.
	struct DefaultLogRestorer
	{
		~DefaultLogRestorer()
		{
			core::SetLogSink(m_PreviousSink, m_PreviousUserData);
			core::SetMinimumLogLevel(m_PreviousMinimum);
		}

		core::LogLevel m_PreviousMinimum = core::GetMinimumLogLevel();
		core::LogSink m_PreviousSink = core::DefaultLogContext().m_Sink;
		void* m_PreviousUserData = core::DefaultLogContext().m_SinkUserData;
	};
} // namespace

TEST_CASE("LogToFromManyThreadsDeliversEveryLineWhole")
{
	ThreadRecords records;
	core::LogContext context;
	core::SetMinimumLogLevel(context, core::LogLevel::INFO);
	core::SetLogSink(context, RecordSink, &records);
	std::vector<std::thread> threads;

	for (u32 t = 0; t < THREAD_COUNT; ++t)
	{
		threads.emplace_back
		(
			[&context, t]
			{
				g_IsTestLogThread = true;

				for (u32 line = 0; line < LINES_PER_THREAD; ++line)
				{
					core::LogTo(context, core::LogLevel::INFO, "thread %u line %u %s", t, line, PADDING);
					// below the minimum
					core::LogTo(context, core::LogLevel::DEBUG, "thread %u filtered %u", t, line);
				}
			}
		);
	}

	for (std::thread& thread : threads)
	{
		thread.join();
	}

	CheckRecords(records);
}

TEST_CASE("DefaultLogFromManyThreadsDeliversEveryLineWhole")
{
	// The process-wide context behind CORE_LOG_*: configured before the threads start, as Log.h asks.
	ThreadRecords records;
	const DefaultLogRestorer restorer;
	core::SetMinimumLogLevel(core::LogLevel::INFO);
	core::SetLogSink(RecordSink, &records);
	std::vector<std::thread> threads;

	for (u32 t = 0; t < THREAD_COUNT; ++t)
	{
		threads.emplace_back
		(
			[t]
			{
				g_IsTestLogThread = true;

				for (u32 line = 0; line < LINES_PER_THREAD; ++line)
				{
					CORE_LOG_WARNING("thread %u line %u %s", t, line, PADDING);
					CORE_LOG_TRACE("thread %u filtered %u", t, line);
				}
			}
		);
	}

	for (std::thread& thread : threads)
	{
		thread.join();
	}

	CheckRecords(records);
}
