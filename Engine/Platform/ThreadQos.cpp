// Engine/Platform/ThreadQos.cpp
// Role policy table, core classification (pure), per-platform thread priority and core placement, Android hint session.
// Sections: pure logic, Windows, Linux kernel family (Linux, Android, HarmonyOS), Android hint session, public entry points.
#include "Platform/ThreadQos.h"

#include <cstdio>
#include <cstring>

#include "Platform/PlatformContext.h"

#if PLATFORM_IS_WINDOWS
#include <vector>

#include <windows.h>
#elif PLATFORM_HAS_LINUX_KERNEL
#include <cerrno>

#include <sched.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <unistd.h>
#endif

#if PLATFORM_IS_HARMONY
#include <qos/qos.h>
#endif

#if PLATFORM_IS_ANDROID
#include <android/performance_hint.h>
#endif

namespace
{
    // One role per row, in ThreadRole order. Main and render want the fastest response; job workers a bit less so the
    // frame threads win a contended core; streaming is ordinary; background work yields to everything and may be slow.
    constexpr platform::ThreadRolePolicy ROLE_POLICIES[] = {
        { .m_Priority = platform::ThreadPriority::USER_INTERACTIVE,
          .m_CoreClass = platform::CoreClass::PERFORMANCE,
          .m_AllowPowerThrottling = false },
        { .m_Priority = platform::ThreadPriority::USER_INTERACTIVE,
          .m_CoreClass = platform::CoreClass::PERFORMANCE,
          .m_AllowPowerThrottling = false },
        { .m_Priority = platform::ThreadPriority::USER_INITIATED,
          .m_CoreClass = platform::CoreClass::PERFORMANCE,
          .m_AllowPowerThrottling = false },
        { .m_Priority = platform::ThreadPriority::DEFAULT,
          .m_CoreClass = platform::CoreClass::ANY,
          .m_AllowPowerThrottling = false },
        { .m_Priority = platform::ThreadPriority::BACKGROUND,
          .m_CoreClass = platform::CoreClass::EFFICIENCY,
          .m_AllowPowerThrottling = true },
    };
    static_assert(sizeof(ROLE_POLICIES) / sizeof(ROLE_POLICIES[0]) ==
                      static_cast<std::size_t>(platform::ThreadRole::THREAD_ROLE_COUNT),
                  "one policy row per thread role");

    constexpr u32 MAX_MASKED_CORES = 64;  // a core mask is one u64
    constexpr u32 EFFICIENCY_SCORE_PERCENT = 75;  // below this share of the best score a core is an efficiency core
    constexpr u32 PERCENT_SCALE = 100;
    constexpr i64 NANOSECONDS_PER_SECOND = 1000000000;

    constexpr u64 GetCoreBit(u32 coreIndex)
    {
        return coreIndex < MAX_MASKED_CORES ? (1ull << coreIndex) : 0ull;
    }

    // Which part of the mask a role is placed on, honouring the pin option. ANY and unpinned PERFORMANCE give 0 = leave alone.
    [[maybe_unused]] u64 GetRoleCoreMask(const platform::PlatformContext& context, const platform::ThreadRolePolicy& policy)
    {
        if (policy.m_CoreClass == platform::CoreClass::EFFICIENCY)
        {
            return context.m_CpuTopology.m_EfficiencyMask;
        }
        if (policy.m_CoreClass == platform::CoreClass::PERFORMANCE && context.m_PinPerformanceRoles)
        {
            return context.m_CpuTopology.m_PerformanceMask;
        }
        return 0;
    }

#if PLATFORM_IS_WINDOWS
    constexpr u32 WINDOWS_EFFICIENCY_CLASS_STEP = 100;  // score = (EfficiencyClass + 1) * step

    // Windows priority per ThreadPriority. TIME_CRITICAL is never used: it can starve the system.
    constexpr int WINDOWS_PRIORITIES[] = {
        THREAD_PRIORITY_LOWEST,        // BACKGROUND
        THREAD_PRIORITY_BELOW_NORMAL,  // UTILITY
        THREAD_PRIORITY_NORMAL,        // DEFAULT
        THREAD_PRIORITY_ABOVE_NORMAL,  // USER_INITIATED
        THREAD_PRIORITY_HIGHEST,       // DEADLINE_REQUEST
        THREAD_PRIORITY_HIGHEST,       // USER_INTERACTIVE
    };

