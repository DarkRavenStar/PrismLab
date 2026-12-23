# engine::profile

This page explains `Source/Profile`, the profiler API of the engine and the app: zones, frame marks and plots.
Read it to time a piece of code, view a run in Tracy, or collect zone statistics in a test.
Code says what to time with three macros; two receivers sit behind them.

- [Tracy](https://github.com/wolfpld/tracy) is the profiler you look at.
  It shows a timeline of every thread with its zones, the frames, and the plots, live while the program runs or from a saved `.tracy` file.
  It is compiled in by default and vendored in [ThirdParty/tracy](../../ThirdParty/tracy).
- Zone statistics are our own small recorder for the one thing Tracy cannot do inside the process.
  A test or a benchmark asks "how long did each job take" and gets a table back: count, total, minimum, median, 99th percentile and maximum per zone name.
  Tracy keeps its data in a separate viewer process reached over a socket, so it cannot answer that from inside the program.

```cpp
#include <Profile/Profile.h>

void Update()
{
    PROFILE_ZONE("Update");              // times the rest of the scope; the name is a string literal
    ...
    PROFILE_PLOT("Nodes", nodeCount);    // a numeric series
}

int main()
{
    profile::ProfilerLifetime profiler(wantsProfiling);  // starts Tracy; declare it before the job system
    jobs::JobSystem jobSystem(...);                      // its threads appear in Tracy as "Job worker N"
    while (running)
    {
        Update();
        PROFILE_FRAME();                 // end of a frame
    }
}
```

## What a zone costs

| State | Cost of one `PROFILE_ZONE` |
|---|---|
| Tracy not started, statistics off | two atomic loads on desktop without PIX; on Android, HarmonyOS and Windows with PIX one system trace call more at the start and at the end |
| Tracy started, no viewer connected | the loads plus one more check inside Tracy |
| Tracy connected | two timer reads and a write into Tracy's per-thread queue |
| Zone statistics on | two `steady_clock` reads, three atomic adds (the active-recorder count up and down, the slot counter) and three stores into a flat array |
| `ENGINE_PROFILER=off` | nothing: the macros are empty |

## How a zone and the statistics work

```mermaid
flowchart TD
    Z["PROFILE_ZONE(name)"] --> T["Tracy zone: only if the profiler runs, and Tracy records only while a viewer is connected"]
    Z --> S["StatisticsZone: constructor reads the statistics switch"]
    S --> N["platform::TraceBegin (system tracer, empty inline on desktop without PIX)"]
    S --> D["destructor: TraceEnd, then RecordZone(name, start, duration) if the switch was on"]
    D --> R["slot = zone count fetch_add; fill the slot; publish the name with release"]
```

`PROFILE_ZONE` is two objects in the enclosing scope: a Tracy zone and a `StatisticsZone` ([Profile.h](../../Source/Profile/Profile.h#L271-L273)).
Both look at a switch first (`g_IsProfilerRunning`, `g_IsCollectingZoneStatistics`), which is why a zone with nothing recording costs two loads.
A job is a zone too: `CallJobFunction` in [JobSystem.cpp](../../Source/Jobs/JobSystem.cpp#L1610) opens the zone itself and records the span, so a job's name is its zone name.

### The recorder

The zone statistics recorder ([Profile.cpp](../../Source/Profile/Profile.cpp#L28-L52)) is one flat array of `RecordedZone { atomic name pointer, start, duration }`, 24 bytes each, so the default capacity of 262,144 zones (`1 << 18`) is 6 MiB (from the layout, not a measurement).
Recording a zone ([RecordZone](../../Source/Profile/Profile.cpp#L362)):

1. Count this thread as an active recorder, then check the switch (both sequentially consistent).
2. Claim a slot with one relaxed `fetch_add` on a 64-bit counter.
   A slot number at or above the capacity is a dropped zone: it adds to `DroppedZoneCount()` and writes nothing.
3. Write the start and the duration into the slot, and store the name pointer last with release order.
   A reader that sees a name therefore sees the times too, and a slot that was claimed but not finished has a null name and is skipped.
4. Leave the active-recorder count.

No lock and no per-thread buffer:
the threads share only atomic counters (active recorders, zones, dropped zones).
The array is allocated by `BeginZoneStatistics` and freed by `EndZoneStatistics`.
`EndZoneStatistics` first turns the switch off, then waits until the active-recorder count is zero before it frees the array.
The count-before-switch order on the recorder's side and switch-before-count on the ender's side guarantee that no thread can still write into the array being freed.
The counter is 64 bits so that it cannot wrap back into the array on a long run.

### The summary

`SummarizeZones` ([Profile.cpp](../../Source/Profile/Profile.cpp#L216)) runs at the end, not per zone:

1. Copy every finished slot as a (name, duration) pair.
2. Sort the pairs by name text, then by duration.
   Names are compared as text, so the same literal in two translation units is one line.
3. Walk each run of equal names:
   the count is its length, the total is the sum, the minimum is its first entry, the maximum its last, the median is the entry at index `(count - 1) / 2` (the lower of the two middle entries for an even count), and the 99th percentile is the entry at the nearest rank `ceil(0.99 * count)`.
4. Sort the lines by total time, largest first (ties by name), and fill up to `capacity` lines.
   The return value is the number of names, so calling with capacity 0 sizes the array.

The cost is O(n log n) in the number of recorded zones, paid once in the call, plus a copy of 16 bytes per zone.
Times are whole microseconds from a steady clock, so a zone shorter than 1 us reads as 0.

## Looking at a run with Tracy

1. Get the Tracy 0.14.1 viewer (`tracy-profiler`) from the [release page](https://github.com/wolfpld/tracy/releases/tag/v0.14.1).
   The viewer and the client must be the same release: the network protocol changes between releases.
2. Start the program with the profiler on, for the editor `prismlab_editor --profile`.
3. In the viewer, connect to `127.0.0.1`.
   Recording starts when the viewer connects and stops when it disconnects.
4. To save a run without the viewer, use the headless tool of the same release, started before the program:

```powershell
tracy-capture -o run.tracy -a 127.0.0.1 -f
```

Open `run.tracy` in `tracy-profiler` later; `tracy-csvexport run.tracy` prints the zone statistics as CSV.

How the client is configured, and why (see [Cmake/TracyClient.cmake](../../Cmake/TracyClient.cmake)):

- It starts only on `profile::StartProfiler()` (Tracy's manual lifetime).
  Test executables link Tracy but never start it, so they open no socket and start no threads.
- It records only while a viewer is connected (on demand), so a program left running does not fill memory.
- It listens on 127.0.0.1 only and does not announce itself on the network.
- Crash handling, kernel event tracing and call-stack sampling are off.
  The engine handles crashes itself, and the other two need administrator rights on Windows.
  Configure with `-DENGINE_PROFILE_TRACY_SAMPLING=ON` to turn kernel event tracing and call-stack sampling on
  (Tracy samples every thread at about 10 kHz); on Windows start the program elevated.

## Zone statistics

```cpp
profile::BeginZoneStatistics();               // optional capacity in zones, 262144 by default
RunTheWork();
profile::ZoneSummary lines[16];
const u32 nameCount = profile::SummarizeZones(lines, 16);   // or profile::WriteZoneSummary("zones.tsv")
profile::EndZoneStatistics();
```

- Every `PROFILE_ZONE`, every `profile::Zone` and every job of `Source/Jobs` is recorded (a job system created with `m_ShouldRecordJobZones = false` does not record its jobs).
- Zones beyond the capacity are dropped and counted in `profile::DroppedZoneCount()`.
  The table of `WriteZoneSummary` then ends with a row that gives this count.
- Call `SummarizeZones` or `WriteZoneSummary` while the worker threads are idle; a zone being written at that moment is left out.
- `EndZoneStatistics` is safe while other threads still record:
  it waits for the writes in progress before it frees the array.
- The editor writes the table with `prismlab_editor --zone-summary zones.tsv`.

## Names known only at run time

`PROFILE_ZONE` needs a string literal, because Tracy stores a source location fixed at compile time.
For a name read from data, such as a system's name, use `profile::Zone zone(name);`.
Tracy then copies the name into its stream (a "transient" zone, a little slower).
`profile::TracyZone` is the same for Tracy alone.

## Threads

`profile::SetThreadName("Render")` names the calling thread in Tracy.
`platform::SetCurrentThreadName` names it for the debugger.
The job system calls both for its worker and blocking-lane threads.

## Memory and threads of Tracy

Tracy allocates through its own bundled allocator (rpmalloc) and runs its own worker threads; it has no allocation callbacks or thread hooks to route through ours.
Both exist only while Tracy is started.

## Limits

- With fiber waits (`JobWaitType::SUSPEND_FIBER`) a job can stop in the middle of its zone while its thread runs other jobs, so zones on that thread stop nesting.
  Tracy requires nesting per thread, so in that mode jobs are timed by the zone statistics only.
  A `PROFILE_ZONE` inside a job that waits in that mode shows wrong in Tracy.
- Start and stop Tracy from one thread.
  Stop it only after every thread that opened zones has finished.

## Build switch

`-DENGINE_PROFILER=tracy` (default), `native` or `off`.
`native` builds no Tracy: zones and plots reach the system tracer (ATrace on Android, HiTrace on HarmonyOS, PIX on Windows when enabled) and the zone statistics.
HarmonyOS always builds `native` when `tracy` is asked for, because Tracy 0.14.1 does not compile against its C library (musl lacks `pthread_setcancelstate` and `program_invocation_name`).
`off` defines `PROFILE_DISABLE`: every macro compiles to nothing and the Tracy client is not built; the zone statistics functions remain.
`ENGINE_TRACY_DIR` names the Tracy folder (default `ThirdParty/tracy`).
