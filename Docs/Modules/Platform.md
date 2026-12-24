# engine::platform

This page explains `Source/Platform`, a thin layer for what SDL does not give an application on Windows, Linux, Android and HarmonyOS.
Read it when you need thread roles, trace markers, thermal state, bundled assets, safe file writes or crash files, or when you port to a new platform.
It covers:

- thread priority and core placement
- system trace markers
- thermal state
- frame limiter with idle rest
- access to bundled data
- reading whole files by UTF-8 path, and `content://` URIs on Android
- virtual memory
- file change notification
- crash files
- atomic file writing
- a file lock that keeps running copies of the editor apart
- an idle gate that skips redraws of an unchanged picture

## Used by

Each entry below names the module, its state and who calls it.
`used` has a caller in an application or another library, `wired next` has no application caller yet, `study` is working code that only tests exercise.

- **`Assets` and `PlatformContext`** (used): the editor (`Source/Editor/EditorHost.cpp`).
- **`FileWrite`** (used): editor documents and settings, scene JSON.
- **`ConsoleWindow`** (used): the editor (`Source/Editor/EditorHost.cpp`); lets go of the console window a double-click opens on Windows, and opens and closes one again for View > Toggle system console.
- **`ProcessArguments`** (used): the CLI (`Source/CLI/main.cpp`); the command line as UTF-8 on Windows.
- **`FileRead`** (used):
  editor documents and settings, MaterialX files, scene JSON, the CLI, the shader cache, glTF and texture-cache readers.
- **`FilePath`** (used):
  editor documents and file lists; the path that `std::filesystem` calls take, so that they reach a file with a long path on Windows as `FileRead` and `FileWrite` do.
  Also a listing of a folder with a long path, which `std::filesystem` of MinGW answers with the working folder.
- **`FileStamp`** (used):
  editor documents and the Outliner's scene file; a hash of what was last read or written, so that Save does not replace another program's change.
- **`FileLock`** (used):
  the editor's settings; keeps running copies apart while one reads the settings file, changes it and writes it again.
- **`ThreadQos`** (used):
  the editor's job-worker start hook (`StartEditorWorker` in `Source/Editor/EditorHost.cpp`) applies the `JOB_WORKER` role to each worker; the job system itself only names its threads with `SetCurrentThreadName` (`Source/Jobs/JobSystem.cpp`).
- **`Trace`** (used): `Source/Profile/Profile.h`; built as its own small target, `engine::trace`.
- **`VirtualMemory`** (study):
  tests only, in `engine::platform_study`; status values and range checks over `Core/VirtualMemory.h`, plus read-only file mapping.
- **`CrashHandler`** (used): the editor (`Source/Editor/EditorHost.cpp`; crash files in its preferences folder).
- **`FileWatcher`** (study): tests only, in `engine::platform_study`; the editor does not watch files yet.
- **`Thermal`** (used):
  the editor polls it once per second for the frame limiter and the level-of-detail error scale (`GetLODErrorScale`); no scheduler reads it yet.
- **`FrameLimiter`** (used): the editor loop (`Source/Editor/EditorHost.cpp`); `--no-frame-limit` turns it off.
- **`IdleRedraw`** (used):
  the editor loop (`Source/Editor/EditorHost.cpp`); only in an interactive window, never in a scripted or frame-counted run.
- **`ContentURI`** (used):
  `FileRead.cpp` and `FileWrite.cpp` look the handler up; the editor host registers it on Android (`Source/Editor/EditorHost.cpp`).

SDL stays responsible for the window, input, audio and the app lifecycle.
This module only adds the calls SDL has no equivalent for.

