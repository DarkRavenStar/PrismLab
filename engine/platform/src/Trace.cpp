// engine/platform/src/Trace.cpp
// Native tracer back ends. Compiles to nothing where PLATFORM_TRACE_NATIVE is 0 (the header has inline no-ops).
// Android: ATrace_beginSection / endSection (API 23), async sections and counters (API 29), behind __builtin_available.
// HarmonyOS: OH_HiTrace_StartTrace / FinishTrace, StartAsyncTrace / FinishAsyncTrace, CountTrace (hitrace/trace.h).
// Windows with PLATFORM_USE_PIX: PIXBeginEvent / PIXEndEvent / PIXSetMarker from the WinPixEventRuntime header pix3.h.
#include <platform/Trace.h>

#if PLATFORM_IS_ANDROID
#include <android/trace.h>
#elif PLATFORM_IS_HARMONY
#include <hitrace/trace.h>
#elif PLATFORM_TRACE_NATIVE && PLATFORM_IS_WINDOWS
#include <windows.h>

#define USE_PIX
#include <pix3.h>
#endif

#if PLATFORM_TRACE_NATIVE
namespace platform
{
#if PLATFORM_IS_ANDROID
    void TraceBegin(const char* name)
    {
        if (__builtin_available(android 23, *))
        {
            ATrace_beginSection(name);
        }
    }

    void TraceEnd()
    {
        if (__builtin_available(android 23, *))
        {
            ATrace_endSection();
        }
    }

    void TraceBeginAsync(const char* name, i32 cookie)
    {
        if (__builtin_available(android 29, *))
        {
            ATrace_beginAsyncSection(name, cookie);
        }
    }

    void TraceEndAsync(const char* name, i32 cookie)
    {
        if (__builtin_available(android 29, *))
        {
            ATrace_endAsyncSection(name, cookie);
        }
    }

    void TraceCounter(const char* name, i64 value)
    {
        if (__builtin_available(android 29, *))
        {
            ATrace_setCounter(name, value);
        }
    }

#elif PLATFORM_IS_HARMONY
    void TraceBegin(const char* name)
    {
        OH_HiTrace_StartTrace(name);
    }

    void TraceEnd()
    {
        OH_HiTrace_FinishTrace();
    }

    void TraceBeginAsync(const char* name, i32 cookie)
    {
        OH_HiTrace_StartAsyncTrace(name, cookie);
    }

    void TraceEndAsync(const char* name, i32 cookie)
    {
        OH_HiTrace_FinishAsyncTrace(name, cookie);
    }

    void TraceCounter(const char* name, i64 value)
    {
        OH_HiTrace_CountTrace(name, value);
    }

#else
    void TraceBegin(const char* name)
    {
        PIXBeginEvent(PIX_COLOR_DEFAULT, "%s", name);
    }

    void TraceEnd()
    {
        PIXEndEvent();
    }

    // PIX has no async sections; they are dropped.
    void TraceBeginAsync(const char*, i32)
    {
    }

    void TraceEndAsync(const char*, i32)
    {
    }

    void TraceCounter(const char* name, i64 value)
    {
        PIXSetMarker(PIX_COLOR_DEFAULT, "%s = %lld", name, static_cast<long long>(value));
    }
#endif
}  // namespace platform
#endif
