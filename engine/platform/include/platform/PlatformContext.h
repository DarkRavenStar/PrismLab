// engine/platform/include/platform/PlatformContext.h
// The one object the application creates and passes down: native handles and state of every platform facility.
// Paradigm: DOD. A plain record plus Create/Destroy free functions. No globals: every platform call that needs state takes it.
// Not copyable (it holds atomics); pass it by reference or pointer.
#pragma once

#include <atomic>

#include <platform/Assets.h>
#include <platform/PlatformConfig.h>
#include <platform/Thermal.h>
#include <platform/ThreadQos.h>

namespace platform
{
    constexpr u32 ASSET_ROOT_CAPACITY = 512;
    constexpr u32 HINT_THREAD_CAPACITY = 64;

    // What the application tells the layer at start-up.
    struct PlatformDesc
    {
        const char* m_AssetRootDirectory = "";  // desktop: folder that holds the bundled data; ignored on mobile
        void* m_NativeAssetManager = nullptr;  // Android AAssetManager*, HarmonyOS NativeResourceManager*
        // Pin PERFORMANCE roles to the big cores as well (EFFICIENCY roles are always kept on the LITTLE cores).
        // Off by default: the scheduler and the hint session place the big-core roles better than a fixed mask.
        bool m_PinPerformanceRoles = false;
        ThermalChangedCallback m_ThermalChangedCallback = nullptr;
        void* m_ThermalChangedUserData = nullptr;
    };

    struct PlatformContext
    {
        PlatformKind m_Kind = GetPlatformKind();
        char m_AssetRootDirectory[ASSET_ROOT_CAPACITY] = {};
        void* m_NativeAssetManager = nullptr;
        // Android: APerformanceHintManager*, APerformanceHintSession*, AThermalManager*. Null elsewhere.
        void* m_PerformanceHintManager = nullptr;
        void* m_PerformanceHintSession = nullptr;
        void* m_ThermalManager = nullptr;
        CpuTopology m_CpuTopology;
        bool m_PinPerformanceRoles = false;
        ThermalState m_LastThermalState;
        ThermalChangedCallback m_ThermalChangedCallback = nullptr;
        void* m_ThermalChangedUserData = nullptr;
        // HarmonyOS level from the event, -1 = none received yet. Written by the event thread, read by PollThermalState.
        std::atomic<i32> m_HarmonyThermalLevel{ -1 };
        // Thread ids for the hint session, filled by RegisterHintThread / ApplyJobWorkerRoleCallback.
        std::atomic<u32> m_HintThreadCount{ 0 };
        std::atomic<u32> m_HintThreadIds[HINT_THREAD_CAPACITY] = {};
    };

    // Fills `context` from `desc`, reads the CPU topology and, on Android, acquires the hint and thermal managers.
    // Missing optional facilities are not errors (the fields stay null and the calls return NOT_SUPPORTED or UNAVAILABLE).
    // INVALID_ARGUMENT when the asset root does not fit. The context must stay at its address after this call.
    PlatformStatus CreatePlatformContext(const PlatformDesc& desc, PlatformContext& context);

    // Closes the hint session and releases the managers. The context may be reused with CreatePlatformContext.
    void DestroyPlatformContext(PlatformContext& context);
}  // namespace platform
