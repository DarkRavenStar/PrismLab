// Source/Profile/Tests/ProfileTests.cpp
// Zone statistics (per-name summary, capacity, ending while other threads record) and the profiler macros with Tracy
// compiled in but not started. No test starts Tracy: that would open a listening socket, and tests open none.

#include <atomic>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <string>
#include <thread>
#include <vector>

#include "doctest/doctest.h"

#include "Platform/FileRead.h"
#include "Profile/Profile.h"

namespace
{
	std::string ReadFileContents(const char* path)
	{
		std::string text;

		if (std::FILE* file = std::fopen(path, "rb"))
		{
			char buffer[512];
			std::size_t readSize;

			while ((readSize = std::fread(buffer, 1, sizeof(buffer), file)) > 0)
			{
				text.append(buffer, readSize);
			}

			std::fclose(file);
		}

		return text;
	}

	void Work()
	{
		PROFILE_ZONE("Work");
	}

	// Threads that record zones in a loop while the main thread starts and ends collections.
	constexpr u32 RECORDING_THREAD_COUNT = 4;
	// Begin/End rounds while those threads record; enough to overlap with recording.
	constexpr u32 COLLECTION_ROUND_COUNT = 300;
	// Small, so the recorders also run into the full path.
	constexpr u32 SMALL_ZONE_CAPACITY = 64;
} // namespace

// Tracy is compiled in by default but started by hand: before StartProfiler every macro and zone type must leave Tracy
// alone (with TRACY_MANUAL_LIFETIME, touching it before the start dereferences a null profiler).
TEST_CASE("ProfileMacrosAreSafeWhileTracyIsStopped")
{
	CHECK(!profile::IsProfilerRunning());
	std::printf("Tracy compiled in: %s\n", profile::HAS_TRACY ? "yes" : "no");
	profile::SetThreadName("Profile test thread");
	{
		PROFILE_ZONE("Outer");
		PROFILE_ZONE("Second zone in the same scope");
		Work();
		const char* runtimeName = "Runtime name";
		profile::Zone runtimeZone(runtimeName);
		profile::TracyZone tracyOnlyZone(runtimeName);
		PROFILE_PLOT("Items", 12);
		PROFILE_FRAME();
	}
	profile::StopProfiler(); // not running: nothing to do
	CHECK(!profile::IsProfilerRunning());
}

TEST_CASE("ProfileDropsWhenFullAndIdleIsFree")
{
	{
		PROFILE_ZONE("NotRecorded"); // not collecting: nothing happens
	}
	CHECK(!profile::EndZoneStatistics());
	REQUIRE(profile::BeginZoneStatistics(2));
	CHECK(profile::IsCollectingZoneStatistics());
	CHECK(!profile::BeginZoneStatistics(2)); // already collecting

	for (int i = 0; i < 5; ++i)
	{
		PROFILE_ZONE("Spin");
	}

	CHECK(profile::DroppedZoneCount() == 3);
	CHECK(profile::EndZoneStatistics());
	CHECK(!profile::IsCollectingZoneStatistics());
}