Each call has a desktop implementation for Windows and Linux, and two mobile ones.
The compiler's predefined macros choose between them at compile time: `_WIN32`, `__ANDROID__`, `__OHOS__` and `__linux__`.
Headers include no platform header.
Calls that can fail return a `platform::PlatformStatus`.
The values are `OK`, `NOT_SUPPORTED`, `UNAVAILABLE`, `NOT_FOUND`, `INVALID_ARGUMENT`, `OUT_OF_MEMORY`, `PERMISSION_DENIED` and `IO_ERROR`.
Nothing throws.
There are no globals, with one exception described under [Crash files](#crash-files-crashhandlerh): the application creates one `platform::PlatformContext` and passes it to the calls that need state.

> **Status:** the Android and HarmonyOS back ends are written against the Android NDK and OpenHarmony SDK 5.1.1 headers.
> The editor, which creates the platform context and applies the job-worker role, ran on an Android phone (Android 16) and on an OpenHarmony x86_64 emulator ([PLATFORM_STATUS.md](../PLATFORM_STATUS.md)). What each call returned there, and the other calls (hint session, thermal polling, file watching, crash files), were not checked on a device.
> The desktop paths and all pure logic have unit tests (`Source/Platform/Tests/`).
> The file watcher and crash files work on Windows and Linux, with real folders and real crashes, and they compile for Android and HarmonyOS.

## Start-up

```cpp
#include <Platform/PlatformContext.h>

platform::PlatformContext platformContext;      // not copyable; keep it at one address
platform::PlatformDesc desc;
desc.m_AssetRootDirectory = SDL_GetBasePath();  // desktop: folder with the bundled data
platform::CreatePlatformContext(desc, platformContext);
// ... run ...
platform::DestroyPlatformContext(platformContext);
```

`CreatePlatformContext` also reads the CPU topology and, on Android, acquires the performance-hint and thermal managers (each only if the device's API level has them).

## What each call maps to

### Thread roles and core placement (`ThreadQos.h`)

`ThreadRole` selects a row of `ThreadRolePolicy`.
The roles are `MAIN`, `RENDER`, `JOB_WORKER`, `STREAMING` and `BACKGROUND`.
A row holds priority, core class and the power-throttling opt-in.
`platform::ApplyThreadRole(context, role)` applies it to the calling thread.

The policy table ([ThreadQos.cpp](../../Source/Platform/ThreadQos.cpp#L39-L66)) is data, one row per role:

| Role | Priority | Core class | May be throttled to save power |
|---|---|---|---|
| `MAIN` | `USER_INTERACTIVE` | performance | no |
| `RENDER` | `USER_INTERACTIVE` | performance | no |
| `JOB_WORKER` | `USER_INITIATED` | performance | no |
| `STREAMING` | `DEFAULT` | any | no |
| `BACKGROUND` | `BACKGROUND` | efficiency | yes |

How a row becomes an operating-system call:

- **Priority** is one of six levels, in the order of the HarmonyOS QoS levels.
  Windows maps them to `THREAD_PRIORITY_LOWEST`, `BELOW_NORMAL`, `NORMAL`, `ABOVE_NORMAL`, and `HIGHEST` for both of the top two levels.
  Linux and Android map them to nice values 19, 10, 0, -2, -5 and -8; a negative value needs privilege, is refused for an ordinary app, and comes back as `PERMISSION_DENIED` while the rest of the call is still applied.
  HarmonyOS passes the level straight to `OH_QoS_SetThreadQoS`.
- **Which cores are fast** comes from `QueryCPUTopology`, which gives every logical core a "higher is faster" score and hands the list to the pure function `ClassifyCores` ([ThreadQos.h](../../Source/Platform/ThreadQos.h#L71-L75)).
  The score is `cpu_capacity` or `cpuinfo_max_freq` from sysfs on Linux and Android, and `(EfficiencyClass + 1) * 100` from the CPU-set information on Windows.
  A core is an efficiency core when its score is below 75 percent of the best score; when all scores are equal (or there is one core) the efficiency mask is empty, and the machine is treated as uniform.
  A mask is one `u64`, so only the first 64 cores are placed.
- **Placement**:
  an efficiency role is always restricted to the efficiency mask when the topology is known.
  A performance role is restricted to the performance mask only with `m_PinPerformanceRoles`; otherwise it is left to the scheduler.
  Windows uses `SetThreadSelectedCpuSets` with the matching CPU-set ids, Linux and Android use `sched_setaffinity`.
- **Power throttling** (Windows EcoQoS) is set explicitly for every role:
  only `BACKGROUND` allows it, and the other roles turn it off, so Windows cannot demote a main or worker thread to an efficiency core by its own choice.
- Each call changes only the calling thread, so every thread applies its own role at its start.

Cost:
a role is applied once per thread at start, a handful of system calls; nothing runs per frame.
The Android hint session is the one exception: it needs one `ReportFrameDuration` call per frame.

- **Windows**:
  `SetThreadPriority`.
  Core placement: `SetThreadSelectedCpuSets` from `GetSystemCpuSetInformation` efficiency classes (background role on efficiency cores).
  Notes: `SetThreadInformation(ThreadPowerThrottling)`: EcoQoS only for `BACKGROUND`.
- **Linux**:
  `setpriority` on the thread id.
  Core placement: `sched_setaffinity`.
  Notes: raising priority needs privilege: `PERMISSION_DENIED`, the rest still applied.
- **Android**:
  `setpriority` on the thread id.
  Core placement: `sched_setaffinity` from `cpu_capacity` or `cpuinfo_max_freq` in sysfs.
  Notes: sysfs may be hidden from apps: then no placement (`QueryCPUTopology` returns `NOT_SUPPORTED`); the hint session below is the main tool.
- **HarmonyOS**:
  `OH_QoS_SetThreadQoS` (`QOS_BACKGROUND` to `QOS_USER_INTERACTIVE`).
  Core placement: none; the system places the thread by QoS level.
  Notes: the `ThreadPriority` enum has the same order as `QoS_Level` (checked by `static_assert`).

Performance roles are not pinned to big cores unless `PlatformDesc::m_PinPerformanceRoles` is set.
Efficiency roles always stay on efficiency cores when the topology is known.

**Job workers.** `jobs::JobSystemDesc` has an optional `m_WorkerStartCallback`.
`platform::ApplyJobWorkerRoleCallback` fits it:

```cpp
jobs::JobSystem system({ .m_WorkerThreadCount = 8,
                         .m_WorkerStartCallback = platform::ApplyJobWorkerRoleCallback,
                         .m_WorkerStartUserData = &platformContext });
```

Each worker applies `ThreadRole::JOB_WORKER` to itself and registers its thread id for the hint session.
The editor wraps the callback in its own `StartEditorWorker`, which also registers the worker with the crash handler, so a stack overflow on a worker is still written down.
The creating thread is not a worker and does not run the callback.
Today only the `JOB_WORKER` role is applied by application code; the other roles, `CreateFrameHintSession` and `ReportFrameDuration` have callers only in the tests (`Source/Platform/Tests/PlatformTests.cpp`).

**Frame hint session (Android 13, API 33 and later).** `APerformanceHint` lets the system pick core and frequency from the frame time the app reports.

```cpp
platform::RegisterHintThread(platformContext);            // on the main thread; render thread likewise
platform::CreateFrameHintSession(platformContext, platform::GetFrameTargetNanoseconds(60.0f));
// every frame:
platform::ReportFrameDuration(platformContext, frameNanoseconds);
```

`RefreshFrameHintSessionThreads` re-sends the thread list and needs API 34.
`SetFrameHintPowerEfficiency` prefers low power and needs API 35.
Calls above the device's API level return `NOT_SUPPORTED`.
The NDK functions are called behind `__builtin_available`.
Other platforms return `NOT_SUPPORTED` for the session calls (`RegisterHintThread` still records the thread).

### Trace markers (`Trace.h`)

`platform::TraceBegin(name)`, `TraceEnd()`, `TraceBeginAsync/EndAsync(name, cookie)`, `TraceCounter(name, value)`.
`Source/Profile` calls them from `PROFILE_ZONE` and `PROFILE_PLOT`, so every existing zone shows up in the system tracer.

- **Android**: `ATrace_beginSection` / `ATrace_endSection` (API 23), `ATrace_beginAsyncSection` / `endAsyncSection` / `ATrace_setCounter` (API 29); view in Perfetto.
- **HarmonyOS**: `OH_HiTrace_StartTrace` / `FinishTrace`, `StartAsyncTrace` / `FinishAsyncTrace`, `CountTrace`.
- **Windows**:
  `PIXBeginEvent` / `PIXEndEvent` / `PIXSetMarker` when configured with `-DENGINE_PLATFORM_PIX_INCLUDE_DIR=<folder with pix3.h>`; otherwise empty inline functions.
- **Linux**: empty inline functions.

The functions are stateless because the system tracer is process-wide.

### Thermal state and power (`Thermal.h`)

`platform::PollThermalState(context, state)` returns a `ThermalState` with these fields:

- `m_Level`: `NONE` to `SHUTDOWN`, or `UNKNOWN`.
- `m_HeadroomForecast`: 1.0 means throttling starts.
- battery percent, plus on-battery and power-saver flags.

Poll about once per second.
When level, battery mode or power saver changed, the context's `ThermalChangedCallback` is called.

- **Android**: `AThermal_getCurrentThermalStatus` (API 30), `AThermal_getThermalHeadroom` (API 31).
- **HarmonyOS**:
  the SDK 5.1.1 headers have no native thermal call; an application is expected to forward the level of the common event `usual.event.THERMAL_LEVEL_CHANGED` with `platform::SubmitHarmonyThermalLevel`; nothing in this repository does that yet, so the level stays unknown on HarmonyOS.
- **Windows**: `GetSystemPowerStatus` (battery, battery saver); the level stays `UNKNOWN`.
- **Linux**: `NOT_SUPPORTED`.

A renderer can turn the state into a resolution factor (only tests call it so far) with the pure function `platform::GetRenderScale(state, ThermalPolicy)`.
The factor is the smallest of a per-level table, a ramp over the headroom forecast and a power-saver cap.
It never goes below `m_MinimumScale`.

### Frame limiter (`FrameLimiter.h`)

Finishes each frame fast, then rests until the next frame is due.
This is meant to save battery and keep a phone cool (not measured); Windows uses the same code.
The editor calls `platform::EndFrame(config, state, clock, thermal, hasChanged)` once after the present.
It measures the time the frame took, rests the remainder, and returns the rest it asked for.

- `FrameLimiterConfig` holds the named rates:
  60 fps normal, 30 fps throttled, 15 fps idle, plus `m_IdleAfterFrames` (30) and `m_SpinNanoseconds` (1.5 ms).
  The editor sets the normal rate to the refresh rate of its display, clamped to 60 to 240 fps (`GetTargetFramesPerSecondForRefreshRate`), and keeps 60 fps when the display reports none.
- Throttled means the thermal headroom forecast reaches `ThermalPolicy::m_HeadroomSoftLimit`, the level is `MODERATE` or worse, or the power saver is on.
- Idle means `m_IdleAfterFrames` frames in a row reported no change; the editor reports a change when SDL delivered an event.
  The next event returns to the full rate at once.
- When several rates apply the slowest wins.
- The rest is a sleep followed by a spin of the last 1.5 ms, because a sleep can wake late.
  The next frame is measured from the due time, so a late wake-up does not slow the following frames.
  A frame that overran does not rest and carries no debt.
- No threads:
  the calling thread rests.
  All time goes through `FrameClock` (now, sleep), so tests drive `EndFrame` with a fake clock.

`EndFrame`, step by step ([FrameLimiter.cpp](../../Source/Platform/FrameLimiter.cpp#L209-L254)):

```mermaid
flowchart TD
    A["EndFrame(config, state, clock, thermal, hasChanged)"] --> B["unchanged count = 0 if hasChanged, else + 1"]
    B --> C["target = slowest of normal rate, throttled rate (if throttled), idle rate (if idle); 0 if disabled"]
    C --> D{"first call or target = 0?"}
    D -- yes --> H
    D -- no --> E["rest = target - (now - frame start), or 0 if the frame overran"]
    E --> F["sleep for rest - 1.5 ms (all of it if rest is not above 1.5 ms: spin only)"]
    F --> G["spin on the clock until the due time"]
    G --> H["next frame start = old start + target if on time, else now"]
```

- Cost: a sleeping rest uses no CPU.
  The spin keeps one core busy for at most `m_SpinNanoseconds` (1.5 ms) per frame, which is 9 percent of a 16.7 ms frame at 60 fps (arithmetic from the defaults).
- Why spin at the end:
  a sleep can wake a millisecond or more late, and the due time is fixed by the display rate.
- Why measure from the due time:
  a late wake-up of one frame then does not push every following frame later.

With the frame limiter on, the editor calls it at the end of every frame in this order:
`PROFILE_FRAME`, a thermal poll at most once per second, `ApplyThermalLOD`, `NoteIdleFrame`, `EndFrame` (the whole sequence is in [EditorHost.cpp](../../Source/Editor/EditorHost.cpp#L3327-L3356)).
Edit > Preferences has an idle power-save switch: with it off, the editor sets `m_IdleAfterFrames` to the largest `u32` (the idle rate is never reached) and turns the idle redraw gate off ([EditorHost.cpp](../../Source/Editor/EditorHost.cpp#L1382-L1387)).


- **Windows**:
  `QueryPerformanceCounter`.
  Sleep: high-resolution waitable timer (Windows 10 1803 and later), `Sleep` before that.
- **Android, HarmonyOS, Linux**:
  `clock_gettime(CLOCK_MONOTONIC)`.
  Sleep: `clock_nanosleep`.

`m_IsEnabled = false` makes `EndFrame` never rest.
The editor turns the limiter off for headless runs (`--smoke`, `--screenshot`, `--selftest`), for `--demo`, and with `--no-frame-limit`, which benchmarks need.
The Android and HarmonyOS limiter has not been checked on a device: the Android check used `--no-frame-limit` ([PLATFORM_STATUS.md](../PLATFORM_STATUS.md)).

### Idle redraw (`IdleRedraw.h`)

An editor whose picture has not changed for `IdleRedrawConfig::m_IdleAfterFrames` frames (120) waits for the next system event instead of drawing it again, for at most `m_KeepAliveMilliseconds` (250 ms).
The caller fills an `IdleRedrawFrame` after every drawn frame and calls `NoteIdleRedrawFrame`; the functions are pure and the caller does the waiting.
`IsIdleRedrawAllowed` is false for headless, scripted, frame-counted and benchmark runs, which draw every frame.

With the defaults the two work together like this (arithmetic from the defaults, not a measurement):
the first 30 unchanged frames run at the normal rate (0.5 s at 60 fps), the next 90 at the idle rate of 15 fps (6 s), and from frame 120 the loop waits for an event, drawing about 4 frames per second at most (one per 250 ms keep-alive).
Any input restarts both counts.
Source: the defaults in `Source/Platform/FrameLimiter.h` and `Source/Platform/IdleRedraw.h`.

```mermaid
flowchart TD
    A["GetIdleWaitMilliseconds"] --> B{"wait > 0?"}
    B -- yes --> C["SDL_WaitEventTimeout: the event stays queued"]
    B -- no --> D
    C --> D["poll events"]
    D --> E["draw one frame"]
    E --> F["NoteIdleRedrawFrame, then EndFrame rests"]
    F --> A
```


### Bundled assets (`Assets.h`)

`OpenAsset(context, "fonts/NotoSans-Regular.ttf", asset)`, `ReadAsset(asset, offset, bytes, bytesRead)`, `CloseAsset(asset)`, and `ReadWholeAsset(context, path, vector)`.
Paths are relative, use `/`, and may not contain `.`/`..` components, backslashes or drive letters (`IsValidAssetPath`).

- **Windows, Linux**: plain files under `PlatformDesc::m_AssetRootDirectory` (UTF-8 paths; Windows converts to wide).
- **Android, HarmonyOS**: unavailable; the editor uses SDL to read bundled assets.

A missing file is `NOT_FOUND`.
Mobile asset access returns `UNAVAILABLE`.
An `Asset` is used by one thread at a time.

### Virtual memory and mapped files (`VirtualMemory.h`)

For allocators that reserve a large range once and commit pages as they grow.

- `ReserveAddressSpace`, `CommitPages`, `DecommitPages` and `ReleaseAddressSpace` call `core::ReserveVirtualMemory`, `core::CommitVirtualMemory`, `core::DecommitVirtualMemory` and `core::ReleaseVirtualMemory` on every platform.
- `GetPageSize` calls `core::GetPageSize`.
  Never assume 4096: 16 KiB pages exist on newer phones.
- `MapFileReadOnly` and `UnmapFile` use `CreateFileMappingW` and `MapViewOfFile` on Windows, and `open` and `mmap(PROT_READ)` on Linux, Android and HarmonyOS.

Offsets and sizes passed to commit and decommit must be multiples of the page size.
Decommitted memory reads as zero after the next commit.

### Atomic file writing (`FileWrite.h`)

`platform::WriteFileAtomically(path, bytes)` writes `<path>.<process id>-<sequence>.tmp`, flushes it to the disk and renames it over `path`.
Every call has its own temporary file, so two threads or processes that save one path never mix their bytes.
When the final rename is refused the temporary file stays; a caller that can make the content again (a cache) passes `FailedReplaceOp::REMOVE_TEMPORARY`.
On Windows a rename can be refused while another writer replaces the same target.
On Windows the rename is `MoveFileExW` with `MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH`; elsewhere it is `rename`.
A symbolic link to a file is followed: the file it names is replaced and the link stays; the temporary file is written next to that file.
Outside Windows a pipe or a device such as `/dev/null` is written to directly and stays what it is.
A crash or a full disk during the save leaves the old file whole.
If the write or flush fails, the temporary file is removed.
If only the replace fails (the target is read-only, or another program holds it open without share-delete), the temporary file stays so the new content is not lost, and the call returns `PERMISSION_DENIED`.
Each such attempt leaves one file of its own.
Outside Windows the new file keeps the permissions of the file it replaces, where the file system allows it.
There the folder is also flushed after the rename, so a power cut does not bring the old file back; a file system that refuses this is not reported.
The paths are UTF-8.
The editor uses it for documents, settings, MaterialX export and scenes.

### File changes for hot reload (`FileWatcher.h`)

`CreateFileWatcher` watches one folder, by default with its sub-folders.
`PollFileWatcher` returns what changed since the last poll and never blocks.
No thread is started.
The operating system queues changes between polls, so a poll from the frame loop or from a job is all it takes.

```cpp
platform::FileWatcher watcher;
platform::CreateFileWatcher({ .m_RootDirectory = "shaders", .m_Allocator = allocator }, watcher);

// Once per frame, for example from a job; one poll at a time per watcher.
jobs::Counter counter;
jobs::Submit(jobSystem, "PollShaderChanges", &counter, [&watcher]
{
    platform::FileChangeBatch batch;
    if (platform::PollFileWatcher(watcher, batch) == platform::PlatformStatus::OK)
    {
        platform::CollapseFileChanges(batch);          // one save usually reports several MODIFIED events
        for (u32 i = 0; i < batch.m_Count; ++i)
        {
            QueueReload(batch.m_Changes[i].m_RelativePath);  // UTF-8, '/' separated, relative to the root
        }
    }
});
```

The paths stay valid until the next poll.

How a poll works:
it clears its own text and change tables, makes one non-blocking system call (`GetOverlappedResult` without waiting on Windows, a non-blocking `read` of the `inotify` descriptor on Linux, Android and HarmonyOS), turns the raw records into `FileChange` rows with relative UTF-8 paths, and returns.
A burst the system dropped is reported once as `OVERFLOWED`.
`CollapseFileChanges` then removes repeats of the same type and path inside one batch in place, keeping the first (a quadratic loop, fine for the few rows of one frame).
So the cost per poll is one system call plus the rows it returns, with no thread and no lock.

`OVERFLOWED` means the system dropped changes (a large burst): treat everything as changed.
A recursive Linux watcher scans the tree again after an overflow, so folders created during the burst are watched and folders moved out of the root no longer are.
A sub-folder that may not be read stays unwatched until a change of its permissions makes it readable; an unreadable root is `PERMISSION_DENIED`.
A renamed file gives `RENAMED_FROM` and `RENAMED_TO`.
Moving it out of the watched folder gives only `RENAMED_FROM` on Linux.
On Windows the system's own report is mapped (`FILE_ACTION_REMOVED` gives `REMOVED`); no test moves a file out of the folder.

- **Windows**:
  one `ReadDirectoryChangesW` always outstanding with `OVERLAPPED`; the poll calls `GetOverlappedResult` without waiting.
  Zero bytes returned means the kernel's queue overflowed.
- **Linux, Android, HarmonyOS**:
  non-blocking `inotify`, one watch per directory; a new folder is watched as soon as its creation is seen and then scanned, because files may already be in it.
- **macOS**: not implemented: `NOT_SUPPORTED`.

The watch's event buffer and path tables come from `FileWatcherDesc::m_Allocator`.

**Limits.**
On Android, apps can only watch folders they can read, such as their own storage.
The assets inside an APK are not files, so hot reload there needs a pushed development folder.
On Linux the number of watches is limited by `/proc/sys/fs/inotify/max_user_watches`.
Exceeding it is `OUT_OF_MEMORY`.

### Crash files (`CrashHandler.h`)

`InstallCrashHandler` makes a crash leave a file that can be read later on another machine, with no dialog and no service.

```cpp
platform::CrashHandler crashHandler;
platform::InstallCrashHandler({ .m_OutputDirectory = logFolder, .m_Allocator = allocator }, crashHandler);

// In the worker start callback and at the start of any other thread:
platform::RegisterThreadForCrashHandling(crashHandler);
```

- **Windows**:
  `crash-<time>-<pid>.dmp`, a minidump from `MiniDumpWriteDump` (`dbghelp.dll`, loaded from the system folder at install).
  Covers: access violations, division by zero, stack overflow, `abort`, invalid C runtime parameters, pure virtual calls, on any thread.
- **Linux, Android, HarmonyOS**:
  `crash-<time>-<pid>.txt`, a text report.
  Covers: `SIGSEGV`, `SIGBUS`, `SIGFPE`, `SIGILL`, `SIGABRT`, `SIGTRAP`.

Afterwards the process ends with its original reason: the exception code on Windows, the signal elsewhere.
The previous signal handlers run too, so on Android the system's own crash report should still be written (not tried on a device yet).
Installing also turns off the Windows error dialog and the C runtime's assert dialogs for the whole process.

The state is allocated once from `CrashHandlerDesc::m_Allocator`, and a crash allocates nothing.
The one global in this module is a pointer to that state, because crash callbacks take no user data.
A second install returns `UNAVAILABLE`.
Installing the handler starts no thread.
On Windows a short-lived thread is created during the crash to write the dump, as the `MiniDumpWriteDump` documentation advises.

Reading the output, with no symbols in the shipped program:

- **`.dmp`**:
  open it in Visual Studio or WinDbg with the build's `.pdb` files on the symbol path.
- **`.txt`**: `python -I Tools/SymbolizeCrash.py report.txt --symbols <folder of unstripped files>` matches each module by build id and runs `llvm-symbolizer` or `addr2line`.

The report's frames come from a frame-pointer walk, so it is complete only when the program keeps frame pointers (`-fno-omit-frame-pointer`).
`stack_candidate` lines list words on the stack that point into a loaded module: they are likely return addresses, and may be stale.
A word can also be a pointer to a function: where the two readings differ, `SymbolizeCrash.py` prints both ("or a pointer to").
It also says when a report is cut, that is, when its last lines are missing.

**Limits.**
A thread that did not register cannot report a stack overflow on Linux, because it has no alternate signal stack.
Windows `__fastfail` (some C runtime checks and security cookies) ends the process before any handler runs, so it leaves no dump.
A stack overflow on a job fiber is untested on both platforms.
Memory reads during a crash use `process_vm_readv`; when a sandbox answers it with `EPERM`, `ENOSYS` or `EACCES`, the same read goes through `/proc/self/mem`.
If both are refused, the report still has the signal and registers, but no modules, and no frames beyond the program counter (and, on ARM64, the link register).
A filter that kills the process with `SIGSYS` instead of answering with an error code is not covered, because the fallback never runs there; whether an Android app's filter does that is not verified.

## Build

`engine::platform` links `engine::core` and `engine::trace`.
`FileWatcher` and `VirtualMemory` are in a second target, `engine::platform_study`, which only tests link.
`dbghelp.dll` is loaded at run time rather than linked.
On Android it links `android` and defines `__ANDROID_UNAVAILABLE_SYMBOLS_ARE_WEAK__` so newer NDK functions can be named behind `__builtin_available`.
On HarmonyOS it links `qos` and `hitrace_ndk.z`.
Tests: `engine_platform_tests` (built when `ENGINE_BUILD_TESTS` is on, which `PRISMLAB_BUILD_TESTS` sets; it links `engine::platform_study` too).
`Source/Platform/Tests/FileWriteTests.cpp` writes into a folder under the system temp directory: a new file, a replaced file, a missing folder and a target that cannot be replaced.
`Source/Platform/Tests/CrashHandlerTests.cpp` starts `engine_platform_crash_child`, which crashes itself, and checks the file it leaves.
`Source/Platform/Tests/FileWatcherTests.cpp` watches a real folder under the system temp directory.

## Manual test

1. Build `engine_platform_tests` and run it: the `file watcher` and `crash handler` cases pass and no window or dialog appears.
2. Run `engine_platform_crash_child <folder> access` by hand.
   On Windows, open the `.dmp` in Visual Studio with the program's `.pdb`: the stack shows `CrashWithBadPointer`.
   On Linux, run `Tools/SymbolizeCrash.py` on the `.txt`: frame 0 names `CrashWithBadPointer`.
3. Run a program that polls a watcher on a folder and save a file there from an editor: one `MODIFIED` after `CollapseFileChanges` per poll.
