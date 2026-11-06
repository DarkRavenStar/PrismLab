# engine::platform

A thin platform layer for what SDL does not give an application on Windows, Android and HarmonyOS: thread priority and core placement, system trace markers, thermal state, access to bundled data, and virtual memory.
SDL stays responsible for the window, input, audio and the app lifecycle; this module only adds the calls SDL has no equivalent for.

Each call has a desktop implementation (Windows, Linux) and the two mobile ones, chosen at compile time from the compiler's predefined macros (`_WIN32`, `__ANDROID__`, `__OHOS__`, `__linux__`).
Headers include no platform header.
Every call returns a `platform::PlatformStatus` (`OK`, `NOT_SUPPORTED`, `UNAVAILABLE`, `NOT_FOUND`, `INVALID_ARGUMENT`, `OUT_OF_MEMORY`, `PERMISSION_DENIED`, `IO_ERROR`); nothing throws.
There are no globals: the application creates one `platform::PlatformContext` and passes it to the calls that need state.

> **Status:** the mobile back ends were written against the Android NDK r29 and OpenHarmony SDK 5.1.1 headers and have not run on a device yet.
> The desktop paths and all pure logic have unit tests (`tests/PlatformTests.cpp`).

## Start-up

```cpp
#include <platform/PlatformContext.h>

platform::PlatformContext platformContext;      // not copyable; keep it at one address
platform::PlatformDesc desc;
desc.m_AssetRootDirectory = SDL_GetBasePath();  // desktop: folder with the bundled data
desc.m_NativeAssetManager = assetManager;       // Android: AAssetManager*, HarmonyOS: NativeResourceManager*
platform::CreatePlatformContext(desc, platformContext);
// ... run ...
platform::DestroyPlatformContext(platformContext);
```

