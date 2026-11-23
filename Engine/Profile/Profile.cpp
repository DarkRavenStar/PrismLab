// Engine/Profile/Profile.cpp
// Tracy start and stop, and the zone statistics recorder behind profile::BeginZoneStatistics / SummarizeZones.
//
// Why our own recorder still exists next to Tracy: Tracy keeps its data in a viewer or tracy-capture process, reached
// over a socket, so a test or a benchmark cannot ask it "how long did each job take" from inside the process. The
// recorder is that answer and nothing more: zone durations in a flat array, summarised on request. The Chrome-trace
// JSON writer that used to live here is gone; Tracy's timeline replaces it.
#include "Profile/Profile.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>
#include <vector>

namespace profile
{
namespace
{
// One recorded zone. A flat array of these is the whole recorder; in the debugger, g_Zones,g_ZoneCapacity shows it.
struct RecordedZone
{
    const char* m_Name;
    u64 m_StartMicroseconds;
    u64 m_DurationMicroseconds;
};

RecordedZone* g_Zones = nullptr;
u32 g_ZoneCapacity = 0;
// u64, so the slot counter cannot wrap back into the array however long a collection runs (a u32 did after 2^32 zones
// and overwrote early slots).
std::atomic<u64> g_ZoneCount{ 0 };
std::atomic<u32> g_DroppedZoneCount{ 0 };
// Threads inside RecordZone right now. EndZoneStatistics waits for it to reach zero before it frees g_Zones: the switch
// is turned off first, so a recorder that enters afterwards sees "off" and leaves (the store-load pairing below).
std::atomic<u32> g_ActiveRecorderCount{ 0 };

const std::chrono::steady_clock::time_point g_ClockOrigin = std::chrono::steady_clock::now();

// Zones written so far, capped at the capacity (claimed slots beyond it were dropped).
u32 RecordedZoneCount()
{
    const u64 count = g_ZoneCount.load(std::memory_order_acquire);
    return count < g_ZoneCapacity ? static_cast<u32>(count) : g_ZoneCapacity;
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
}  // namespace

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
    return 1 + static_cast<u64>
               (
                   std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - g_ClockOrigin)
                       .count()
               );
}

u32 DroppedZoneCount()
{
    return g_DroppedZoneCount.load();
}

bool BeginZoneStatistics(u32 zoneCapacity)
{
    if (IsCollectingZoneStatistics())
    {
        return false;
    }
    g_Zones = static_cast<RecordedZone*>(std::calloc(zoneCapacity ? zoneCapacity : 1, sizeof(RecordedZone)));
    if (g_Zones == nullptr)
    {
        return false;
    }
    g_ZoneCapacity = zoneCapacity;
    g_ZoneCount.store(0);
    g_DroppedZoneCount.store(0);
    detail::g_IsCollectingZoneStatistics.store(true, std::memory_order_seq_cst);
    return true;
}

bool EndZoneStatistics()
{
    if (!detail::g_IsCollectingZoneStatistics.exchange(false, std::memory_order_seq_cst))
    {
        return false;
    }
    // A recorder that read "on" before the exchange is counted in g_ActiveRecorderCount (it counts itself before it
    // reads the switch, both seq_cst), so once the count is zero no thread can still write into g_Zones.
    while (g_ActiveRecorderCount.load(std::memory_order_seq_cst) != 0)
    {
        std::this_thread::yield();
    }
    std::free(g_Zones);
    g_Zones = nullptr;
    g_ZoneCapacity = 0;
    return true;
}

u32 SummarizeZones(ZoneSummary* summaries, u32 capacity)
{
    if (!IsCollectingZoneStatistics())
    {
        return 0;
    }
    const u32 eventCount = RecordedZoneCount();
    std::vector<ZoneDuration> durations;
    durations.reserve(eventCount);
    for (u32 i = 0; i < eventCount; ++i)
    {
        if (g_Zones[i].m_Name != nullptr)  // a slot taken but not written yet holds no name
        {
            durations.push_back(ZoneDuration{ .m_Name = g_Zones[i].m_Name, .m_DurationMicroseconds = g_Zones[i].m_DurationMicroseconds });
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
        std::size_t end = begin + 1;
        while (end < durations.size() && std::strcmp(durations[begin].m_Name, durations[end].m_Name) == 0)
        {
            ++end;
        }
        const u32 count = static_cast<u32>(end - begin);
        u64 total = 0;
        for (std::size_t i = begin; i < end; ++i)
        {
            total += durations[i].m_DurationMicroseconds;
        }
        lines.push_back
        (
            ZoneSummary{
                .m_Name = durations[begin].m_Name,
                .m_Count = count,
                .m_TotalMicroseconds = total,
                .m_MinMicroseconds = durations[begin].m_DurationMicroseconds,
                .m_MedianMicroseconds = durations[begin + (count - 1) / 2].m_DurationMicroseconds,
                .m_P99Microseconds = DurationAtPercentile(&durations[begin], count, ZONE_SUMMARY_PERCENTILE),
                .m_MaxMicroseconds = durations[end - 1].m_DurationMicroseconds,
            }
        );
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
    std::FILE* file = std::fopen(outputPath, "wb");
    if (file == nullptr)
    {
        return false;
    }
    std::fputs("name\tcount\ttotal_us\tmin_us\tmedian_us\tp99_us\tmax_us\n", file);
    for (const ZoneSummary& line : lines)
    {
        std::fprintf
        (
            file,
            "%s\t%u\t%llu\t%llu\t%llu\t%llu\t%llu\n",
            line.m_Name,
            line.m_Count,
            static_cast<unsigned long long>(line.m_TotalMicroseconds),
            static_cast<unsigned long long>(line.m_MinMicroseconds),
            static_cast<unsigned long long>(line.m_MedianMicroseconds),
            static_cast<unsigned long long>(line.m_P99Microseconds),
            static_cast<unsigned long long>(line.m_MaxMicroseconds)
        );
    }
    return std::fclose(file) == 0;
}

void RecordZone(const char* name, u64 startMicroseconds, u64 durationMicroseconds)
{
    g_ActiveRecorderCount.fetch_add(1, std::memory_order_seq_cst);
    if (detail::g_IsCollectingZoneStatistics.load(std::memory_order_seq_cst))
    {
        const u64 slot = g_ZoneCount.fetch_add(1, std::memory_order_relaxed);
        if (slot < g_ZoneCapacity)
        {
            g_Zones[slot] = RecordedZone{ .m_Name = name,
                                          .m_StartMicroseconds = startMicroseconds,
                                          .m_DurationMicroseconds = durationMicroseconds };
        }
        else
        {
            g_DroppedZoneCount.fetch_add(1, std::memory_order_relaxed);
        }
    }
    g_ActiveRecorderCount.fetch_sub(1, std::memory_order_release);
}
}  // namespace profile
