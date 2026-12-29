// Source/Platform/Trace.h
// Process-wide trace markers for the system tracer: sections, async sections and counters.
//
// How it works:
//   - Free functions only.
//   - Stateless on purpose: the OS tracer is itself process-wide.
//   - So no context is needed and Source/Profile can call these from any thread.
//
// Tracers:
//   - Android: ATrace_* (Perfetto, systrace).
//   - OpenHarmony/HarmonyOS: OH_HiTrace_* (HiTrace, DevEco Profiler).
//   - Windows: PIX events when PLATFORM_USE_PIX is defined at build time, otherwise nothing.
//   - Linux: nothing.
//   - Where there is no native tracer the functions are empty inline functions, so a desktop zone costs nothing here.

#pragma once

#include "Platform/PlatformConfig.h"

#if PLATFORM_IS_ANDROID || PLATFORM_IS_HARMONY || (PLATFORM_IS_WINDOWS && defined(PLATFORM_USE_PIX))
#define PLATFORM_TRACE_NATIVE 1
#else
#define PLATFORM_TRACE_NATIVE 0
#endif

namespace platform
{
#if PLATFORM_TRACE_NATIVE
	// Names are copied by the system tracer; string literals are cheapest. End matches the last Begin of this thread.
	void TraceBegin(const char* name);

	void TraceEnd();

	// Sections that start and end on different threads: begin and end share name and cookie.
	void TraceBeginAsync(const char* name, i32 cookie);

	// Use the same name and cookie as the corresponding begin; PIX drops async sections.
	void TraceEndAsync(const char* name, i32 cookie);

	// A numeric series shown as a track.
	void TraceCounter(const char* name, i64 value);
#else
	inline void TraceBegin(const char*) {}

	inline void TraceEnd() {}

	inline void TraceBeginAsync(const char*, i32) {}

	inline void TraceEndAsync(const char*, i32) {}

	inline void TraceCounter(const char*, i64) {}
#endif
} // namespace platform