// Known durations in, exact numbers out; the same name in a second array must merge with the first.
TEST_CASE("ProfileSummarizesZonesPerName")
{
	REQUIRE(profile::BeginZoneStatistics(256));
	constexpr u64 SHORT_DURATIONS[] = { 7, 1, 3, 9, 5 };

	for (u64 duration : SHORT_DURATIONS)
	{
		profile::RecordZone("Short", 100, duration);
	}

	profile::RecordZone("Long", 100, 1000);
	profile::RecordZone("Long", 100, 2000);
	static const char anotherShortName[] = "Short";
	profile::RecordZone(anotherShortName, 100, 11);
	PROFILE_PLOT("NotAZone", 3);
	PROFILE_FRAME();

	profile::ZoneSummary lines[4];
	const u32 nameCount = profile::SummarizeZones(lines, 4);
	REQUIRE(nameCount == 2);
	CHECK(std::strcmp(lines[0].m_Name, "Long") == 0); // most total time first
	CHECK(lines[0].m_Count == 2);
	CHECK(lines[0].m_TotalMicroseconds == 3000);
	CHECK(lines[0].m_MinMicroseconds == 1000);
	CHECK(lines[0].m_MaxMicroseconds == 2000);
	CHECK(lines[0].m_MedianMicroseconds == 1000); // lower middle of an even count
	CHECK(lines[0].m_P99Microseconds == 2000);
	CHECK(std::strcmp(lines[1].m_Name, "Short") == 0);
	CHECK(lines[1].m_Count == 6);
	CHECK(lines[1].m_TotalMicroseconds == 36);
	CHECK(lines[1].m_MinMicroseconds == 1);
	CHECK(lines[1].m_MedianMicroseconds == 5);
	CHECK(lines[1].m_P99Microseconds == 11);
	CHECK(lines[1].m_MaxMicroseconds == 11);

	profile::ZoneSummary oneLine;
	CHECK(profile::SummarizeZones(&oneLine, 1) == 2); // the count of names, not of lines filled
	CHECK(std::strcmp(oneLine.m_Name, "Long") == 0);
	CHECK(profile::SummarizeZones(nullptr, 0) == 2);

	const char* summaryPath = "engine_profile_test_summary.txt";
	REQUIRE(profile::WriteZoneSummary(summaryPath));

	// A UTF-8 path with non-ASCII characters is opened by its wide form on Windows, not through the ANSI code page.
	const std::u8string accentedPath = u8"engine_profile_test_summary_\u00fc\u00e9.txt";
	const char* accentedSummaryPath = reinterpret_cast<const char*>(accentedPath.c_str());
	REQUIRE(profile::WriteZoneSummary(accentedSummaryPath));
	std::string accentedTable;
	CHECK(platform::ReadWholeFile(accentedSummaryPath, accentedTable) == platform::PlatformStatus::OK);
	std::filesystem::remove(std::filesystem::path(accentedPath));
	CHECK(accentedTable.find("Long\t2\t3000\t1000\t1000\t2000\t2000\n") != std::string::npos);

	REQUIRE(profile::EndZoneStatistics());
	const std::string table = ReadFileContents(summaryPath);
	std::remove(summaryPath);
	CHECK(table.find("Long\t2\t3000\t1000\t1000\t2000\t2000\n") != std::string::npos);
	CHECK(table.find("Short\t6\t36\t1\t5\t11\t11\n") != std::string::npos);
	CHECK(table.find("NotAZone") == std::string::npos);
	CHECK(profile::SummarizeZones(nullptr, 0) == 0); // not collecting any more
	CHECK(!profile::WriteZoneSummary(summaryPath));
}

// A zone name is written whole, whatever its length, with the numbers after it. This name is longer than 384 bytes, so a
// fixed 384-byte row buffer would cut it.
TEST_CASE("ProfileSummaryKeepsVeryLongZoneNames")
{
	constexpr u32 LONG_NAME_LENGTH = 600;
	constexpr u64 LONG_DURATION = 500;
	constexpr u64 SHORT_DURATION = 4;
	// The profiler keeps the pointer, not a copy: the string outlives the collection.
	const std::string longName(LONG_NAME_LENGTH, 'n');
	const std::string longNameEndMarked = longName.substr(0, LONG_NAME_LENGTH - 1) + "Z";

	REQUIRE(profile::BeginZoneStatistics(16));
	profile::RecordZone(longName.c_str(), 1, LONG_DURATION);
	profile::RecordZone(longNameEndMarked.c_str(), 1, SHORT_DURATION);
	profile::RecordZone("Short", 1, SHORT_DURATION);

	const char* summaryPath = "engine_profile_test_long_names.txt";
	REQUIRE(profile::WriteZoneSummary(summaryPath));
	REQUIRE(profile::EndZoneStatistics());
	const std::string table = ReadFileContents(summaryPath);
	std::remove(summaryPath);

	// The whole name, then its own numbers: a cut name would lose the tail and the tab that follows it.
	CHECK(table.find("\n" + longName + "\t1\t500\t500\t500\t500\t500\n") != std::string::npos);
	CHECK(table.find("\n" + longNameEndMarked + "\t1\t4\t4\t4\t4\t4\n") != std::string::npos);
	CHECK(table.find("\nShort\t1\t4\t4\t4\t4\t4\n") != std::string::npos);
}