    // Calls `visit(const SYSTEM_CPU_SET_INFORMATION&)` for every CPU set of processor group 0. False if the query failed.
    template <typename Visitor>
    bool VisitCpuSets(Visitor visit)
    {
        ULONG byteCount = 0;
        GetSystemCpuSetInformation(nullptr, 0, &byteCount, GetCurrentProcess(), 0);
        if (byteCount == 0)
        {
            return false;
        }
        std::vector<unsigned char> buffer(byteCount);
        auto* first = reinterpret_cast<SYSTEM_CPU_SET_INFORMATION*>(buffer.data());
        if (!GetSystemCpuSetInformation(first, byteCount, &byteCount, GetCurrentProcess(), 0))
        {
            return false;
        }
        for (ULONG offset = 0; offset < byteCount;)
        {
            const auto* entry = reinterpret_cast<const SYSTEM_CPU_SET_INFORMATION*>(buffer.data() + offset);
            if (entry->Size == 0)
            {
                break;
            }
            if (entry->Type == CpuSetInformation && entry->CpuSet.Group == 0)
            {
                visit(*entry);
            }
            offset += entry->Size;
        }
        return true;
    }

    platform::PlatformStatus ApplyRoleWindows(const platform::PlatformContext& context,
                                              const platform::ThreadRolePolicy& policy)
    {
        HANDLE thread = GetCurrentThread();
        platform::PlatformStatus result = platform::PlatformStatus::OK;
        if (!SetThreadPriority(thread, WINDOWS_PRIORITIES[static_cast<std::size_t>(policy.m_Priority)]))
        {
            result = platform::PlatformStatus::PERMISSION_DENIED;
        }
        // EcoQoS: ControlMask says "I decide", StateMask says "throttle me". Zero state = never throttle this thread.
        THREAD_POWER_THROTTLING_STATE throttling = {};
        throttling.Version = THREAD_POWER_THROTTLING_CURRENT_VERSION;
        throttling.ControlMask = THREAD_POWER_THROTTLING_EXECUTION_SPEED;
        throttling.StateMask = policy.m_AllowPowerThrottling ? THREAD_POWER_THROTTLING_EXECUTION_SPEED : 0;
        SetThreadInformation(thread, ThreadPowerThrottling, &throttling, sizeof(throttling));

        const u64 coreMask = GetRoleCoreMask(context, policy);
        if (coreMask != 0)
        {
            std::vector<ULONG> cpuSetIds;
            VisitCpuSets(
                [&](const SYSTEM_CPU_SET_INFORMATION& entry)
                {
                    if ((coreMask & GetCoreBit(entry.CpuSet.LogicalProcessorIndex)) != 0)
                    {
                        cpuSetIds.push_back(entry.CpuSet.Id);
                    }
                }
            );
            if (!cpuSetIds.empty() && !SetThreadSelectedCpuSets(thread, cpuSetIds.data(), static_cast<ULONG>(cpuSetIds.size())))
            {
                result = platform::PlatformStatus::PERMISSION_DENIED;
            }
        }
        return result;
    }

    platform::PlatformStatus QueryTopologyWindows(platform::CpuTopology& topology)
    {
        std::vector<platform::CpuCoreScore> scores;
        const bool didQuery = VisitCpuSets(
            [&](const SYSTEM_CPU_SET_INFORMATION& entry)
            {
                scores.push_back({ .m_CoreIndex = entry.CpuSet.LogicalProcessorIndex,
                                   .m_Score = (static_cast<u32>(entry.CpuSet.EfficiencyClass) + 1u) *
                                              WINDOWS_EFFICIENCY_CLASS_STEP });
            }
        );
        if (!didQuery || scores.empty())
        {
            return platform::PlatformStatus::NOT_SUPPORTED;
        }
        topology = platform::ClassifyCores(scores);
        return platform::PlatformStatus::OK;
    }

#elif PLATFORM_HAS_LINUX_KERNEL

    constexpr u32 SYSFS_PATH_CAPACITY = 128;
    constexpr u32 SYSFS_TEXT_CAPACITY = 32;

    // nice value per ThreadPriority (19 = lowest, negative = needs privilege and is refused for apps; that is reported).
    [[maybe_unused]] constexpr int NICE_BY_PRIORITY[] = { 19, 10, 0, -2, -5, -8 };

