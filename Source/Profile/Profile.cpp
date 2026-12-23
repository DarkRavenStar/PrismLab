// Source/Profile/Profile.cpp
// Tracy start and stop, and the zone statistics recorder behind profile::BeginZoneStatistics / SummarizeZones.
//
// Why our own recorder still exists next to Tracy: Tracy keeps its data in a viewer or tracy-capture process, reached
// over a socket, so a test or a benchmark cannot ask it "how long did each job take" from inside the process. The
// recorder provides only that: zone durations in a flat array, summarised on request. Timelines come from Tracy.

#include "Profile/Profile.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <new>
#include <span>
#include <string>
#include <thread>
#include <vector>

#include "Platform/FileWrite.h"

namespace
{
	// Room for the six numbers and the tabs of one summary row (the zone name is appended on its own, whatever its length).
	constexpr size_t ZONE_SUMMARY_NUMBERS_CAPACITY = 160;

	// One recorded zone. A flat array of these is the whole recording; in the debugger,
	// g_ZoneRecorder.m_Zones,[g_ZoneRecorder.m_ZoneCapacity] shows it.
	struct RecordedZone
	{
		// Stored last, with release: a reader that sees a name sees the times too. Null in a slot not written yet.
		std::atomic<const char*> m_Name{ nullptr };
		u64 m_StartMicroseconds = 0;
		u64 m_DurationMicroseconds = 0;
	};

	struct ZoneRecorder
	{
		RecordedZone* m_Zones = nullptr;
		u32 m_ZoneCapacity = 0;
		// u64, so the slot counter cannot wrap back into the array however long a collection runs.
		std::atomic<u64> m_ZoneCount{ 0 };
		std::atomic<u32> m_DroppedZoneCount{ 0 };
		// Threads inside RecordZone right now. EndZoneStatistics waits for it to reach zero before it frees m_Zones: the
		// switch is turned off first, so a recorder that enters afterwards sees "off" and leaves (the store-load pairing
		// below).
		std::atomic<u32> m_ActiveRecorderCount{ 0 };
	};

	// One per process, not passed down: PROFILE_ZONE and the job system record from any thread with no context at hand.
	ZoneRecorder g_ZoneRecorder;

	const std::chrono::steady_clock::time_point g_ClockOrigin = std::chrono::steady_clock::now();

	// Zones written so far, capped at the capacity (claimed slots beyond it were dropped).
	u32 RecordedZoneCount(const ZoneRecorder& recorder)
	{
		const u64 count = recorder.m_ZoneCount.load(std::memory_order_acquire);

		return count < recorder.m_ZoneCapacity ? static_cast<u32>(count)
			: recorder.m_ZoneCapacity;
	}

	// Numerator of the percentile SummarizeZones reports beside the median, over 100.
	constexpr u64 ZONE_SUMMARY_PERCENTILE = 99;
	constexpr u64 PERCENT_DENOMINATOR = 100;
	// Lines WriteZoneSummary needs when SummarizeZones is first asked how many names exist.
	constexpr u32 NO_ZONE_SUMMARY_LINES = 0;

	struct ZoneDuration
	{
		const char* m_Name;
		u64 m_DurationMicroseconds;
	};

	// The duration at the nearest rank of `percent` in a sorted group: the smallest value with at least `percent` percent
	// of the group at or below it.
	u64 DurationAtPercentile(const ZoneDuration* sortedGroup, u32 count, u64 percent)
	{
		const u64 rank = (count * percent + PERCENT_DENOMINATOR - 1) / PERCENT_DENOMINATOR;

		return sortedGroup[rank - 1].m_DurationMicroseconds;
	}

	// The end of the group of equal zone names that starts at `begin` in the name-sorted `durations`.
	std::size_t FindGroupEnd(const std::vector<ZoneDuration>& durations, std::size_t begin)
	{
		std::size_t end = begin + 1;

		while (end < durations.size())
		{
			const int order = std::strcmp(durations[begin].m_Name, durations[end].m_Name);

			if (order != 0)
			{
				break;
			}

			++end;
		}

		return end;
	}
} // namespace

namespace profile
{
	// ---- Tracy -----------------------------------------------------------------------------------------------------------

