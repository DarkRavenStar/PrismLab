// Source/Profile/Profile.h
// PROFILE_ZONE / PROFILE_FRAME / PROFILE_PLOT: the profiler API of the engine and the app.
//
// Two receivers sit behind the macros.
//
// Tracy, the profiler you look at:
//   - From https://github.com/wolfpld/tracy, vendored in ThirdParty/tracy.
//   - A timeline of every thread, frames, plots, live or saved to a .tracy file.
//   - Built in by default (CMake ENGINE_PROFILER=tracy) and idle until StartProfiler().
//   - Even then it records only while a Tracy viewer or tracy-capture is connected.
//
// Zone statistics, our own small recorder for what Tracy cannot do inside the process:
//   - A per-name duration table: count, total, min, median, p99, max.
//   - A test or a benchmark reads it back with SummarizeZones, with no viewer, no second process and no network socket.
//   - Off until BeginZoneStatistics().
//
// System tracer:
//   - Zones and plots are also forwarded to it through platform::Trace*.
//   - That is ATrace on Android, HiTrace on OpenHarmony/HarmonyOS and PIX on Windows when enabled.
//   - On desktop without PIX those calls are empty inline functions.
//
// Build options:
//   - ENGINE_PROFILER=native builds no Tracy. The system tracer and the statistics remain.
//     ENGINE_PROFILER=native is the default on OpenHarmony/HarmonyOS.
//   - ENGINE_PROFILER=off defines PROFILE_DISABLE: every macro compiles to nothing and Tracy is not built.

#pragma once

#include <atomic>
#include <cstring>

#include "Core/BasicTypes.h"
#include "Platform/Trace.h"

#if defined(PROFILE_TRACY) && !defined(PROFILE_DISABLE)
#include "tracy/Tracy.hpp"
#endif

namespace profile
{
// True when this build has the Tracy client compiled in.
#if defined(PROFILE_TRACY) && !defined(PROFILE_DISABLE)
	inline constexpr bool HAS_TRACY = true;
#else
	inline constexpr bool HAS_TRACY = false;
#endif

	namespace detail
	{
		// Read by every zone, so they live in the header: a zone with nothing recording costs two relaxed loads.
		inline std::atomic<bool> g_IsProfilerRunning{ false };
		inline std::atomic<bool> g_IsCollectingZoneStatistics{ false };
	} // namespace detail

	// ---- Tracy -----------------------------------------------------------------------------------------------------------

	// Starts the Tracy client: one listening socket on 127.0.0.1 (port 8086, or the next free one) and Tracy's own worker
	// threads. Data is recorded only while a viewer (tracy-profiler) or tracy-capture is connected. Call it before
	// creating the job system so the worker threads get their names. False when this build has no Tracy or it already runs.
	bool StartProfiler();

	// Stops the Tracy client and frees its memory; when a viewer is connected it first sends what is left. Call it at
	// exit, after every thread that opened zones has finished (a zone still open on another thread would end into freed
	// memory). Does nothing when the client is not running. Start and stop from one thread (the main thread).
	void StopProfiler();

	inline bool IsProfilerRunning()
	{
		return detail::g_IsProfilerRunning.load(std::memory_order_acquire);
	}

	// Names the calling thread in the Tracy timeline (Tracy also sets the OS thread name then); nothing when Tracy is not
	// running. The text is copied. For the debugger name alone use platform::SetCurrentThreadName; the job system calls both.
	void SetThreadName(const char* name);

	// Starts Tracy for the lifetime of a scope; declare it before the job system so it is destroyed after it.
	class ProfilerLifetime
	{
	public:
		explicit ProfilerLifetime(bool shouldStart)
			: m_IsStarted(shouldStart && StartProfiler()) {}

		~ProfilerLifetime()
		{
			if (m_IsStarted)
			{
				StopProfiler();
			}
		}

		ProfilerLifetime(const ProfilerLifetime&) = delete;