    bool ReadSysfsScore(const char* path, u32& score)
    {
        std::FILE* file = std::fopen(path, "r");
        if (file == nullptr)
        {
            return false;
        }
        char text[SYSFS_TEXT_CAPACITY] = {};
        const std::size_t length = std::fread(text, 1, sizeof(text) - 1, file);
        std::fclose(file);
        text[length] = '\0';
        return platform::ParseCoreScore(text, score);
    }

    platform::PlatformStatus QueryTopologySysfs(platform::CpuTopology& topology)
    {
        const long configured = sysconf(_SC_NPROCESSORS_CONF);
        const u32 coreCount = configured > 0 ? static_cast<u32>(configured) : 0u;
        platform::CpuCoreScore scores[MAX_MASKED_CORES];
        u32 scoreCount = 0;
        for (u32 core = 0; core < coreCount && core < MAX_MASKED_CORES; ++core)
        {
            char path[SYSFS_PATH_CAPACITY];
            u32 score = 0;
            // cpu_capacity is normalised by the kernel (1024 = fastest core) and is the better input; the maximum frequency
            // is the fallback. Either file may be hidden from apps by SELinux, then the core is skipped.
            std::snprintf(path, sizeof(path), "/sys/devices/system/cpu/cpu%u/cpu_capacity", core);
            bool didRead = ReadSysfsScore(path, score);
            if (!didRead)
            {
                std::snprintf(path, sizeof(path), "/sys/devices/system/cpu/cpu%u/cpufreq/cpuinfo_max_freq", core);
                didRead = ReadSysfsScore(path, score);
            }
            if (didRead)
            {
                scores[scoreCount++] = { .m_CoreIndex = core, .m_Score = score };
            }
        }
        if (scoreCount == 0)
        {
            return platform::PlatformStatus::NOT_SUPPORTED;
        }
        topology = platform::ClassifyCores(std::span<const platform::CpuCoreScore>(scores, scoreCount));
        return platform::PlatformStatus::OK;
    }

    long GetKernelThreadId()
    {
        return static_cast<long>(syscall(SYS_gettid));
    }

#if !PLATFORM_IS_HARMONY
    platform::PlatformStatus ApplyRoleLinuxKernel(const platform::PlatformContext& context,
                                                  const platform::ThreadRolePolicy& policy)
    {
        platform::PlatformStatus result = platform::PlatformStatus::OK;
        const int niceValue = NICE_BY_PRIORITY[static_cast<std::size_t>(policy.m_Priority)];
        if (setpriority(PRIO_PROCESS, static_cast<id_t>(GetKernelThreadId()), niceValue) != 0)
        {
            result = platform::PlatformStatus::PERMISSION_DENIED;
        }
        const u64 coreMask = GetRoleCoreMask(context, policy);
        if (coreMask != 0)
        {
            cpu_set_t set;
            CPU_ZERO(&set);
            for (u32 core = 0; core < MAX_MASKED_CORES; ++core)
            {
                if ((coreMask & GetCoreBit(core)) != 0)
                {
                    CPU_SET(core, &set);
                }
            }
            // pid 0 = the calling thread on Linux and Android.
            if (sched_setaffinity(0, sizeof(set), &set) != 0)
            {
                result = platform::PlatformStatus::PERMISSION_DENIED;
            }
        }
        return result;
    }
#endif

#if PLATFORM_IS_HARMONY
    // ThreadPriority has the same order as QoS_Level; the asserts fail the build if either side changes.
    static_assert(static_cast<int>(platform::ThreadPriority::BACKGROUND) == QOS_BACKGROUND);
    static_assert(static_cast<int>(platform::ThreadPriority::UTILITY) == QOS_UTILITY);
    static_assert(static_cast<int>(platform::ThreadPriority::DEFAULT) == QOS_DEFAULT);
    static_assert(static_cast<int>(platform::ThreadPriority::USER_INITIATED) == QOS_USER_INITIATED);
    static_assert(static_cast<int>(platform::ThreadPriority::DEADLINE_REQUEST) == QOS_DEADLINE_REQUEST);
    static_assert(static_cast<int>(platform::ThreadPriority::USER_INTERACTIVE) == QOS_USER_INTERACTIVE);

