// engine/platform/PlatformContext.cpp
// Status and kind names, CreatePlatformContext / DestroyPlatformContext (Android: hint, thermal managers and session).
// Android API levels above the app's minimum are called behind __builtin_available; CMake defines
// __ANDROID_UNAVAILABLE_SYMBOLS_ARE_WEAK__ for this module so the NDK headers declare them as weak symbols.
#include <platform/PlatformContext.h>

#include <cstring>

#if PLATFORM_IS_ANDROID
#include <android/performance_hint.h>
#include <android/thermal.h>
#endif

namespace platform
{
    const char* GetPlatformStatusName(PlatformStatus status)
    {
        switch (status)
        {
        case PlatformStatus::OK:
            return "OK";
        case PlatformStatus::NOT_SUPPORTED:
            return "NOT_SUPPORTED";
        case PlatformStatus::UNAVAILABLE:
            return "UNAVAILABLE";
        case PlatformStatus::NOT_FOUND:
            return "NOT_FOUND";
        case PlatformStatus::INVALID_ARGUMENT:
            return "INVALID_ARGUMENT";
        case PlatformStatus::OUT_OF_MEMORY:
            return "OUT_OF_MEMORY";
        case PlatformStatus::PERMISSION_DENIED:
            return "PERMISSION_DENIED";
        case PlatformStatus::IO_ERROR:
            return "IO_ERROR";
        }
        return "UNKNOWN_STATUS";
    }

    const char* GetPlatformTypeName(PlatformType kind)
    {
        switch (kind)
        {
        case PlatformType::WINDOWS:
            return "Windows";
        case PlatformType::LINUX:
            return "Linux";
        case PlatformType::ANDROID_OS:
            return "Android";
        case PlatformType::HARMONY_OS:
            return "HarmonyOS";
        case PlatformType::OTHER:
            return "Other";
        }
        return "Unknown";
    }

    PlatformStatus CreatePlatformContext(const PlatformDesc& desc, PlatformContext& context)
    {
        const char* assetRoot = desc.m_AssetRootDirectory != nullptr ? desc.m_AssetRootDirectory : "";
        const std::size_t assetRootLength = std::strlen(assetRoot);
        if (assetRootLength >= ASSET_ROOT_CAPACITY)
        {
            return PlatformStatus::INVALID_ARGUMENT;
        }
        context.m_Type = GetPlatformType();
        std::memcpy(context.m_AssetRootDirectory, assetRoot, assetRootLength + 1);
        context.m_NativeAssetManager = desc.m_NativeAssetManager;
        context.m_PinPerformanceRoles = desc.m_PinPerformanceRoles;
        context.m_ThermalChangedCallback = desc.m_ThermalChangedCallback;
        context.m_ThermalChangedUserData = desc.m_ThermalChangedUserData;
        context.m_LastThermalState = ThermalState{};
        context.m_HarmonyThermalLevel.store(-1);
        context.m_HintThreadCount.store(0);
        context.m_PerformanceHintManager = nullptr;
        context.m_PerformanceHintSession = nullptr;
        context.m_ThermalManager = nullptr;
        context.m_CpuTopology = CpuTopology{};
        QueryCpuTopology(context.m_CpuTopology);  // NOT_SUPPORTED leaves the topology empty: no core placement

#if PLATFORM_IS_ANDROID
        if (__builtin_available(android 33, *))
        {
            context.m_PerformanceHintManager = APerformanceHint_getManager();
        }
        if (__builtin_available(android 30, *))
        {
            context.m_ThermalManager = AThermal_acquireManager();
        }
#endif
        return PlatformStatus::OK;
    }

    void DestroyPlatformContext(PlatformContext& context)
    {
#if PLATFORM_IS_ANDROID
        if (context.m_PerformanceHintSession != nullptr)
        {
            if (__builtin_available(android 33, *))
            {
                APerformanceHint_closeSession(static_cast<APerformanceHintSession*>(context.m_PerformanceHintSession));
            }
        }
        if (context.m_ThermalManager != nullptr)
        {
            if (__builtin_available(android 30, *))
            {
                AThermal_releaseManager(static_cast<AThermalManager*>(context.m_ThermalManager));
            }
        }
        // The hint manager is owned by the system; there is nothing to release.
#endif
        context.m_PerformanceHintSession = nullptr;
        context.m_PerformanceHintManager = nullptr;
        context.m_ThermalManager = nullptr;
        context.m_NativeAssetManager = nullptr;
    }
}  // namespace platform