// A long session records more zones than there is memory for: the table then says that it covers only the start.
TEST_CASE("ProfileSummaryNamesTheZonesItDoesNotCover")
{
	constexpr u32 CAPACITY = 4;
	constexpr u32 LOST_COUNT = 3;
	REQUIRE(profile::BeginZoneStatistics(CAPACITY));

	for (u32 zone = 0; zone < CAPACITY; ++zone)
	{
		profile::RecordZone("Kept", 1, 2);
	}

	const char* summaryPath = "engine_profile_test_lost_zones.txt";
	REQUIRE(profile::WriteZoneSummary(summaryPath));
	const std::string complete = ReadFileContents(summaryPath);

	for (u32 zone = 0; zone < LOST_COUNT; ++zone)
	{
		profile::RecordZone("Lost", 1, 2);
	}

	REQUIRE(profile::WriteZoneSummary(summaryPath));
	REQUIRE(profile::EndZoneStatistics());
	const std::string cut = ReadFileContents(summaryPath);
	std::remove(summaryPath);

	CHECK(complete.find("not recorded") == std::string::npos);
	CHECK(cut.find("(later zones, not recorded: the memory for zones was full)\t3\t0\t0\t0\t0\t0\n") != std::string::npos);
}

// A summary taken while other threads record never counts a zone whose name is stored but whose duration is not. If the
// recorder stored the name first, this test would fail only when a read falls between the two writes; a thread sanitizer
// run finds it every time.
TEST_CASE("ProfileSummarizesOnlyWholeZonesWhileThreadsRecord")
{
	constexpr u32 CAPACITY = 1u << 14;
	constexpr u64 DURATION = 7;
	REQUIRE(profile::BeginZoneStatistics(CAPACITY));
	std::atomic<u32> finishedCount{ 0 };
	std::vector<std::thread> recorders;

	for (u32 i = 0; i < RECORDING_THREAD_COUNT; ++i)
	{
		recorders.emplace_back
		(
			[&finishedCount]
			{
				for (u32 zone = 0; zone < CAPACITY / RECORDING_THREAD_COUNT; ++zone)
				{
					profile::RecordZone("Whole", 1, DURATION);
				}

				finishedCount.fetch_add(1);
			}
		);
	}

	u32 partialSummaryCount = 0;

	while (finishedCount.load() < RECORDING_THREAD_COUNT)
	{
		profile::ZoneSummary line;

		if (profile::SummarizeZones(&line, 1) == 1 &&
			(line.m_MinMicroseconds != DURATION || line.m_MaxMicroseconds != DURATION))
		{
			++partialSummaryCount;
		}
	}

	for (std::thread& recorder : recorders)
	{
		recorder.join();
	}

	CHECK(partialSummaryCount == 0);
	profile::ZoneSummary line;
	CHECK(profile::SummarizeZones(&line, 1) == 1);
	CHECK(line.m_Count == CAPACITY);
	CHECK(profile::EndZoneStatistics());
}

// Ending a collection while other threads record must not free the array under a write in progress: EndZoneStatistics
// waits for recorders that already saw the switch on.
TEST_CASE("ProfileEndsWhileOtherThreadsRecord")
{
	std::atomic<bool> shouldStop{ false };
	std::atomic<u64> recordedCount{ 0 };
	std::vector<std::thread> recorders;

	for (u32 i = 0; i < RECORDING_THREAD_COUNT; ++i)
	{
		recorders.emplace_back
		(
			[&shouldStop, &recordedCount]
			{
				while (!shouldStop.load(std::memory_order_relaxed))
				{
					profile::RecordZone("Recorder", 1, 1);
					recordedCount.fetch_add(1, std::memory_order_relaxed);
				}
			}
		);
	}

	// Every recorder is running before the first round, so the rounds really overlap with recording.
	while (recordedCount.load(std::memory_order_relaxed) < RECORDING_THREAD_COUNT)
	{
		std::this_thread::yield();
	}

	u32 completedRoundCount = 0;

	for (u32 round = 0; round < COLLECTION_ROUND_COUNT; ++round)
	{
		if (profile::BeginZoneStatistics(SMALL_ZONE_CAPACITY))
		{
			std::this_thread::yield();
			completedRoundCount += profile::EndZoneStatistics() ? 1u : 0u;
		}
	}

	shouldStop.store(true);

	for (std::thread& recorder : recorders)
	{
		recorder.join();
	}

	CHECK(completedRoundCount == COLLECTION_ROUND_COUNT);
	CHECK(!profile::IsCollectingZoneStatistics());
}