    // The system places the thread on a core class from the QoS level; there is no affinity call to make.
    platform::PlatformStatus ApplyRoleHarmony(const platform::ThreadRolePolicy& policy)
    {
        const int result = OH_QoS_SetThreadQoS(static_cast<QoS_Level>(policy.m_Priority));
        return result == 0 ? platform::PlatformStatus::OK : platform::PlatformStatus::INVALID_ARGUMENT;
    }
#endif
#endif

    // Reads the registered thread ids; slots still holding 0 (registration in flight) are skipped.
    [[maybe_unused]] u32 CollectHintThreads(const platform::PlatformContext& context, i32* ids, u32 idCapacity)
    {
        const u32 registered = context.m_HintThreadCount.load(std::memory_order_acquire);
        u32 count = 0;
        for (u32 slot = 0; slot < registered && slot < platform::HINT_THREAD_CAPACITY && count < idCapacity; ++slot)
        {
            const u32 id = context.m_HintThreadIds[slot].load(std::memory_order_acquire);
            if (id != 0)
            {
                ids[count++] = static_cast<i32>(id);
            }
        }
        return count;
    }
}  // namespace

namespace platform
{
    ThreadRolePolicy GetThreadRolePolicy(ThreadRole role)
    {
        const std::size_t index = static_cast<std::size_t>(role);
        if (index >= static_cast<std::size_t>(ThreadRole::THREAD_ROLE_COUNT))
        {
            return ThreadRolePolicy{};
        }
        return ROLE_POLICIES[index];
    }

    CpuTopology ClassifyCores(std::span<const CpuCoreScore> cores)
    {
        CpuTopology topology;
        topology.m_CoreCount = static_cast<u32>(cores.size());
        u32 bestScore = 0;
        for (const CpuCoreScore& core : cores)
        {
            bestScore = core.m_Score > bestScore ? core.m_Score : bestScore;
        }
        for (const CpuCoreScore& core : cores)
        {
            // 64-bit multiply: a frequency in kilohertz times 100 would overflow 32 bits on a 40 GHz part, but the type is
            // kept wide so a bad input cannot wrap.
            const bool isEfficiency = static_cast<u64>(core.m_Score) * PERCENT_SCALE <
                                      static_cast<u64>(bestScore) * EFFICIENCY_SCORE_PERCENT;
            if (isEfficiency)
            {
                topology.m_EfficiencyMask |= GetCoreBit(core.m_CoreIndex);
            }
            else
            {
                topology.m_PerformanceMask |= GetCoreBit(core.m_CoreIndex);
            }
        }
        return topology;
    }

    bool ParseCoreScore(const char* text, u32& score)
    {
        if (text == nullptr)
        {
            return false;
        }
        u64 value = 0;
        u32 digitCount = 0;
        const char* cursor = text;
        for (; *cursor >= '0' && *cursor <= '9'; ++cursor)
        {
            value = value * 10 + static_cast<u64>(*cursor - '0');
            ++digitCount;
            if (value > 0xFFFFFFFFull)
            {
                return false;
            }
        }
        if (digitCount == 0)
        {
            return false;
        }
        for (; *cursor != '\0'; ++cursor)
        {
            if (*cursor != ' ' && *cursor != '\n' && *cursor != '\r' && *cursor != '\t')
            {
                return false;
            }
        }
        score = static_cast<u32>(value);
        return true;
    }

    PlatformStatus QueryCpuTopology(CpuTopology& topology)
    {
#if PLATFORM_IS_WINDOWS
        return QueryTopologyWindows(topology);
#elif PLATFORM_HAS_LINUX_KERNEL
        return QueryTopologySysfs(topology);
#else
        MARK_UNUSED(topology);
        return PlatformStatus::NOT_SUPPORTED;
#endif
    }

    PlatformStatus ApplyThreadRole(const PlatformContext& context, ThreadRole role)
    {
        if (static_cast<std::size_t>(role) >= static_cast<std::size_t>(ThreadRole::THREAD_ROLE_COUNT))
        {
            return PlatformStatus::INVALID_ARGUMENT;
        }
        const ThreadRolePolicy policy = GetThreadRolePolicy(role);
#if PLATFORM_IS_WINDOWS
        return ApplyRoleWindows(context, policy);
#elif PLATFORM_IS_HARMONY
        MARK_UNUSED(context);
        return ApplyRoleHarmony(policy);
#elif PLATFORM_HAS_LINUX_KERNEL
        return ApplyRoleLinuxKernel(context, policy);
#else
        MARK_UNUSED(context);
        MARK_UNUSED(policy);
        return PlatformStatus::NOT_SUPPORTED;
#endif
    }

