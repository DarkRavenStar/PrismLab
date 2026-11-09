// engine/profile/src/Profile.cpp
// In-memory event buffer and the Chrome-trace JSON writer behind profile::Profile*.
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include <profile/Profile.h>

namespace profile
{
namespace
{
enum class EventKind : u8
{
    ZONE,
    FRAME,
    PLOT,
};

struct Event
{
    const char* m_Name;
    u64 m_StartMicroseconds;
    u64 m_DurationMicroseconds;  // ZONE only
    f64 m_Value;           // PLOT only
    u32 m_ThreadId;
    EventKind m_Kind;
};

Event* g_Events = nullptr;
u32 g_EventCapacity = 0;
std::atomic<u32> g_EventCount{ 0 };
std::atomic<u32> g_DroppedEventCount{ 0 };
std::atomic<bool> g_IsCapturing{ false };
std::string g_OutputPath;

const std::chrono::steady_clock::time_point g_ClockOrigin = std::chrono::steady_clock::now();
std::atomic<u32> g_NextThreadId{ 1 };

u32 CurrentThreadId()
{
    thread_local const u32 id = g_NextThreadId.fetch_add(1);
    return id;
}

void PushEvent(const Event& event)
{
    if (!g_IsCapturing.load(std::memory_order_acquire))
    {
        return;
    }
    const u32 slot = g_EventCount.fetch_add(1, std::memory_order_relaxed);
    if (slot >= g_EventCapacity)
    {
        g_DroppedEventCount.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    g_Events[slot] = event;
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

        // Escapes the characters JSON strings cannot hold raw.
void WriteEscapedJsonString(std::FILE* file, const char* text)
{
    for (; *text; ++text)
    {
        const unsigned char c = static_cast<unsigned char>(*text);
        if (c == '"' || c == '\\')
        {
            std::fprintf(file, "\\%c", c);
        }
        else if (c < 0x20)
        {
            std::fprintf(file, "\\u%04x", c);
        }
        else
        {
            std::fputc(c, file);
        }
    }
}
}  // namespace

u64 CurrentTimeMicroseconds()
{
        // +1 so a zone that starts at the origin never reads as "not started" (0) in Zone.
    return 1 + static_cast<u64>(std::chrono::duration_cast<std::chrono::microseconds>
               (
                                    std::chrono::steady_clock::now() - g_ClockOrigin
               )
                                    .count());
}

bool IsCapturing()
{
    return g_IsCapturing.load(std::memory_order_acquire);
}
u32 DroppedEventCount()
{
    return g_DroppedEventCount.load();
}

bool BeginCapture(const char* outputPath, u32 eventCapacity)
{
    if (g_IsCapturing.load())
    {
        return false;
    }
    g_Events = static_cast<Event*>(std::calloc(eventCapacity ? eventCapacity : 1, sizeof(Event)));
    g_EventCapacity = eventCapacity;
    g_EventCount.store(0);
    g_DroppedEventCount.store(0);
    g_OutputPath = outputPath ? outputPath : "";
    g_IsCapturing.store(true, std::memory_order_release);
    return true;
}

bool EndCapture()
{
    if (!g_IsCapturing.exchange(false))
    {
        return false;
    }
    const u32 count = g_EventCount.load() < g_EventCapacity ? g_EventCount.load() : g_EventCapacity;
    std::FILE* file = std::fopen(g_OutputPath.c_str(), "wb");
    bool wasWritten = file != nullptr;
    if (file)
    {
        std::fputs("{\"traceEvents\":[", file);
        for (u32 i = 0; i < count; ++i)
        {
            const Event& event = g_Events[i];
            std::fputs(i == 0 ? "\n" : ",\n", file);
            std::fputs("{\"name\":\"", file);
            WriteEscapedJsonString(file, event.m_Name);
            switch (event.m_Kind)
            {
                case EventKind::ZONE:
                    std::fprintf
                    (
                        file,
                        "\",\"ph\":\"X\",\"pid\":1,\"tid\":%u,\"ts\":%llu,\"dur\":%llu}",
                        event.m_ThreadId,
                        static_cast<unsigned long long>(event.m_StartMicroseconds),
                        static_cast<unsigned long long>(event.m_DurationMicroseconds)
                    );
                    break;
                case EventKind::FRAME:
                    std::fprintf
                    (
                        file,
                        "\",\"ph\":\"i\",\"s\":\"g\",\"pid\":1,\"tid\":%u,\"ts\":%llu}",
                        event.m_ThreadId,
                        static_cast<unsigned long long>(event.m_StartMicroseconds)
                    );
                    break;
                case EventKind::PLOT:
                    std::fprintf
                    (
                        file,
                        "\",\"ph\":\"C\",\"pid\":1,\"tid\":%u,\"ts\":%llu,\"args\":{\"value\":%.9g}}",
                        event.m_ThreadId,
                        static_cast<unsigned long long>(event.m_StartMicroseconds),
                        event.m_Value
                    );
                    break;
            }
        }
        std::fprintf(file, "\n],\"displayTimeUnit\":\"ms\",\"droppedEvents\":%u}\n", g_DroppedEventCount.load());
        wasWritten = std::fclose(file) == 0;
    }
    std::free(g_Events);
    g_Events = nullptr;
    g_EventCapacity = 0;
    return wasWritten;
}

u32 SummarizeZones(ZoneSummary* summaries, u32 capacity)
{
    if (!g_IsCapturing.load(std::memory_order_acquire))
    {
        return 0;
    }
    const u32 eventCount = std::min(g_EventCount.load(), g_EventCapacity);
    std::vector<ZoneDuration> durations;
    durations.reserve(eventCount);
    for (u32 i = 0; i < eventCount; ++i)
    {
        if (g_Events[i].m_Kind == EventKind::ZONE && g_Events[i].m_Name != nullptr)
        {
            durations.push_back(ZoneDuration{ .m_Name = g_Events[i].m_Name, .m_DurationMicroseconds = g_Events[i].m_DurationMicroseconds });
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
    if (!g_IsCapturing.load(std::memory_order_acquire))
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
    PushEvent(Event{ .m_Name = name,
                     .m_StartMicroseconds = startMicroseconds,
                     .m_DurationMicroseconds = durationMicroseconds,
                     .m_Value = 0.0,
                     .m_ThreadId = CurrentThreadId(),
                     .m_Kind = EventKind::ZONE });
}

void RecordFrame()
{
    PushEvent(Event{ .m_Name = "Frame",
                     .m_StartMicroseconds = CurrentTimeMicroseconds(),
                     .m_DurationMicroseconds = 0,
                     .m_Value = 0.0,
                     .m_ThreadId = CurrentThreadId(),
                     .m_Kind = EventKind::FRAME });
}

void RecordPlot(const char* name, f64 value)
{
    PushEvent(Event{ .m_Name = name,
                     .m_StartMicroseconds = CurrentTimeMicroseconds(),
                     .m_DurationMicroseconds = 0,
                     .m_Value = value,
                     .m_ThreadId = CurrentThreadId(),
                     .m_Kind = EventKind::PLOT });
}
}  // namespace profile
