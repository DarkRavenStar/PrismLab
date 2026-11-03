// engine/profile/src/Profile.cpp
// In-memory event buffer and the Chrome-trace JSON writer behind profile::Profile*.
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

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