    u32 GetCurrentThreadNativeId()
    {
#if PLATFORM_IS_WINDOWS
        return static_cast<u32>(GetCurrentThreadId());
#elif PLATFORM_HAS_LINUX_KERNEL
        return static_cast<u32>(GetKernelThreadId());
#else
        return 0;
#endif
    }

    PlatformStatus SetCurrentThreadName(const char* name)
    {
        if (name == nullptr)
        {
            return PlatformStatus::INVALID_ARGUMENT;
        }
#if PLATFORM_IS_WINDOWS
        // Looked up by name: the function is newer than some SDK headers (MinGW) and than Windows 10 before 1607.
        using SetThreadDescriptionFunction = HRESULT(WINAPI*)(HANDLE, PCWSTR);
        static const SetThreadDescriptionFunction setThreadDescription = reinterpret_cast<SetThreadDescriptionFunction>
        (
            reinterpret_cast<void*>(GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "SetThreadDescription"))
        );
        if (setThreadDescription == nullptr)
        {
            return PlatformStatus::NOT_SUPPORTED;
        }
        constexpr int THREAD_NAME_CAPACITY = 64;  // characters kept, the NUL included; longer names are cut
        wchar_t wideName[THREAD_NAME_CAPACITY] = {};
        const int length = MultiByteToWideChar(CP_UTF8, 0, name, -1, wideName, THREAD_NAME_CAPACITY - 1);
        if (length == 0)
        {
            return PlatformStatus::INVALID_ARGUMENT;
        }
        return SUCCEEDED(setThreadDescription(GetCurrentThread(), wideName)) ? PlatformStatus::OK
                                                                             : PlatformStatus::UNAVAILABLE;
#elif PLATFORM_HAS_LINUX_KERNEL
        return prctl(PR_SET_NAME, name, 0, 0, 0) == 0 ? PlatformStatus::OK : PlatformStatus::INVALID_ARGUMENT;
#else
        return PlatformStatus::NOT_SUPPORTED;
#endif
    }

    void ApplyJobWorkerRoleCallback(void* platformContext, u32 workerIndex)
    {
        MARK_UNUSED(workerIndex);
        if (platformContext == nullptr)
        {
            return;
        }
        PlatformContext& context = *static_cast<PlatformContext*>(platformContext);
        ApplyThreadRole(context, ThreadRole::JOB_WORKER);
        RegisterHintThread(context);
    }

    PlatformStatus RegisterHintThread(PlatformContext& context)
    {
        const u32 threadId = GetCurrentThreadNativeId();
        if (threadId == 0)
        {
            return PlatformStatus::NOT_SUPPORTED;
        }
        const u32 registered = context.m_HintThreadCount.load(std::memory_order_acquire);
        for (u32 slot = 0; slot < registered && slot < HINT_THREAD_CAPACITY; ++slot)
        {
            if (context.m_HintThreadIds[slot].load(std::memory_order_acquire) == threadId)
            {
                return PlatformStatus::OK;
            }
        }
        u32 slot = registered;
        while (slot < HINT_THREAD_CAPACITY && !context.m_HintThreadCount.compare_exchange_weak(slot, slot + 1))
        {
            // compare_exchange_weak reloads `slot` on failure; loop until the claim succeeds or the table is full.
        }
        if (slot >= HINT_THREAD_CAPACITY)
        {
            return PlatformStatus::INVALID_ARGUMENT;
        }
        context.m_HintThreadIds[slot].store(threadId, std::memory_order_release);
        return PlatformStatus::OK;
    }

    i64 GetFrameTargetNanoseconds(f32 refreshRateHertz)
    {
        if (!(refreshRateHertz > 0.0f))
        {
            return 0;
        }
        return static_cast<i64>(static_cast<f64>(NANOSECONDS_PER_SECOND) / static_cast<f64>(refreshRateHertz));
    }