	bool StartProfiler()
	{
#if defined(PROFILE_TRACY) && !defined(PROFILE_DISABLE)
		if (IsProfilerRunning())
		{
			return false;
		}

		tracy::StartupProfiler();
		// Zones look at the switch before they touch Tracy, so it turns on only once the client exists.
		detail::g_IsProfilerRunning.store(true, std::memory_order_release);
		return true;
#else
		return false;
#endif
	}

	void StopProfiler()
	{
#if defined(PROFILE_TRACY) && !defined(PROFILE_DISABLE)
		if (!detail::g_IsProfilerRunning.exchange(false))
		{
			return;
		}

		tracy::ShutdownProfiler();
#endif
	}

	void SetThreadName(const char* name)
	{
#if defined(PROFILE_TRACY) && !defined(PROFILE_DISABLE)
		if (IsProfilerRunning())
		{
			tracy::SetThreadName(name);
		}
#else
		MARK_UNUSED(name);
#endif
	}

	// ---- Zone statistics -------------------------------------------------------------------------------------------------

	u64 CurrentTimeMicroseconds()
	{
		// +1 so a zone that starts at the origin never reads as "not started" (0) in StatisticsZone.
		return 1 +
			static_cast<u64>
			(
				   std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - g_ClockOrigin)
					   .count()
			);
	}

	u32 DroppedZoneCount()
	{
		return g_ZoneRecorder.m_DroppedZoneCount.load();
	}

	bool BeginZoneStatistics(u32 zoneCapacity)
	{
		if (IsCollectingZoneStatistics())
		{
			return false;
		}

		ZoneRecorder& recorder = g_ZoneRecorder;
		recorder.m_Zones = new (std::nothrow) RecordedZone[zoneCapacity ? zoneCapacity : 1];

		if (recorder.m_Zones == nullptr)
		{
			return false;
		}

		recorder.m_ZoneCapacity = zoneCapacity;
		recorder.m_ZoneCount.store(0);
		recorder.m_DroppedZoneCount.store(0);
		detail::g_IsCollectingZoneStatistics.store(true, std::memory_order_seq_cst);

		return true;
	}

	bool EndZoneStatistics()
	{
		if (!detail::g_IsCollectingZoneStatistics.exchange(false, std::memory_order_seq_cst))
		{
			return false;
		}

		// A recorder that read "on" before the exchange is counted in m_ActiveRecorderCount (it counts itself before it
		// reads the switch, both seq_cst), so once the count is zero no thread can still write into m_Zones.
		ZoneRecorder& recorder = g_ZoneRecorder;

		while (recorder.m_ActiveRecorderCount.load(std::memory_order_seq_cst) != 0)
		{
			std::this_thread::yield();
		}

		delete[] recorder.m_Zones;
		recorder.m_Zones = nullptr;
		recorder.m_ZoneCapacity = 0;

		return true;
	}

	u32 SummarizeZones(ZoneSummary* summaries, u32 capacity)
	{
		if (!IsCollectingZoneStatistics())
		{
			return 0;
		}

		const ZoneRecorder& recorder = g_ZoneRecorder;
		const u32 eventCount = RecordedZoneCount(recorder);
		std::vector<ZoneDuration> durations;
		durations.reserve(eventCount);

		for (u32 i = 0; i < eventCount; ++i)
		{
			const RecordedZone& zone = recorder.m_Zones[i];
			const char* name = zone.m_Name.load(std::memory_order_acquire);

			if (name != nullptr) // a slot taken but not written yet holds no name
			{
				durations.push_back(ZoneDuration{ .m_Name = name,
					.m_DurationMicroseconds =
					zone.m_DurationMicroseconds });
			}
		}

		std::sort
		(
			durations.begin(),
			durations.end(),
			[](const ZoneDuration& a, const ZoneDuration& b)
			{
				const int order = std::strcmp(a.m_Name, b.m_Name);

				return order != 0 ? order < 0 : a.m_DurationMicroseconds < b.m_DurationMicroseconds;
			}
		);

		std::vector<ZoneSummary> lines;

		for (std::size_t begin = 0; begin < durations.size();)
		{
			const std::size_t end = FindGroupEnd(durations, begin);

			const u32 count = static_cast<u32>(end - begin);
			u64 total = 0;

			for (std::size_t i = begin; i < end; ++i)
			{
				total += durations[i].m_DurationMicroseconds;
			}

			lines.push_back(ZoneSummary
			{
				.m_Name = durations[begin].m_Name,
				.m_Count = count,
				.m_TotalMicroseconds = total,
				.m_MinMicroseconds = durations[begin].m_DurationMicroseconds,
				.m_MedianMicroseconds = durations[begin + (count - 1) / 2].m_DurationMicroseconds,
				.m_P99Microseconds = DurationAtPercentile(&durations[begin], count, ZONE_SUMMARY_PERCENTILE),
				.m_MaxMicroseconds = durations[end - 1].m_DurationMicroseconds,
			});

			begin = end;
		}

		std::sort
		(
			lines.begin(),
			lines.end(),
			[](const ZoneSummary& a, const ZoneSummary& b)
			{
				if (a.m_TotalMicroseconds != b.m_TotalMicroseconds)
				{
					return a.m_TotalMicroseconds > b.m_TotalMicroseconds;
				}

				return std::strcmp(a.m_Name, b.m_Name) < 0;
			}
		);

		const u32 filledCount = std::min(capacity, static_cast<u32>(lines.size()));

		for (u32 i = 0; i < filledCount; ++i)
		{
			summaries[i] = lines[i];
		}

		return static_cast<u32>(lines.size());
	}

	bool WriteZoneSummary(const char* outputPath)
	{
		if (!IsCollectingZoneStatistics())
		{
			return false;
		}

		std::vector<ZoneSummary> lines(SummarizeZones(nullptr, NO_ZONE_SUMMARY_LINES));
		SummarizeZones(lines.data(), static_cast<u32>(lines.size()));
		// Built in memory and written through platform::WriteFileAtomically: it takes a UTF-8 path on every platform
		// (fopen takes the ANSI code page on Windows) and a failed write never leaves half a table.
		std::string table("name\tcount\ttotal_us\tmin_us\tmedian_us\tp99_us\tmax_us\n");

		for (const ZoneSummary& line : lines)
		{
			char numbers[ZONE_SUMMARY_NUMBERS_CAPACITY];
			const int length = std::snprintf
			(
				numbers,
				sizeof(numbers),
				"\t%u\t%llu\t%llu\t%llu\t%llu\t%llu\n",
				line.m_Count,
				static_cast<unsigned long long>(line.m_TotalMicroseconds),
				static_cast<unsigned long long>(line.m_MinMicroseconds),
				static_cast<unsigned long long>(line.m_MedianMicroseconds),
				static_cast<unsigned long long>(line.m_P99Microseconds),
				static_cast<unsigned long long>(line.m_MaxMicroseconds)
			);

			if (length < 0)
			{
				return false;
			}

			table.append(line.m_Name);
			table.append(numbers, static_cast<size_t>(length));
		}

		const u32 lostCount = DroppedZoneCount();

		if (lostCount > 0)
		{
			// a row like the others, so that a program that reads the table still can
			table.append
			(
				"(later zones, not recorded: the memory for zones was full)\t" + std::to_string(lostCount) + "\t0\t0\t0\t0\t0\n"
			);
		}

		// the next run makes a table again: no temporary file stays when this one cannot take its place
		const std::span<const u8> bytes(reinterpret_cast<const u8*>(table.data()), table.size());

		return platform::WriteFileAtomically(outputPath, bytes, platform::FailedReplaceOp::REMOVE_TEMPORARY) ==
			platform::PlatformStatus::OK;
	}

	void RecordZone(const char* name, u64 startMicroseconds, u64 durationMicroseconds)
	{
		ZoneRecorder& recorder = g_ZoneRecorder;
		recorder.m_ActiveRecorderCount.fetch_add(1, std::memory_order_seq_cst);

		if (detail::g_IsCollectingZoneStatistics.load(std::memory_order_seq_cst))
		{
			const u64 slot = recorder.m_ZoneCount.fetch_add(1, std::memory_order_relaxed);

			if (slot < recorder.m_ZoneCapacity)
			{
				RecordedZone& zone = recorder.m_Zones[slot];
				zone.m_StartMicroseconds = startMicroseconds;
				zone.m_DurationMicroseconds = durationMicroseconds;
				zone.m_Name.store(name, std::memory_order_release);
			}
			else
			{
				recorder.m_DroppedZoneCount.fetch_add(1, std::memory_order_relaxed);
			}
		}

		recorder.m_ActiveRecorderCount.fetch_sub(1, std::memory_order_release);
	}
} // namespace profile
