// engine/platform/include/platform/PlatformConfig.h
// Compile-time platform selection, the platform kind and the one error enum every platform call returns.
// Paradigm: DOD. Macros and plain enums only; this header includes no platform header.
#pragma once

#include <core/BasicTypes.h>

// Exactly one of these is 1. HarmonyOS and Android are tested first because both also define __linux__.
#if defined(__OHOS__)
#define PLATFORM_IS_HARMONY 1
#else
#define PLATFORM_IS_HARMONY 0
#endif

#if defined(__ANDROID__) && !PLATFORM_IS_HARMONY
#define PLATFORM_IS_ANDROID 1
#else
#define PLATFORM_IS_ANDROID 0
#endif

#if defined(_WIN32)
#define PLATFORM_IS_WINDOWS 1
#else
#define PLATFORM_IS_WINDOWS 0
#endif

#if defined(__linux__) && !PLATFORM_IS_ANDROID && !PLATFORM_IS_HARMONY
#define PLATFORM_IS_LINUX 1
#else
#define PLATFORM_IS_LINUX 0
#endif

#define PLATFORM_IS_MOBILE (PLATFORM_IS_ANDROID || PLATFORM_IS_HARMONY)

// Any platform with the Linux kernel interfaces (sysfs, sched_setaffinity, mmap): Linux, Android, HarmonyOS.
#define PLATFORM_HAS_LINUX_KERNEL (PLATFORM_IS_LINUX || PLATFORM_IS_ANDROID || PLATFORM_IS_HARMONY)

namespace platform
{
    // The platform this binary was built for. Names avoid ANDROID and linux, which toolchains define as macros.
    enum class PlatformKind : u8
    {
        WINDOWS,
        LINUX,
        ANDROID_OS,
        HARMONY_OS,
        OTHER,
    };

    constexpr PlatformKind GetPlatformKind()
    {
#if PLATFORM_IS_WINDOWS
        return PlatformKind::WINDOWS;
#elif PLATFORM_IS_ANDROID
        return PlatformKind::ANDROID_OS;
#elif PLATFORM_IS_HARMONY
        return PlatformKind::HARMONY_OS;
#elif PLATFORM_IS_LINUX
        return PlatformKind::LINUX;
#else
        return PlatformKind::OTHER;
#endif
    }

    // Explicit error value of every call in this module; no exceptions, no errno leaking out.
    enum class PlatformStatus : u8
    {
        OK,
        NOT_SUPPORTED,  // this platform (or this OS version) has no such facility
        UNAVAILABLE,  // supported in principle, but the facility is not set up (no handle in the context, no session)
        NOT_FOUND,
        INVALID_ARGUMENT,
        OUT_OF_MEMORY,
        PERMISSION_DENIED,
        IO_ERROR,
    };

    const char* GetPlatformStatusName(PlatformStatus status);
    const char* GetPlatformKindName(PlatformKind kind);
}  // namespace platform