		ProfilerLifetime& operator=(const ProfilerLifetime&) = delete;

	private:
		bool m_IsStarted = false;
	};

	// ---- Zone statistics -------------------------------------------------------------------------------------------------

	// Starts recording zone durations into memory; zones beyond `zoneCapacity` are dropped and counted. False if already
	// collecting.
	bool BeginZoneStatistics(u32 zoneCapacity = 1u << 18);

	// Stops recording and frees the zones. Safe while other threads still record: it waits for every zone that is being
	// written at that moment, and later zones see the switch is off. False when not collecting.
	bool EndZoneStatistics();

	inline bool IsCollectingZoneStatistics()
	{
		return detail::g_IsCollectingZoneStatistics.load(std::memory_order_relaxed);
	}

	// Count since the last successful BeginZoneStatistics; retained after EndZoneStatistics.
	u32 DroppedZoneCount();

	// Microseconds on the statistics clock (steady, starts near zero at process start, never 0).
	u64 CurrentTimeMicroseconds();

	// Records a zone that already ended (for spans whose start is only known afterwards, like a job thread's idle wait).
	// Names must be string literals (or otherwise outlive EndZoneStatistics): only the pointer is stored.
	void RecordZone(const char* name, u64 startMicroseconds, u64 durationMicroseconds);

	// One line of the per-name summary of the zones recorded so far (microseconds; the clock has no finer unit, so a job
	// shorter than 1 us reads as 0).
	struct ZoneSummary
	{
		const char* m_Name = nullptr;
		u32 m_Count = 0;
		u64 m_TotalMicroseconds = 0;
		u64 m_MinMicroseconds = 0;
		u64 m_MedianMicroseconds = 0;
		u64 m_P99Microseconds = 0;
		u64 m_MaxMicroseconds = 0;
	};

	// Fills up to `capacity` lines, most total time first, one per zone name.
	// Returns how many names exist, which may be more than `capacity`: call with 0 first to size the array.
	//
	// Zones:
	//   - Names are compared as text, so the same literal in two translation units is one line.
	//   - Every job run while collecting is a zone named after its job (Source/Jobs).
	//   - So this is the job-duration table per system.
	//
	// Threads:
	//   - Other threads may keep recording: a zone being written at that moment is left out.
	//   - The counts of two calls may differ.
	//
	// Limits:
	//   - Call it before EndZoneStatistics, which frees the zones.
	//   - The cost is the sort, paid here, never per zone.
	u32 SummarizeZones(ZoneSummary* summaries, u32 capacity);

	// The same summary as a tab-separated text table. When zones were dropped, its last row counts them: the rows above it then
	// cover only the start of the run. Returns false when not collecting or the file could not be written.
	bool WriteZoneSummary(const char* outputPath);

	// Scope guard behind PROFILE_ZONE: zone statistics and the system tracer, not Tracy (the macro opens Tracy's zone
	// itself, with a source location fixed at compile time).
	class StatisticsZone
	{
	public:
		explicit StatisticsZone(const char* name)
			: m_Name(name)
			, m_StartMicroseconds(IsCollectingZoneStatistics() ? CurrentTimeMicroseconds() : 0)
		{
			platform::TraceBegin(name);
		}

		~StatisticsZone()
		{
			platform::TraceEnd();

			if (m_StartMicroseconds != 0)
			{
				RecordZone(m_Name, m_StartMicroseconds, CurrentTimeMicroseconds() - m_StartMicroseconds);
			}
		}

		StatisticsZone(const StatisticsZone&) = delete;

		StatisticsZone& operator=(const StatisticsZone&) = delete;

	private:
		const char* m_Name = nullptr;
		u64 m_StartMicroseconds = 0;
	};

