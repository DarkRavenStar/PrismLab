// engine/profile/src/profile.cpp
// In-memory event buffer and the Chrome-trace JSON writer behind profile::Profile*.
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#include <profile/profile.h>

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
    const char* name;
    u64 startMicros;
    u64 durationMicros;  // ZONE only
    f64 value;           // PLOT only
    u32 threadId;
    EventKind kind;
};

Event* g_Events = nullptr;
u32 g_EventCapacity = 0;
std::atomic<u32> g_EventCount{ 0 };
std::atomic<u32> g_Dropped{ 0 };
std::atomic<bool> g_Active{ false };
std::string g_OutputPath;

const std::chrono::steady_clock::time_point g_ClockOrigin = std::chrono::steady_clock::now();
std::atomic<u32> g_NextThreadId{ 1 };

u32 CurrentThreadId()
{
    thread_local const u32 id = g_NextThreadId.fetch_add(1);
    return id;
}

void Push(const Event& event)
{
    if (!g_Active.load(std::memory_order_acquire))
    {
        return;
    }
    const u32 slot = g_EventCount.fetch_add(1, std::memory_order_relaxed);
    if (slot >= g_EventCapacity)
    {
        g_Dropped.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    g_Events[slot] = event;
}

        // Escapes the characters JSON strings cannot hold raw.
void WriteEscaped(std::FILE* file, const char* text)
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

u64 NowMicros()
{
        // +1 so a zone that starts at the origin never reads as "not started" (0) in Zone.
    return 1 + static_cast<u64>(std::chrono::duration_cast<std::chrono::microseconds>
               (
                                    std::chrono::steady_clock::now() - g_ClockOrigin
               )
                                    .count());
}

bool IsActive()
{
    return g_Active.load(std::memory_order_acquire);
}
u32 DroppedEvents()
{
    return g_Dropped.load();
}

bool Begin(const char* outputPath, u32 eventCapacity)
{
    if (g_Active.load())
    {
        return false;
    }
    g_Events = static_cast<Event*>(std::calloc(eventCapacity ? eventCapacity : 1, sizeof(Event)));
    g_EventCapacity = eventCapacity;
    g_EventCount.store(0);
    g_Dropped.store(0);
    g_OutputPath = outputPath ? outputPath : "";
    g_Active.store(true, std::memory_order_release);
    return true;
}

bool End()
{
    if (!g_Active.exchange(false))
    {
        return false;
    }
    const u32 count = g_EventCount.load() < g_EventCapacity ? g_EventCount.load() : g_EventCapacity;
    std::FILE* file = std::fopen(g_OutputPath.c_str(), "wb");
    bool ok = file != nullptr;
    if (file)
    {
        std::fputs("{\"traceEvents\":[", file);
        for (u32 i = 0; i < count; ++i)
        {
            const Event& event = g_Events[i];
            std::fputs(i == 0 ? "\n" : ",\n", file);
            std::fputs("{\"name\":\"", file);
            WriteEscaped(file, event.name);
            switch (event.kind)
            {
                case EventKind::ZONE:
                    std::fprintf
                    (
                        file,
                        "\",\"ph\":\"X\",\"pid\":1,\"tid\":%u,\"ts\":%llu,\"dur\":%llu}",
                        event.threadId,
                        static_cast<unsigned long long>(event.startMicros),
                        static_cast<unsigned long long>(event.durationMicros)
                    );
                    break;
                case EventKind::FRAME:
                    std::fprintf
                    (
                        file,
                        "\",\"ph\":\"i\",\"s\":\"g\",\"pid\":1,\"tid\":%u,\"ts\":%llu}",
                        event.threadId,
                        static_cast<unsigned long long>(event.startMicros)
                    );
                    break;
                case EventKind::PLOT:
                    std::fprintf
                    (
                        file,
                        "\",\"ph\":\"C\",\"pid\":1,\"tid\":%u,\"ts\":%llu,\"args\":{\"value\":%.9g}}",
                        event.threadId,
                        static_cast<unsigned long long>(event.startMicros),
                        event.value
                    );
                    break;
            }
        }
        std::fprintf(file, "\n],\"displayTimeUnit\":\"ms\",\"droppedEvents\":%u}\n", g_Dropped.load());
        ok = std::fclose(file) == 0;
    }
    std::free(g_Events);
    g_Events = nullptr;
    g_EventCapacity = 0;
    return ok;
}

void RecordZone(const char* name, u64 startMicros, u64 durationMicros)
{
    Push(Event{ .name = name,
                .startMicros = startMicros,
                .durationMicros = durationMicros,
                .value = 0.0,
                .threadId = CurrentThreadId(),
                .kind = EventKind::ZONE });
}

void RecordFrame()
{
    Push(Event{ .name = "Frame",
                .startMicros = NowMicros(),
                .durationMicros = 0,
                .value = 0.0,
                .threadId = CurrentThreadId(),
                .kind = EventKind::FRAME });
}

void RecordPlot(const char* name, f64 value)
{
    Push(Event{ .name = name,
                .startMicros = NowMicros(),
                .durationMicros = 0,
                .value = value,
                .threadId = CurrentThreadId(),
                .kind = EventKind::PLOT });
}
}  // namespace profile
