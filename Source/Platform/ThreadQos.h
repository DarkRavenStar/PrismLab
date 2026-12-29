// Source/Platform/ThreadQos.h
// Thread roles, priority and core placement, plus the Android frame hint session (ADPF).
// Plain records, the role policy table is data; behaviour is free functions over the PlatformContext.
// Call ApplyThreadRole on the thread that should change (every backend affects the calling thread only).

#pragma once

#include <span>

#include "Platform/PlatformConfig.h"

namespace platform
{
	struct PlatformContext;

	// What a thread is for. The role decides priority and core class through GetThreadRolePolicy.
	enum class ThreadRole : u8
	{
		MAIN,
		RENDER,
		JOB_WORKER,
		STREAMING, // file and asset loading
		BACKGROUND, // compression, shader compilation, anything that may take a long time
		THREAD_ROLE_COUNT,
	};

	// Order and meaning as OpenHarmony/HarmonyOS QoS_Level (QOS_BACKGROUND .. QOS_USER_INTERACTIVE); other platforms map it.
	enum class ThreadPriority : u8
	{
		BACKGROUND,
		UTILITY,
		DEFAULT,
		USER_INITIATED,
		DEADLINE_REQUEST,
		USER_INTERACTIVE,
	};

	enum class CoreClass : u8
	{
		ANY,
		PERFORMANCE, // big cores
		EFFICIENCY, // LITTLE cores
	};

	struct ThreadRolePolicy
	{
		ThreadPriority m_Priority = ThreadPriority::DEFAULT;
		CoreClass m_CoreClass = CoreClass::ANY;
		// Windows EcoQoS: true only for roles that may run slow to save power
		bool m_AllowPowerThrottling = false;
	};

	// Which logical cores are fast and which are efficient. Bit i is logical core i; at most 64 cores are described.
	struct CPUTopology
	{
		u64 m_PerformanceMask = 0;
		u64 m_EfficiencyMask = 0; // 0 on a machine whose cores are all alike
		u32 m_CoreCount = 0;
	};

	// One input row of the classifier. The score is any "higher is faster" number: the maximum frequency in kilohertz or
	// cpu_capacity on Linux and Android, (EfficiencyClass + 1) * 100 on Windows.
	struct CPUCoreScore
	{
		u32 m_CoreIndex = 0;
		u32 m_Score = 0;
	};

	// Policy table lookup (pure).
	ThreadRolePolicy GetThreadRolePolicy(ThreadRole role);

	// Splits cores into performance and efficiency: a core is efficiency when its score is below three quarters of the
	// best score. All scores equal (or fewer than 2 cores) gives an empty efficiency mask. Cores with an index of 64 or
	// more are counted but not placed in a mask. Pure.
	CPUTopology ClassifyCores(std::span<const CPUCoreScore> cores);

	// Parses the text of a sysfs file (cpu_capacity or cpuinfo_max_freq) into a score; false on anything but digits
	// followed by optional white space.
	bool ParseCoreScore(const char* text, u32& score);

	// Reads the real topology: sysfs on Linux, Android and OpenHarmony/HarmonyOS, CPU sets on Windows.
	// NOT_SUPPORTED when the system does not tell (recent Android versions often hide sysfs from apps).
	[[nodiscard]] PlatformStatus QueryCPUTopology(CPUTopology& topology);

	// Applies priority, power-throttling opt-in and core placement of `role` to the CALLING thread.
	//
	// Per system:
	//   - Windows: SetThreadPriority, SetThreadInformation(ThreadPowerThrottling), SetThreadSelectedCpuSets.
	//   - Android: setpriority on the thread, sched_setaffinity. Use the hint session for the frame threads.
	//   - OpenHarmony/HarmonyOS: OH_QoS_SetThreadQoS (core placement is the system's job there).
	//   - Linux: setpriority, sched_setaffinity.
	//
	// Errors:
	//   - PERMISSION_DENIED when the system refuses a raised priority.
	//   - The other parts of the call were still applied in that case.
	//
	// Limits:
	//   - A role is meant to be applied once per thread: a later call does not undo the first one.
	//   - Linux and Android cannot raise a lowered nice value back without privilege.
	//   - Windows keeps an earlier CPU set selection when the new role asks for no placement.
	[[nodiscard]] PlatformStatus ApplyThreadRole(const PlatformContext& context, ThreadRole role);

	// Hook for JobSystemDesc::m_WorkerStartCallback: `platformContext` is a PlatformContext*. Applies
	// ThreadRole::JOB_WORKER to the calling worker and registers its thread id for the hint session. Errors are ignored
	// on purpose (a refused priority must not stop a worker); read the status from ApplyThreadRole when it matters.
	void ApplyJobWorkerRoleCallback(void* platformContext, u32 workerIndex);

	// Operating system id of the calling thread (gettid on Linux and Android, GetCurrentThreadId on Windows).
	u32 GetCurrentThreadNativeID();

	// Names the calling thread for debuggers and system profilers: SetThreadDescription on Windows (looked up at run
	// time, it exists from Windows 10 1607), PR_SET_NAME on the Linux kernel (Linux, Android, OpenHarmony/HarmonyOS), which
	// keeps the first 15 bytes. NOT_SUPPORTED elsewhere or on an older Windows.
	[[nodiscard]] PlatformStatus SetCurrentThreadName(const char* name);

	// ---- Frame hint session (Android ADPF `APerformanceHint`; NOT_SUPPORTED elsewhere) ----------------------------------

	// Records the calling thread for the next CreateFrameHintSession / RefreshFrameHintSessionThreads. Thread safe.
	// INVALID_ARGUMENT when the table of registered threads is full.
	[[nodiscard]] PlatformStatus RegisterHintThread(PlatformContext& context);

	// Target time for one frame in nanoseconds for a refresh rate; 0 for a rate that is not positive. Pure.
	i64 GetFrameTargetNanoseconds(f32 refreshRateHertz);

	// Creates the session over the registered threads (Android 13, API 33). UNAVAILABLE when no thread is registered,
	// NOT_SUPPORTED below API 33 or when the device has no hint manager.
	[[nodiscard]] PlatformStatus CreateFrameHintSession(PlatformContext& context, i64 targetFrameNanoseconds);

	// Re-sends the registered thread list to an existing session (API 34); NOT_SUPPORTED below that.
	[[nodiscard]] PlatformStatus RefreshFrameHintSessionThreads(PlatformContext& context);

	// Call once per frame with the measured time of the frame (CPU side). The system uses it to pick core and frequency.
	[[nodiscard]] PlatformStatus ReportFrameDuration(PlatformContext& context, i64 actualFrameNanoseconds);

	// Prefer low power over speed on the session threads (Android 15, API 35); NOT_SUPPORTED below that.
	[[nodiscard]] PlatformStatus SetFrameHintPowerEfficiency(PlatformContext& context, bool preferPowerEfficiency);
} // namespace platform