	// A Tracy zone whose name is only known at run time: a Tracy "transient" zone, which copies the name into the stream.
	// Inactive (nothing sent) when Tracy is not running or `isActive` is false.
	class TracyZone
	{
	public:
		explicit TracyZone(const char* name, bool isActive = true)
#if defined(PROFILE_TRACY) && !defined(PROFILE_DISABLE)
			: m_Zone
			  (
				  __LINE__,
				  __FILE__,
				  sizeof(__FILE__) - 1,
				  "profile::TracyZone",
				  sizeof("profile::TracyZone") - 1,
				  name,
				  IsZoneSent(isActive) ? std::strlen(name) : 0,
				  -1,
				  IsZoneSent(isActive)
			  )
#endif
		{
#if !defined(PROFILE_TRACY) || defined(PROFILE_DISABLE)
			MARK_UNUSED(name);
			MARK_UNUSED(isActive);
#endif
		}

		TracyZone(const TracyZone&) = delete;

		TracyZone& operator=(const TracyZone&) = delete;

	private:
#if defined(PROFILE_TRACY) && !defined(PROFILE_DISABLE)
		// Whether the zone is sent to Tracy: it is active and the profiler runs.
		static bool IsZoneSent(bool isActive)
		{
			if (!isActive)
			{
				return false;
			}

			const bool isRunning = IsProfilerRunning();

			return isRunning;
		}

		tracy::ScopedZone m_Zone;
#endif
	};

	// A zone whose name is only known at run time (a system's or a schedule node's name), for every receiver: zone
	// statistics, the system tracer and Tracy. The name must outlive EndZoneStatistics, as for RecordZone.
	class Zone
	{
	public:
		explicit Zone(const char* name)
			: m_Statistics(name)
			, m_Tracy(name)
		{
		}

		Zone(const Zone&) = delete;

		Zone& operator=(const Zone&) = delete;

	private:
		StatisticsZone m_Statistics;
		TracyZone m_Tracy;
	};
} // namespace profile

#define PROFILE_CONCAT_INNER(a, b) a ## b
#define PROFILE_CONCAT(a, b) PROFILE_CONCAT_INNER(a, b)

#if defined(PROFILE_DISABLE)
#define PROFILE_ZONE(name) ((void)0)
#define PROFILE_FRAME() ((void)0)
#define PROFILE_PLOT(name, value) ((void)0)
#else
#if defined(PROFILE_TRACY)
// Tracy is started by hand (TRACY_MANUAL_LIFETIME), so every Tracy call checks IsProfilerRunning first.
// The zone variable is named after the line, so two zones may share a scope.
#define PROFILE_TRACY_ZONE(name) ZoneNamedN(PROFILE_CONCAT(profileTracyZone_, __LINE__), name, ::profile::IsProfilerRunning())
#define PROFILE_TRACY_FRAME()           \
	if (::profile::IsProfilerRunning()) \
	{                                   \
		FrameMark;                      \
	}
#define PROFILE_TRACY_PLOT(name, value)              \
	if (::profile::IsProfilerRunning())              \
	{                                                \
		TracyPlot(name, static_cast<double>(value)); \
	}
#else
#define PROFILE_TRACY_ZONE(name)
#define PROFILE_TRACY_FRAME()
#define PROFILE_TRACY_PLOT(name, value)
#endif

// Times the rest of the enclosing scope. `name` is a string literal.
#define PROFILE_ZONE(name)    \
	PROFILE_TRACY_ZONE(name); \
	::profile::StatisticsZone PROFILE_CONCAT(profileZone_, __LINE__)(name)

// Marks the end of a frame (Tracy's frame bar; zone statistics have no frames).
#define PROFILE_FRAME()        \
	do                         \
	{                          \
		PROFILE_TRACY_FRAME(); \
	} while (false)

// Records a numeric series (draw calls, bytes, ...) in Tracy and the system tracer. `name` is a string literal.
#define PROFILE_PLOT(name, value)                                  \
	do                                                             \
	{                                                              \
		PROFILE_TRACY_PLOT(name, value);                           \
		::platform::TraceCounter((name), static_cast<i64>(value)); \
	} while (false)
#endif
