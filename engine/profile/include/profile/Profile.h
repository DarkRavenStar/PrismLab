// engine/profile/include/profile/Profile.h
// PROFILE_ZONE / FRAME_MARK / PLOT: Chrome-trace JSON back end always built, Tracy back end when PROFILE_TRACY.
// Zones and plots are also forwarded to the system tracer through platform::Trace* (ATrace on Android, HiTrace on HarmonyOS,
// PIX on Windows when enabled); on desktop without PIX those calls are empty inline functions.
#pragma once

#include <core/BasicTypes.h>
#include <platform/Trace.h>

#if defined(PROFILE_TRACY) && !defined(PROFILE_DISABLE)
#include <tracy/Tracy.hpp>
#endif

namespace profile
{
// Starts recording into memory; events beyond `eventCapacity` are dropped and counted. False if already started.
bool BeginCapture(const char* outputPath, u32 eventCapacity = 1u << 18);

// Stops recording and writes the Chrome-trace JSON (open in chrome://tracing or ui.perfetto.dev).
// Call it when worker threads are idle. Returns false when not started or the file could not be written.
bool EndCapture();

bool IsCapturing();
u32 DroppedEventCount();

// Microseconds on the profiler clock (steady, starts near zero at process start).
u64 CurrentTimeMicroseconds();

// Names must be string literals (or otherwise outlive End): only the pointer is stored.
void RecordZone(const char* name, u64 startMicroseconds, u64 durationMicroseconds);
void RecordFrame();
void RecordPlot(const char* name, f64 value);

// Scope guard behind PROFILE_ZONE.
class Zone
{
public:
    explicit Zone(const char* name)
        : m_Name(name)
        , m_StartMicroseconds(IsCapturing() ? CurrentTimeMicroseconds() : 0)
    {
        platform::TraceBegin(name);
    }

    ~Zone()
    {
        platform::TraceEnd();
        if (m_StartMicroseconds != 0)
        {
            RecordZone(m_Name, m_StartMicroseconds, CurrentTimeMicroseconds() - m_StartMicroseconds);
        }
    }

    Zone(const Zone&) = delete;
    Zone& operator=(const Zone&) = delete;

private:
    const char* m_Name;
    u64 m_StartMicroseconds;
};
}  // namespace profile

#define PROFILE_CONCAT_INNER(a, b) a##b
#define PROFILE_CONCAT(a, b) PROFILE_CONCAT_INNER(a, b)

#if defined(PROFILE_DISABLE)
#define PROFILE_ZONE(name) ((void)0)
#define PROFILE_FRAME() ((void)0)
#define PROFILE_PLOT(name, value) ((void)0)
#else
#if defined(PROFILE_TRACY)
#define PROFILE_TRACY_ZONE(name) ZoneScopedN(name)
#define PROFILE_TRACY_FRAME() FrameMark
#define PROFILE_TRACY_PLOT(name, value) TracyPlot(name, static_cast<double>(value))
#else
#define PROFILE_TRACY_ZONE(name)
#define PROFILE_TRACY_FRAME()
#define PROFILE_TRACY_PLOT(name, value)
#endif

    // Times the rest of the enclosing scope. `name` is a string literal.
#define PROFILE_ZONE(name)    \
    PROFILE_TRACY_ZONE(name); \
    ::profile::Zone PROFILE_CONCAT(profileZone_, __LINE__)(name)

    // Marks the end of a frame.
#define PROFILE_FRAME()           \
    do                            \
    {                             \
        PROFILE_TRACY_FRAME();    \
        ::profile::RecordFrame(); \
    } while (false)

    // Records a numeric series (draw calls, bytes, ...). `name` is a string literal.
#define PROFILE_PLOT(name, value)                                  \
    do                                                             \
    {                                                              \
        PROFILE_TRACY_PLOT(name, value);                           \
        ::platform::TraceCounter((name), static_cast<i64>(value)); \
        ::profile::RecordPlot((name), static_cast<f64>(value));    \
    } while (false)
#endif