`CreatePlatformContext` also reads the CPU topology and, on Android, acquires the performance-hint and thermal managers (each only if the device's API level has them).

## What each call maps to

### Thread roles and core placement (`ThreadQos.h`)

`ThreadRole` (`MAIN`, `RENDER`, `JOB_WORKER`, `STREAMING`, `BACKGROUND`) selects a row of `ThreadRolePolicy` (priority, core class, power-throttling opt-in).
`platform::ApplyThreadRole(context, role)` applies it to the calling thread.

| Platform | Priority | Core placement | Notes |
|---|---|---|---|
| Windows | `SetThreadPriority` | `SetThreadSelectedCpuSets` from `GetSystemCpuSetInformation` efficiency classes (background role on efficiency cores) | `SetThreadInformation(ThreadPowerThrottling)`: EcoQoS only for `BACKGROUND` |
| Linux | `setpriority` on the thread id | `sched_setaffinity` | raising priority needs privilege: `PERMISSION_DENIED`, the rest still applied |
| Android | `setpriority` on the thread id | `sched_setaffinity` from `cpu_capacity` or `cpuinfo_max_freq` in sysfs | sysfs may be hidden from apps: then no placement (`QueryCpuTopology` returns `NOT_SUPPORTED`); the hint session below is the main tool |
| HarmonyOS | `OH_QoS_SetThreadQoS` (`QOS_BACKGROUND` to `QOS_USER_INTERACTIVE`) | none; the system places the thread by QoS level | the `ThreadPriority` enum has the same order as `QoS_Level` (checked by `static_assert`) |

Performance roles are not pinned to big cores unless `PlatformDesc::m_PinPerformanceRoles` is set; efficiency roles always stay on efficiency cores when the topology is known.

**Job workers.** `jobs::JobSystemDesc` has an optional `m_WorkerStartCallback`; `platform::ApplyJobWorkerRoleCallback` fits it:

```cpp
jobs::JobSystem system({ .m_WorkerThreadCount = 8,
                         .m_WorkerStartCallback = platform::ApplyJobWorkerRoleCallback,
                         .m_WorkerStartUserData = &platformContext });
```

Each worker applies `ThreadRole::JOB_WORKER` to itself and registers its thread id for the hint session.

**Frame hint session (Android 13, API 33 and later).** `APerformanceHint` lets the system pick core and frequency from the frame time the app reports.

```cpp
platform::RegisterHintThread(platformContext);            // on the main thread; render thread likewise
platform::CreateFrameHintSession(platformContext, platform::GetFrameTargetNanoseconds(60.0f));
// every frame:
platform::ReportFrameDuration(platformContext, frameNanoseconds);
```

`RefreshFrameHintSessionThreads` re-sends the thread list (API 34); `SetFrameHintPowerEfficiency` (API 35) prefers low power.
Calls above the device's API level return `NOT_SUPPORTED`; the NDK functions are called behind `__builtin_available`.
Other platforms return `NOT_SUPPORTED` for the whole session group.

### Trace markers (`Trace.h`)

`platform::TraceBegin(name)`, `TraceEnd()`, `TraceBeginAsync/EndAsync(name, cookie)`, `TraceCounter(name, value)`.
`engine/profile` calls them from `PROFILE_ZONE` and `PROFILE_PLOT`, so every existing zone shows up in the system tracer.

| Platform | Maps to |
|---|---|
| Android | `ATrace_beginSection` / `ATrace_endSection` (API 23), `ATrace_beginAsyncSection` / `endAsyncSection` / `ATrace_setCounter` (API 29); view in Perfetto |
| HarmonyOS | `OH_HiTrace_StartTrace` / `FinishTrace`, `StartAsyncTrace` / `FinishAsyncTrace`, `CountTrace` |
| Windows | `PIXBeginEvent` / `PIXEndEvent` / `PIXSetMarker` when configured with `-DENGINE_PLATFORM_PIX_INCLUDE_DIR=<folder with pix3.h>`; otherwise empty inline functions |
| Linux | empty inline functions |

The functions are stateless because the system tracer is process-wide.

### Thermal state and power (`Thermal.h`)

`platform::PollThermalState(context, state)` returns a `ThermalState`: `m_Level` (`NONE` to `SHUTDOWN`, or `UNKNOWN`), `m_HeadroomForecast` (1.0 = throttling starts), battery percent, on-battery and power-saver flags.
Poll about once per second.
When level, battery mode or power saver changed, the context's `ThermalChangedCallback` is called.

| Platform | Source |
|---|---|
| Android | `AThermal_getCurrentThermalStatus` (API 30), `AThermal_getThermalHeadroom` (API 31) |
| HarmonyOS | the SDK 5.1.1 headers have no native thermal call; the app forwards the level of the common event `usual.event.THERMAL_LEVEL_CHANGED` with `platform::SubmitHarmonyThermalLevel` |
| Windows | `GetSystemPowerStatus` (battery, battery saver); the level stays `UNKNOWN` |
| Linux | `NOT_SUPPORTED` |

The renderer turns the state into a resolution factor with the pure function `platform::GetRenderScale(state, ThermalPolicy)`: the smallest of a per-level table, a ramp over the headroom forecast and a power-saver cap, never below `m_MinimumScale`.

### Bundled assets (`Assets.h`)

`OpenAsset(context, "fonts/NotoSans-Regular.ttf", asset)`, `ReadAsset(asset, offset, bytes, bytesRead)`, `CloseAsset(asset)`, and `ReadWholeAsset(context, path, vector)`.
Paths are relative, use `/`, and may not contain `.`/`..` components, backslashes or drive letters (`IsValidAssetPath`).

| Platform | Maps to |
|---|---|
| Windows, Linux | plain files under `PlatformDesc::m_AssetRootDirectory` (UTF-8 paths; Windows converts to wide) |
| Android | `AAssetManager_open` (`AASSET_MODE_RANDOM`), `AAsset_seek64`, `AAsset_read`, `AAsset_close` |
| HarmonyOS | `OH_ResourceManager_OpenRawFile64`, `SeekRawFile64`, `ReadRawFile64`, `CloseRawFile64` (`resources/rawfile`) |

A missing file is `NOT_FOUND`; a mobile context without a native manager is `UNAVAILABLE`.
An `Asset` is used by one thread at a time.

### Virtual memory and mapped files (`VirtualMemory.h`)

For allocators that reserve a large range once and commit pages as they grow.

| Call | Windows | Linux, Android, HarmonyOS |
|---|---|---|
| `ReserveAddressSpace` | `VirtualAlloc(MEM_RESERVE, PAGE_NOACCESS)` | `mmap(PROT_NONE, MAP_NORESERVE)` |
| `CommitPages` | `VirtualAlloc(MEM_COMMIT, PAGE_READWRITE)` | `mprotect` to read + write |
| `DecommitPages` | `VirtualFree(MEM_DECOMMIT)` | `madvise(MADV_DONTNEED)` then `mprotect(PROT_NONE)` |
| `ReleaseAddressSpace` | `VirtualFree(MEM_RELEASE)` | `munmap` |
| `MapFileReadOnly` / `UnmapFile` | `CreateFileMappingW`, `MapViewOfFile` | `open`, `mmap(PROT_READ)` |
| `GetPageSize` | `GetSystemInfo` | `sysconf(_SC_PAGESIZE)` (16 KiB pages exist on newer phones: never assume 4096) |

Offsets and sizes passed to commit and decommit must be multiples of the page size; decommitted memory reads as zero after the next commit.

## Build

`engine::platform` links `engine::core` only.
On Android it links `android` and defines `__ANDROID_UNAVAILABLE_SYMBOLS_ARE_WEAK__` so newer NDK functions can be named behind `__builtin_available`; on HarmonyOS it links `qos`, `hitrace_ndk.z` and `rawfile.z`.
Tests: `engine_platform_tests` (needs `ENGINE_DOCTEST_DIR`).