#if PLATFORM_IS_ANDROID
    PlatformStatus CreateFrameHintSession(PlatformContext& context, i64 targetFrameNanoseconds)
    {
        if (targetFrameNanoseconds <= 0)
        {
            return PlatformStatus::INVALID_ARGUMENT;
        }
        if (__builtin_available(android 33, *))
        {
            if (context.m_PerformanceHintManager == nullptr)
            {
                return PlatformStatus::NOT_SUPPORTED;
            }
            i32 ids[HINT_THREAD_CAPACITY];
            const u32 count = CollectHintThreads(context, ids, HINT_THREAD_CAPACITY);
            if (count == 0)
            {
                return PlatformStatus::UNAVAILABLE;
            }
            if (context.m_PerformanceHintSession != nullptr)
            {
                APerformanceHint_closeSession(static_cast<APerformanceHintSession*>(context.m_PerformanceHintSession));
                context.m_PerformanceHintSession = nullptr;
            }
            APerformanceHintSession* session = APerformanceHint_createSession(
                static_cast<APerformanceHintManager*>(context.m_PerformanceHintManager), ids, count, targetFrameNanoseconds
            );
            context.m_PerformanceHintSession = session;
            return session != nullptr ? PlatformStatus::OK : PlatformStatus::UNAVAILABLE;
        }
        return PlatformStatus::NOT_SUPPORTED;
    }

    PlatformStatus RefreshFrameHintSessionThreads(PlatformContext& context)
    {
        if (context.m_PerformanceHintSession == nullptr)
        {
            return PlatformStatus::UNAVAILABLE;
        }
        if (__builtin_available(android 34, *))
        {
            i32 ids[HINT_THREAD_CAPACITY];
            const u32 count = CollectHintThreads(context, ids, HINT_THREAD_CAPACITY);
            if (count == 0)
            {
                return PlatformStatus::UNAVAILABLE;
            }
            // pid_t is int on Android, so the i32 ids are passed as they are.
            static_assert(sizeof(pid_t) == sizeof(i32));
            const int result = APerformanceHint_setThreads(
                static_cast<APerformanceHintSession*>(context.m_PerformanceHintSession), reinterpret_cast<const pid_t*>(ids), count
            );
            return result == 0 ? PlatformStatus::OK : PlatformStatus::IO_ERROR;
        }
        return PlatformStatus::NOT_SUPPORTED;
    }

    PlatformStatus ReportFrameDuration(PlatformContext& context, i64 actualFrameNanoseconds)
    {
        if (context.m_PerformanceHintSession == nullptr)
        {
            return PlatformStatus::UNAVAILABLE;
        }
        if (actualFrameNanoseconds <= 0)
        {
            return PlatformStatus::INVALID_ARGUMENT;
        }
        if (__builtin_available(android 33, *))
        {
            const int result = APerformanceHint_reportActualWorkDuration(
                static_cast<APerformanceHintSession*>(context.m_PerformanceHintSession), actualFrameNanoseconds
            );
            return result == 0 ? PlatformStatus::OK : PlatformStatus::IO_ERROR;
        }
        return PlatformStatus::NOT_SUPPORTED;
    }

    PlatformStatus SetFrameHintPowerEfficiency(PlatformContext& context, bool preferPowerEfficiency)
    {
        if (context.m_PerformanceHintSession == nullptr)
        {
            return PlatformStatus::UNAVAILABLE;
        }
        if (__builtin_available(android 35, *))
        {
            const int result = APerformanceHint_setPreferPowerEfficiency(
                static_cast<APerformanceHintSession*>(context.m_PerformanceHintSession), preferPowerEfficiency
            );
            return result == 0 ? PlatformStatus::OK : PlatformStatus::IO_ERROR;
        }
        return PlatformStatus::NOT_SUPPORTED;
    }
#else
    // Windows, Linux and HarmonyOS have no frame hint session: HarmonyOS places threads by QoS level, Windows by priority.
    PlatformStatus CreateFrameHintSession(PlatformContext&, i64)
    {
        return PlatformStatus::NOT_SUPPORTED;
    }

    PlatformStatus RefreshFrameHintSessionThreads(PlatformContext&)
    {
        return PlatformStatus::NOT_SUPPORTED;
    }

    PlatformStatus ReportFrameDuration(PlatformContext&, i64)
    {
        return PlatformStatus::NOT_SUPPORTED;
    }

    PlatformStatus SetFrameHintPowerEfficiency(PlatformContext&, bool)
    {
        return PlatformStatus::NOT_SUPPORTED;
    }
#endif
}  // namespace platform
