# Source/Jobs (`jobs::`)

This page explains `Source/Jobs`, the one job system that runs all CPU parallel work in PrismLab.
Read it before you write a parallel loop, submit blocking work, or change how workers sleep and steal.
It is a work-stealing job system: per-thread deques, caller-owned counters, a `Wait` that helps, and an inline mode (0 workers) for debugging.
Target `engine::jobs` (links `engine::core` publicly, `engine::platform` and `engine::profile` privately).

- Header: [JobSystem.h](../../Source/Jobs/JobSystem.h): the `JobSystem` record and the free functions (`CreateJobSystem`, `Submit`, `Wait`, `ParallelFor`, ...)
- The rows it points at (queues, per-thread counters, lanes, fiber records): [JobSystemTypes.h](../../Source/Jobs/JobSystemTypes.h)
- Implementation: [JobSystem.cpp](../../Source/Jobs/JobSystem.cpp)
- Debugger views of the queues as job rows: [jobs.natvis](../../Source/Jobs/jobs.natvis) (Visual Studio, VS Code `cppvsdbg`, linked into every PDB) and [GDB/JobsPrinters.py](../../Source/Jobs/GDB/JobsPrinters.py) (GDB)
- Tests: [JobsTests.cpp](../../Source/Jobs/Tests/JobsTests.cpp), and the stress scenarios that run under any policy: [JobsStressTests.cpp](../../Source/Jobs/Tests/JobsStressTests.cpp)
- Benchmark for throughput: [JobsBench.cpp](../../Source/Jobs/Bench/JobsBench.cpp) (only with `ENGINE_JOBS_ENABLE_VARIANTS`)
- Benchmark for frame-shaped latency, `HELP` against `SUSPEND_FIBER`: [JobsFrameBench.cpp](../../Source/Jobs/Bench/JobsFrameBench.cpp) (same)

## Model in five lines

- Thread 0 is the thread that created the `JobSystem`.
  Threads 1..N are workers.
  Every thread has one deque.
- A thread pushes and pops at the back of its own deque (LIFO: the job it just made is probably hot in cache).
- Idle threads steal from the front of another deque (FIFO: the oldest job is usually the biggest) starting at a random victim.
- A `Counter` counts unfinished jobs of a group.
  `Wait(counter)` runs any available job, not only the group's, until it hits zero.
  This makes nested parallelism safe: a job may `ParallelFor` and wait without starving the pool.
- `m_WorkerThreadCount == 0` is inline mode:
  `Submit` runs the job on the spot, execution order equals submission order, one thread, easy to step through.
- A push that finds its ring full puts the jobs that did not fit in an overflow list.
  Every thread takes from that list after its own deque.
  Nothing runs on the submitter, so a job may wait for a later job of the same batch.

`JobSystemDesc` picks the methods, and a field it leaves out takes its value from the default policy (next section):

- `m_QueueType`:
  the deque is lock-free Chase-Lev (default); the benchmark set adds spin-locked, and one ring shared by all threads.
- `m_WakeType`:
  idle workers sleep on a futex (default); the benchmark set adds a condition variable.
- `m_ParallelForType`:
  `ParallelFor` splits ranges in halves on demand (default); the benchmark set adds one job per chunk, and batches of them.
- `m_WaitType`:
  `Wait` helps with other jobs (default); the benchmark set adds parking the waiting job's fiber.
  See "Fiber wait".

`SubmitBatch` queues an array of jobs built with `MakeJob` at the cost of one submit.
What each variant costs is in [Benchmarks/Jobs.md](../Benchmarks/Jobs.md).

## Job policy: the choices as data

`JobPolicy` ([JobSystem.h](../../Source/Jobs/JobSystem.h)) is one plain record of the run-time choices that change cost and never change results: the four methods above, `m_BlockingThreadCount` and `m_BackgroundQueueCapacity`.
Its field defaults are the measured best mixture (Chase-Lev, futex wake, lazy binary splitting, help-while-wait, 2 blocking threads, a 1024-job background lane), so they equal what `JobSystemDesc` always defaulted to.

- `DefaultJobPolicy()` is the process-wide policy a `JobSystemDesc` reads for every field it does not name.
  `SetDefaultJobPolicy(policy)` changes it; call it before creating job systems and from one thread (it is a plain record, not an atomic).
- `ParseJobPolicy(text, base, policy)` reads `"key=value,key=value"` over `base`.
  Keys: `queue`, `wake`, `pfor`, `wait` (the names `JobQueueTypeName`, `JobWakeTypeName`, `ParallelForTypeName` and `JobWaitTypeName` return: `chase_lev`, `futex`, `lazy`, `help`) and the counts `blocking`, `background` and `backstop`.
  It returns `false` and leaves `policy` unchanged on an unknown key, an unknown or missing value, or a method this build does not have.
- `DescribeJobPolicy(policy, buffer, capacity)` writes the same text back (`queue=chase_lev,wake=futex,pfor=lazy,wait=help,blocking=2,background=1024`), for logs and test names.
- `backstop` (`m_WakeBackstopMilliseconds`, 0 to 1000, default 0) bounds how long an idle worker sleeps.
  With 0 an idle worker waits on the wake epoch with no timeout, which is what the measurements use.
  Above 0 it sleeps on a mutex and a condition variable and wakes by itself after that many milliseconds, so a missed notification recovers within about that time (longer only if the thread is descheduled).
  The submitting side notifies without taking the mutex, so a notification can still be missed; the timeout is what recovers it.
  The `CONDITION_VARIABLE` benchmark variant keeps its own fixed 2 ms timeout whatever the backstop says.
  `DescribeJobPolicy` names it (`,backstop=5`) only when it is above 0.
- The environment variable `PRISMLAB_JOB_POLICY` holds such a text.
  The first `DefaultJobPolicy()` read applies it, so any test, tool or editor run can change a method with no rebuild: `PRISMLAB_JOB_POLICY=blocking=0 engine_jobs_stress_tests` (PowerShell: set `$env:PRISMLAB_JOB_POLICY` first).
  A text that does not parse is reported on stderr and ignored.

### The benchmark-only methods

A production build offers one configuration.
The other methods exist to be measured (`jobs_bench`, [Benchmarks/Jobs.md](../Benchmarks/Jobs.md)) and to test that every method gives the same results.
They are enumerators that exist only when `JOBS_ENABLE_VARIANTS` is 1: `SPIN_LOCKED_DEQUE`, `SHARED_RING_BUFFER`, `CONDITION_VARIABLE`, `ONE_JOB_PER_CHUNK`, `ONE_JOB_PER_CHUNK_BATCHED` and `SUSPEND_FIBER`.

- CMake option `ENGINE_JOBS_ENABLE_VARIANTS` sets the macro for `engine::jobs` and everything that links it.
  It defaults to the value of `ENGINE_BUILD_TESTS`, so a test build runs the variant tests and builds `jobs_bench`, `engine_jobs_frame_bench` and `engine_jobs_burst_bench`, and a build without tests has one configuration.
  Pass `-DENGINE_JOBS_ENABLE_VARIANTS=OFF` to a test build to run the production-only tests.
- Only the values are gated, never the fields:
  `JobSystemDesc`, `JobPolicy` and `JobSystem` have one layout on every target, so there is no ODR difference between a library and a caller built either way.
  The enumerators keep their numbers (`SPIN_LOCKED_DEQUE` is 0, `CHASE_LEV_DEQUE` is 1, ...) in both builds.
- A value the build does not have (a cast integer, a policy made elsewhere) runs as the production method, and its name prints as `unknown`; `ParseJobPolicy` rejects the names of absent methods.
- The code that serves the absent methods is still compiled but unreachable (`UsesSharedRing` and its siblings in [JobSystem.cpp](../../Source/Jobs/JobSystem.cpp) answer false), so the queue, ring and fiber rows keep one layout.

## All usages

```cpp
#include <Jobs/JobSystem.h>

jobs::JobSystem system(8);                          // 8 workers + the calling thread; 0 = inline mode
jobs::JobSystem system2({ .m_WorkerThreadCount = 8, .m_QueueCapacity = 4096, .m_StealSeed = 7 });
jobs::JobSystem fibers({ .m_WorkerThreadCount = 8, .m_WaitType = jobs::JobWaitType::SUSPEND_FIBER });  // needs ENGINE_JOBS_ENABLE_VARIANTS

// One job, one group. The counter is yours: stack, member or pool. It must outlive the jobs (Wait guarantees that).
jobs::Counter done;
jobs::Submit(system, "MyJob", &done, [&result]() { result = Compute(); });
jobs::Submit(system, "Other", &done, [=]() { ... });       // more jobs in the same group
jobs::Wait(system, done);                                  // helps with any job until `done` reaches zero
bool finished = jobs::IsCounterDone(done);                 // poll instead of waiting (acquire load)

jobs::Submit(system, "FireAndForget", nullptr, fn);        // no counter: you need another way to know it finished

// Long blocking work (a compiler child process, file IO): its own threads, not a worker; same Counter.
// Inline mode, 0 blocking threads or a full queue run it on the caller.
jobs::Counter compiled;
jobs::SubmitBlocking(system, "CompileShader", &compiled, [&request]() { RunCompiler(request); });
if (jobs::IsCounterDone(compiled)) { ... }          // poll from the frame loop instead of waiting inside a job

// Data parallel loop: fn(begin, end, chunkIndex) once per chunk of `minimumItemsPerJob` items; returns when all are done.
// Any minimumItemsPerJob works: 0 means 1, and a minimumItemsPerJob above `count` (UINT32_MAX too) gives one chunk.
jobs::ParallelFor(system, "Integrate", count, 512, [&](u32 begin, u32 end, u32 chunk) { ... });

// A loop that must wait for something else: do useful work meanwhile.
while (!SomethingElseReady()) { if (!jobs::RunOneQueuedJob(system)) { /* nothing to run */ } }

jobs::WorkerCount(system); jobs::ThreadCount(system); jobs::IsInlineMode(system); jobs::CurrentThreadIndex(system);
// Per-thread scratch memory: size the table with ScratchSlotCount(), index it with CurrentScratchSlot().
core::ScratchArenas scratch;
core::CreateScratchArenas(scratch, core::HeapAllocator(), jobs::ScratchSlotCount(system), 1ull << 30);  // false when memory runs out
// memory: the caller's core::MemoryContext, with m_Scratch = &scratch
core::ScratchScope temporary(memory, jobs::CurrentScratchSlot(system));
jobs::JobStats s = jobs::GetJobStats(system);  // m_ExecutedCount, m_StealCount, m_FailedStealCount, m_OverflowQueuedCount, m_BlockingExecutedCount, m_BackgroundExecutedCount
```

Rules a job body must follow:

- Its captured state is at most `JOB_CAPTURED_DATA_BYTES` (40) and trivially copyable: capture references, pointers and small values.
  The `static_assert` in `FillJob` (behind `Submit`) says so.
  A larger state goes into a struct you keep alive, captured by pointer.
- Each job writes only what it owns, so results do not depend on the thread count (the renderer's passes follow this rule).
- A job may call `Submit`, `ParallelFor` and `Wait` on the same system (nesting depth is bounded only by the shape of the work).
- Never throw out of a job: the counter would never reach zero.
- A job that blocks for long goes through `SubmitBlocking`, not `Submit`.
  Examples are a child process, a file or the network (see "Blocking work").
- A job that holds a lock across a `Wait` or a `ParallelFor` puts that wait in a `jobs::IsolationScope` (see "Isolation").
- A job that computes for a long time and that a frame does not wait for goes through `SubmitBackground` (see "Background work").

## One system per application

There is no global job system.
The application creates one `JobSystem` and passes a reference down to every subsystem that runs jobs.
Those are renderer passes, asset decoding and graph evaluation.
It usually has `std::thread::hardware_concurrency() - 1` workers, so the creating thread is the last core.
Tests and tools create their own.
Two systems in one process work, but each owns a full set of threads, so the cores are oversubscribed.
The creating thread is thread 0 and keeps queue 0.
Any other thread may submit and wait too.
It shares an extra locked queue.

## Blocking work

`SubmitBlocking(system, name, counter, fn)` runs `fn` on one of `m_BlockingThreadCount` threads, 2 by default.
These threads exist only for this and run jobs in submission order.
So a job that waits on something outside the process never holds a worker while short jobs queue.

- The counter is the ordinary `Counter`:
  `Wait` and `IsCounterDone` see blocking and normal jobs alike, and one counter may count both kinds.
- A blocking job may `Submit` normal jobs and `Wait` for them.
  To the deques it is a thread that is not a worker.
- Waiting for a blocking job from the frame loop: poll `IsCounterDone`.
- Waiting for a blocking job from inside a job:
  prefer submitting the follow-up work at the end of the blocking job.
- A `Wait` inside a job with `JobWaitType::HELP` runs other jobs while it can.
  When there are none it spins and yields.
- With `SUSPEND_FIBER` the waiting job is parked and the worker keeps running other jobs.
- Layout:
  a FIFO ring of `m_BlockingQueueCapacity` jobs behind a mutex and a condition variable ([BlockingJobQueue](../../Source/Jobs/JobSystemTypes.h#L182)).
  Why a lock is fine here: these jobs run for milliseconds to seconds, so the lock is never the cost, and idle blocking threads sleep in the condition variable instead of polling.
- `m_BlockingThreadCount = 0` or inline mode:
  `SubmitBlocking` runs the job on the caller.
  A full queue (`m_BlockingQueueCapacity`, default 256) also runs the job on the caller.
- Destroying the system stops the workers first and the blocking threads second.
  A running blocking job finishes; queued ones are dropped, but their counters still count down.
  Wait on your counters first: a `SubmitBlocking` during destruction asserts, then runs the job on the caller.

## Background work

`SubmitBackground(system, name, counter, fn)` is for long work that computes: a shader compile, a mesh build.
`Wait` helps with any job in the deques.
So a thread waiting for a short frame job can pick up a long one and return late.
A job submitted here cannot be picked up that way.

- `Wait` runs a background job only when the counter it waits on has one pending.
  A plain `Wait` never does, so the frame-critical path stays free of it.
  Such a `Wait` takes the oldest job of the lane, which may be another caller's.
- Workers take background jobs only when their ordinary pop failed.
  Idle workers run at most `m_BackgroundWorkerLimit` of them at once.
  A `Wait` on a background counter runs its jobs outside that limit.
  The default is 75 percent of the workers, rounded down, at least one and, with two or more workers, at most all but one.
  So with the default limit and two or more workers, ordinary jobs still find a worker.
- A background job may `Submit`, `SubmitBackground` and `Wait`.
  A job waiting on background work helps instead of parking under `SUSPEND_FIBER`.
- Waiting for one from the frame loop: poll `IsCounterDone`, as for `SubmitBlocking`.
- Inline mode, a lane of capacity 0 (`m_BackgroundQueueCapacity`), a full lane and a call inside an `IsolationScope` run the job on the caller.
- Destroying the system drops queued background jobs, like queued ordinary jobs.
- Work that sleeps rather than computes (a file, a child process) still goes through `SubmitBlocking`.
- Layout:
  a FIFO ring of `m_BackgroundQueueCapacity` jobs behind a mutex ([BackgroundJobQueue](../../Source/Jobs/JobSystemTypes.h#L198)), with an atomic queued count and an atomic running count.
  A worker reads the queued count first, so an empty lane costs one relaxed load on the idle path, and takes the mutex only when there is something to run.
  At the worker limit the lane does not count as work for an idle worker (`HasQueuedJobs`), so it does not keep polling for jobs it may not take.

## Isolation

`Wait` helps with any job.
So a thread that holds a lock and waits can pick up an unrelated job that wants the same lock.
That job runs on the same thread, and the thread deadlocks.
`jobs::IsolationScope isolate(system);` opens a scope in which this thread's `Wait` runs only jobs submitted inside the scope:

```cpp
std::lock_guard<std::mutex> lock(cache.m_Mutex);
if (!cache.m_IsValid)
{
    jobs::IsolationScope isolate(system);
    jobs::ParallelFor(system, "BuildCache", count, minimumItemsPerJob, build);
    cache.m_IsValid = true;
}
```

- Other threads still take the region's jobs.
  A thread that does runs them isolated too, so its waits cannot pick up something unrelated either.
- With `SUSPEND_FIBER`, a `Wait` inside a region helps instead of parking.
  A parked lock holder resumes only on its own thread, and that thread must not go on to run unrelated jobs.
- A thread that has no deque of its own runs its region's jobs where they are submitted.
  That gives the same guarantee, without parallelism.
  This applies to a thread that is neither the creator nor a worker, and to every thread with `SPIN_LOCKED_DEQUE` or `SHARED_RING_BUFFER`.
- Inside a region, wait only for jobs submitted inside it.
  A job submitted before the region stays queued, and if no other thread is free to take it, the wait stalls.
- `SubmitBlocking` jobs are not part of the region.
  Regions nest, and the inner one is stricter.

## Choosing a minimumItemsPerJob

`ParallelFor`'s `minimumItemsPerJob` is the items per chunk.
Pick it from the time a chunk takes, not from a count.

- With the default `LAZY_BINARY_SPLITTING`, the chunk size hardly matters until it limits the parallelism.
  Measured over 4 million items of about 1.4 ns (from a run on 2026-11-08 whose benchmark is no longer in the tree): even a 16-item chunk (about 23 ns of work) runs within about 1.4 times the best time, at 8 and at 28 threads.
- With one job per chunk (`ONE_JOB_PER_CHUNK`, or `ONE_JOB_PER_CHUNK_BATCHED`), a 16-item chunk made the loop 5.6 to 10 times slower than one thread.
  The chunk has to hold about 1.5 us of work at 8 threads (1,024 items) and about 6 us at 28 threads (4,096 items) to reach its best time.
  A `Submit` per item behaves like one job per chunk.
- A minimumItemsPerJob so large that there are fewer chunks than threads limits the parallelism.

The measurements behind these are in [Benchmarks/Jobs.md](../Benchmarks/Jobs.md), "Minimum items per job" (2026-11-10).
To see how long your jobs really take, use the zone summary under "Profiling".

## Profiling

Every job is a profiler zone named after its `name` argument (see [Source/Profile](Profile.md)).
The zone is on the thread that ran the job, and blocking jobs record one too.
In Tracy it shows while Tracy runs and a viewer is connected; in the zone statistics while they collect (`profile::BeginZoneStatistics`).
Worker threads are named "Job worker N" and blocking-lane threads "Job blocking N", in the debugger and in Tracy.
`Wait` records "wait (idle)" spans and ParallelFor chunks record "jobs::ParallelFor chunk".
The wait spans go to the zone statistics only: their start is known only once the wait has gone on for a while, and Tracy shows idle time as the gaps between zones anyway.
With fiber waits (`JobWaitType::SUSPEND_FIBER`) the per-job zones go to the zone statistics only, because a parked job's zone would not nest in Tracy.
`m_ShouldRecordJobZones = false` turns the per-job zones off.
With nothing recording they cost two loads per job.
Measured before Tracy was the default, with one call and one load per job, the check cost nothing measurable on fib(27) at 28 threads (a run of 2026-11-07; the raw output was not kept).
That is the best of 7 interleaved rounds, within the run-to-run spread.
Source: [JobsBench.cpp](../../Source/Jobs/Bench/JobsBench.cpp) (`fib(27)`), recorded on 2026-11-07.

`profile::SummarizeZones` gives the same zones per name, while the statistics collect and the workers are idle.
It reports count, total, minimum, median, 99th percentile and maximum, in microseconds, most total time first.
`profile::WriteZoneSummary` writes that as a tab-separated table.
Job names are system names such as `"Integrate"` and `"BuildCache"`, so this is the duration of each system's jobs.
Compare a median against "Choosing a minimumItemsPerJob" to see whether a system's jobs are too small.

## Design choices

Each line names the simpler approach that was not used, what the code does instead, and why.

- A job is a fixed 64-byte `Job` record with a type-erased function pointer, not a `std::function`.
  Why: no heap allocation per job.
- A group of jobs shares a caller-owned `Counter`, not a `shared_ptr<JobCounter>`.
  Why: no allocation, no atomic refcount traffic, and the lifetime is explicit.
- Each queue is a lock-free Chase-Lev deque, not a mutex-protected `std::deque`.
  The spin-locked ring is a benchmark-only variant.
  Why: the numbers in [Benchmarks/Jobs.md](../Benchmarks/Jobs.md).
- A thief starts at a random victim per thread (`m_StealSeed`), not at `self+1, self+2, ...`.
  Why: idle threads do not all probe the same neighbour.
- Each queue keeps its own indices, and a fenced sleeper count tells a submit whether anyone sleeps, instead of one global atomic count of queued jobs.
  Why: no shared counter is touched on every push and pop.
- The thread-local index is valid only for the system that set it, not shared by all systems.
  Why: a worker of system A that uses system B no longer corrupts its identity.
- A full ring sends the jobs that do not fit to an overflow list, instead of growing without bound.
  Why: memory grows only while a ring is full, and no job runs before the rest of its batch is queued.

## Measurements

The table below is the original spin-locked design, measured on 2026-11-01.
Source: [JobsBench.cpp](../../Source/Jobs/Bench/JobsBench.cpp), numbers recorded on 2026-11-01; the code has changed since.
Every variant, measured again side by side with it, is in [Benchmarks/Jobs.md](../Benchmarks/Jobs.md).

Windows 11, 28 logical cores, MSVC 19.44 Release (`/O2`), best of 5, 2026-11-01, `jobs_bench <workers> spin condvar eager`.
`ENGINE_JOBS_MUTEX_QUEUES=ON` builds the mutex variant of the same code.

| Test | Spin lock, 7 workers | Mutex, 7 workers | Spin lock, 27 workers | Mutex, 27 workers |
|---|---|---|---|---|
| 1M tiny jobs, one producer (ns/job) | 387 to 421 | 996 to 1134 | 1267 to 1538 | 1550 to 1669 |
| `ParallelFor`, 65,536 chunks of 16 (ns/chunk) | 438 to 494 | 1008 to 1166 | 1211 to 1581 | 1538 to 1605 |
| recursive fork-join `fib(27)` (ms) | 3.0 | 4.1 | 1.3 to 1.5 | 1.9 to 2.0 |

Inline mode (0 workers): 11.5 ns per job.
Reading: a single producer feeding tiny jobs is the worst case for these locked queues, because all thieves contend for one lock.
Job bodies of a few microseconds hide it.
27 workers on 28 cores leaves no core for the producer, hence the worse single-producer numbers.
A thief takes one job per steal.

### Wake-up cost: burst latency and its fix

Measured 2026-11-01 on the same machine, an Intel Core i7-14700KF.
linux-gcc 13.3 ran in WSL2 Ubuntu with 12 vCPUs.
All runs are Release with 8 workers.
The PC was not reserved for these runs, which adds noise of about 10 to 20 percent on the Windows numbers.
[JobsBurstBench.cpp](../../Source/Jobs/Bench/JobsBurstBench.cpp) (`engine_jobs_burst_bench [workers] [rounds]`) runs rounds.
One round is "submit N tiny jobs (about 20 ns each), `Wait`".
Between rounds the submitter idles for a gap.
With a 1 ms gap every worker is asleep.
With 0 or 50 us they are still polling or have just gone to sleep.
Round time in microseconds, 2000 rounds, p50 / p99.

| Burst, gap | linux-gcc before | linux-gcc after | MSVC before | MSVC after | clang-cl before | clang-cl after |
|---|---|---|---|---|---|---|
| 1 job, 50 us | 7.0 / 10.3 | 7.2 / 17.3 | 1.6 / 2.4 | 1.6 / 1.9 | 1.7 / 2.5 | 1.6 / 2.1 |
| 8 jobs, 50 us | 55.7 / 135 | 7.5 / 11.0 | 12.2 / 27.0 | 1.8 / 2.7 | 12.4 / 25.6 | 1.8 / 2.4 |
| 8 jobs, 1 ms | 62.2 / 182 | 8.1 / 21.4 | 14.3 / 37.0 | 2.2 / 9.0 | 16.7 / 44.6 | 2.1 / 4.9 |
| 64 jobs, 50 us | 1004 / 3483 | 9.0 / 14.2 | 39.3 / 84.7 | 3.8 / 6.0 | 45.8 / 69.5 | 3.6 / 4.3 |
| 64 jobs, 1 ms | 726 / 1344 | 9.5 / 34.3 | 40.3 / 103 | 4.0 / 18.8 | 43.5 / 124 | 4.2 / 9.9 |

Source:
[JobsBurstBench.cpp](../../Source/Jobs/Bench/JobsBurstBench.cpp) and [JobsBench.cpp](../../Source/Jobs/Bench/JobsBench.cpp), numbers recorded on 2026-11-01; the code has changed since.

`jobs_bench` (the throughput table above) did not change beyond run-to-run noise on any compiler: workers rarely sleep while a producer keeps them fed.
After values with 7 workers:

- MSVC: 419 ns/job, 369 ns/chunk, fib(27) 3.05 ms.
- linux-gcc: 411 ns/job, 370 ns/chunk, 2.4 ms.
- clang-cl: 541 ns/job, 411 ns/chunk, 2.3 ms.
The 27-worker lines move by more than 20 percent between runs even without changes.
The cause is steal-miss storms on an oversubscribed machine, so these lines say nothing either way.

Cause:
`SubmitJob` called `notify_one` for every submitted job while any worker was marked asleep.
A sleeper stays counted in `m_SleeperCount` until it has been scheduled and re-taken the mutex.
So a burst of 64 submits made about 64 futex wake calls on the submitting thread.
Under WSL2 one such call costs several microseconds, and more when it has to wake a vCPU.
The 1 job case shows the price of a single call: 7 us versus 1.6 us on Windows.
So 40 chunks per parallel pass times a handful of passes per frame cost about 1.4 ms (an estimate).
The sub-millisecond rounds in the table are that cost: 64 jobs with a 50 us gap took 1 ms.
Fix: at most one notification is in flight (`m_IsWakePending`).
The woken worker passes the wake-up on to the next sleeper when work is still queued.
So wake-ups fan out over the workers instead of running through the submitter.
Going to sleep and leaving the wait both clear the flag, so a notification nobody consumed cannot silence later submits.
Determinism is unaffected: the schedule of jobs never mattered.

The cost of one futex wake under WSL2 is inferred from the 1 job row.
It was not measured with `perf` or `strace`.
Whether the chain wake adds latency for very long jobs is open (the burst table uses 20 ns jobs).
The numbers above leave no gap for these to close, so they are left out:

- lowering `WORKER_IDLE_POLL_COUNT` or the 2 ms sleep timeout
- a batch submit path for `ParallelFor`, since the single in-flight notification already makes it one wake per burst
- padding `m_SleeperCount` and `m_ShouldQuit` onto separate cache lines

Remaining:
a single job after an idle gap still pays one wake call (7 us on WSL2), which is the floor of a futex-based wake.

## Fiber wait (`JobWaitType::SUSPEND_FIBER`)

Benchmark set only (`ENGINE_JOBS_ENABLE_VARIANTS`), never the default:
on the measured suite it is slower than helping (numbers and verdict in [Benchmarks/Jobs.md](../Benchmarks/Jobs.md), "Fiber wait").
The benefit is bounded stack use.
With `HELP`, a job that waits runs the next job on top of its own frame.
So a wait inside a wait inside a wait nests stacks.
With `SUSPEND_FIBER` the waiting job's fiber is parked and the thread continues on another fiber.

- Every thread of the system, the creator and each worker, becomes a fiber.
  Each keeps a pool of up to `m_FibersPerThread` fibers, created on demand.
  Each fiber has `m_FiberStackSize` bytes of stack, reserved as address space and committed as used.
  On Linux, Android and HarmonyOS the stack is mapped with `MAP_NORESERVE`, so strict overcommit does not charge it up front.
- A job should close its `core::ScratchScope`s before waiting:
  their arenas rewind like stacks, while parked fibers resume in any order.
  A wait with a scope open stays on its current stack and helps; builds with assertions also report the misuse.
- `Wait` inside a job:
  run the jobs on top of its own deque first; then take a free fiber, park the running one on the counter, switch.
  The new fiber runs the worker loop (resume a ready fiber, else run a job, else idle).
- The job that finishes the counter pushes the parked fiber on its owner thread's ready stack.
  The owner resumes it between jobs, or when a helping `Wait` or `RunOneQueuedJob` finds no queued work.
  Fibers never change threads, so thread-local storage stays right.
- It falls back to helping in these cases:
  - on threads that are neither the creator nor a worker
  - when a thread's pool is used up
  - when a second fiber waits on a counter another fiber already waits on
  - when the counter has background jobs pending
  - on platforms without a backend
- A counter may get new jobs while a fiber is parked on it.
  The job that resumes the fiber claims it in the same step as its decrement (`COUNTER_RESUMING_BIT`), so it is resumed once.
  Count the jobs of such a counter in the same job system as the wait.
- A background job that parks gives its place under `m_BackgroundWorkerLimit` back until it resumes.
  Without that, parked jobs could hold every place while the counter they wait on gets a background job.
- Backends ([Fiber.h](../../Source/Jobs/Fiber.h)):
  - Windows fibers.
  - A hand-written switch for x86-64 and AArch64 on Linux, Android and HarmonyOS (written for these systems; the AArch64 switch was compiled for Android and HarmonyOS but has not run in the unit tests or on a device).
    It saves only the registers a function call must preserve.
  - glibc `ucontext` on other Linux architectures.
  - None elsewhere (macOS, 32-bit targets, and Windows builds with AddressSanitizer, whose fiber stacks the sanitizer cannot see): `JOBS_HAS_FIBERS` is 0 and `SUSPEND_FIBER` runs as `HELP`.
- Every backend has a guard page below each fiber stack, so a fiber that overflows its `m_FiberStackSize` faults instead of corrupting memory.
  Windows does this through `CreateFiberEx`.
  The Linux, Android and HarmonyOS backends use one `PROT_NONE` page of their own.
  A single frame larger than a page could step over it.
- A worker with parked fibers never sleeps, because nobody wakes it when their counters finish.
  It polls and yields instead.

## How the scheduler works

This section follows one job from `Submit` until its counter reaches zero, then looks at each piece: the deque, stealing, sleeping, waiting and `ParallelFor`.
Line links point at [JobSystem.cpp](../../Source/Jobs/JobSystem.cpp), the file that holds all of it.

### The life of a job

```mermaid
flowchart TD
    S["Submit(system, name, &counter, lambda)"] --> I{"0 workers?"}
    I -- yes --> R0["run on the spot; the counter is never touched"]
    I -- no --> C["counter + 1 (relaxed, before the job is visible)"]
    C --> P["push on the caller's own deque, at the back"]
    P --> F{"ring full?"}
    F -- yes --> O["rest of the batch goes to the overflow list"]
    F -- no --> W
    O --> W["fence, read the sleeper count, wake one sleeper if any"]
    W --> T["some thread finds it: own back, overflow list, then steal from the front of another deque"]
    T --> X["RunJob: open the zone, call the function"]
    X --> D["counter - 1 with release order; Wait and IsCounterDone read zero with acquire"]
```

1. `Submit` copies the lambda into the 40-byte payload of a 64-byte `Job` ([FillJob](../../Source/Jobs/JobSystem.h#L455)).
   Three `static_assert`s refuse a lambda that is too big, over-aligned or not trivially copyable, because queues move jobs with plain copies.
2. [SubmitJob](../../Source/Jobs/JobSystem.cpp#L1308) adds one to the counter before the job is visible.
   Otherwise a fast thief could finish the job and drive the counter to zero while the submitter still has work to push.
   It then pushes on the queue that belongs to the calling thread: queue 0 for the creator, queue `i` for worker `i`, and one extra locked queue for any other thread (`OwnQueueIndex`).
   Submitting from the creator or a worker takes no lock.
3. [WakeAfterPush](../../Source/Jobs/JobSystem.cpp#L1505) wakes a sleeping worker only if one is asleep (see "Sleeping and waking").
4. A thread that wants work calls [TryPopJob](../../Source/Jobs/JobSystem.cpp#L2038):
   its own deque (newest first), then the overflow list, then a steal scan.
   A worker that finds nothing there also tries the background lane, then goes idle.
5. [RunJob](../../Source/Jobs/JobSystem.cpp#L1593) calls the function and [CompleteJobCounter](../../Source/Jobs/JobSystem.cpp#L1642) subtracts one with an acquire-release compare-and-swap.
   So everything the job wrote is visible to the thread that reads zero with `IsCounterDone` (acquire).

Measured floor for this path ([Benchmarks/Jobs.md](../Benchmarks/Jobs.md#inline-mode)):
9.5 to 11.7 ns per job in inline mode, which is the job record and the call without any queue.
With one producer feeding 20 to 28 threads, the default deque stays near 200 to 235 ns per job.
That cost is mostly the job and the queue indices moving between cores, which is why jobs of a few microseconds hide it.

### The deque: layout and protocol

Each thread owns one `JobQueue` ([JobSystemTypes.h](../../Source/Jobs/JobSystemTypes.h#L70)).
Its jobs live in a ring of `JobSlot`s (`m_Slots`), 4096 by default (`DEFAULT_QUEUE_CAPACITY`, rounded up to a power of two, at most 2^20).

```mermaid
flowchart LR
    subgraph ring["ring of slots, slot = counter & (capacity - 1)"]
        direction LR
        A["m_Top: the oldest job. Thieves take here."] --> B["jobs, oldest to newest"] --> C["the newest job. The owner pops here."] --> D["m_Bottom: next free slot. The owner pushes here."]
    end
```

- A slot is one 64-byte job held as eight `std::atomic<u64>` words ([JobSlot](../../Source/Jobs/JobSystemTypes.h#L54)).
  Why atomic words: a thief reads a slot before its compare-and-swap decides whether the job is its own, and the owner may be overwriting that slot at the same time because the ring wrapped.
  With plain memory that read is a data race.
  With relaxed atomic words it is defined, and the half-written copy is thrown away when the swap fails.
  On x86-64 a relaxed 8-byte load or store is a plain `mov`, so this costs nothing there.
- `m_Top` and `m_Bottom` are signed 64-bit counters, each on a cache line of its own.
  Thieves write `m_Top`, the owner writes `m_Bottom`, and one shared line would make every push pay for the thieves' traffic.
  The owner also keeps `m_OwnerTop`, its last reading of `m_Top`, to test for a full ring without touching the thieves' line on every push.
  `m_Top` only grows, so a stale value can only make the ring look fuller than it is.
- **Push** ([ChaseLevPush](../../Source/Jobs/JobSystem.cpp#L464), owner only):
  write the slot words with relaxed stores, then publish with one release store of `m_Bottom`.
  A batch is published with that one store.
  When the ring is full it queues what fits and returns the count, and the caller sends the rest to the overflow list.
- **Pop** ([ChaseLevPop](../../Source/Jobs/JobSystem.cpp#L495), owner only, newest job first):
  1. Return at once if the deque looks empty (two relaxed loads).
  2. Store `m_Bottom - 1` to claim the newest slot, then a full fence, then read `m_Top`.
     The fence orders "claim" before "look at the thieves".
     Either a thief sees the smaller `m_Bottom`, or the owner sees the thief's larger `m_Top`.
  3. If more than one job was left, no thief can reach this one: copy it out and return.
  4. If it was the last job, race the thieves for it with the same compare-and-swap on `m_Top` that they use, and leave the deque empty either way.
- **Steal** ([ChaseLevSteal](../../Source/Jobs/JobSystem.cpp#L547), any other thread, oldest job first):
  1. Return `EMPTY` at once if the deque looks empty.
  2. Load `m_Top`, full fence, load `m_Bottom`.
  3. Copy the slot, then compare-and-swap `m_Top` from `top` to `top + 1`.
     The swap decides who owns the job.
  4. A failed swap is `LOST`: another thief, or the owner popping its last job, won.
     It counts in `m_FailedStealCount`, which is the contention signal in `GetJobStats`.

The cost per operation:

- Owner push:
  eight relaxed stores and one release store, no read-modify-write.
- Owner pop: one fence, plus a compare-and-swap only for the last job.
- Steal:
  one fence and one compare-and-swap, and a thief never blocks the owner.
- An idle thief scanning an empty deque pays two relaxed loads.

Why this and not a lock:

- With a spin lock around each deque (`SPIN_LOCKED_DEQUE`), every thief spins on the one lock the producer also needs.
  With the original design (spin-locked deques and a condition-variable wake), one producer feeding tiny jobs went from 141 ns per job at 2 threads to 1,482 at 28 ([Benchmarks/Jobs.md](../Benchmarks/Jobs.md#one-producer-many-threads-tiny-tiny-own-tiny-batch)).
- The Chase-Lev deque is 1.7 to 6.5 times cheaper for one producer at 4 to 28 threads and, in one interleaved run against the earlier code (no longer in the tree), ran recursive fork-join about 5 percent faster ([Benchmarks/Jobs.md](../Benchmarks/Jobs.md#summary)).
- A shared ring is cheaper for one producer, but it cannot run jobs that submit and wait (see "Known limits").

The method is the one of Chase and Lev (2005) in the C11 memory-order form of Le et al. (2013), as the comment on [CHASE_LEV_DEQUE](../../Source/Jobs/JobSystem.h#L103) says.
The slots are atomic words so the "read first, claim second" step is defined behaviour, which is our addition to the published code.

### Stealing

When a thread's own deque and the overflow list are empty, `TryPopJob` scans the other queues:

1. The start victim is a xorshift32 number scaled into `0 .. m_ScannedQueueCount - 1` by a multiply and a shift (no divide), from a per-thread state seeded from `m_StealSeed` and the thread index.
   With a fixed order (`self + 1`, `self + 2`, ...) every idle thread would hit the same neighbour first and they would all pile onto one deque.
2. It visits every queue once from there, skipping its own, and tries `ChaseLevSteal` on each.
   A thief takes **one** job per visit: stealing half the victim's deque (at most 8 jobs) made no measurable difference in an early experiment whose benchmark is not in the tree (see "Measurements").
3. The first success returns.
   If every queue was empty or lost the race, the thread is idle and the caller decides what to do (spin in `Wait`, poll and sleep in a worker).

The scan is O(queues) in the worst case, and each empty queue costs two relaxed loads.
The foreign-thread queue is part of the scan, so a job submitted by a non-worker thread is stolen like any other.
In `CHASE_LEV_DEQUE` mode that queue is a spin-locked ring of the same capacity as the others (4096 jobs by default), and thieves only try-lock it: a thief that waits is not doing work either.

### Sleeping and waking

A worker runs [WorkerMain](../../Source/Jobs/JobSystem.cpp#L2424):

```mermaid
stateDiagram-v2
    [*] --> Run
    Run --> Run: popped, stole or took a background job
    Run --> Poll: found nothing
    Poll --> Run: HasQueuedJobs became true
    Poll --> Sleep: 256 polls, one CPU pause each, found nothing
    Sleep --> Run: woken by a submit
```

- **Poll.** [WaitForWork](../../Source/Jobs/JobSystem.cpp#L2502) calls `HasQueuedJobs` up to `WORKER_IDLE_POLL_COUNT` (256) times with a CPU pause between.
  This keeps a worker awake across the short gap between two bursts, so a burst needs no wake-up call.
- **Sleep.**
  With the default `WAIT_ON_ADDRESS` the worker counts itself in `m_SleeperCount`, reads the epoch `m_WakeCounter`, clears `m_IsWakePending` (after the read: a late submitter's flag then cannot outlive the sleep), fences, checks the queues once more, and only then waits in `std::atomic::wait` on the epoch (a futex on Linux, `WaitOnAddress` on Windows).
  With the default wake backstop of 0 there is no mutex and no timeout; a nonzero `m_WakeBackstopMilliseconds` sleeps on the condition variable with that timeout.
  The `CONDITION_VARIABLE` benchmark variant sleeps at most `WORKER_SLEEP_TIMEOUT_MILLISECONDS` (2 ms) as a backstop.
- **Wake.**
  A submit pushes, fences, reads `m_SleeperCount`, and wakes only if it is not 0.
  The two fences pair up like the store-buffer pattern: either the sleeper sees the new job in its last queue check, or the submitter sees the sleeper.
  A wake adds one to the epoch and calls `notify_one`, so a wake that lands after the sleeper read the epoch makes `wait` return at once.
- **One wake in flight.** `m_IsWakePending` lets only the submit that flips it from false to true notify.
  The woken worker, as soon as it is awake and before it takes a job, calls `WakeAnotherWorker`: if work is still queued and someone sleeps, it wakes the next sleeper.
  So a burst of 64 submits costs far fewer wake calls than 64, because a wake is skipped while one is already pending (a worker leaving its wait clears the flag, so a long burst can still notify more than once), and the wake-ups fan out over the workers.
  Measured effect, 64 jobs after a 1 ms gap, median round time: 40.3 us to 4.0 us (MSVC) and 726 us to 9.5 us (gcc on WSL2); table under "Wake-up cost" below.
- A worker with parked fibers never sleeps (see "Fiber wait").

Cost on the submit side: one fence and one relaxed load when nobody sleeps.
A sleeper pays the wake-up latency of the operating system, which is the floor of any futex design (about 7 us for a single job after an idle gap on WSL2, same section).

### Waiting

`Wait(counter)` ([source](../../Source/Jobs/JobSystem.cpp#L2170)) is what makes nesting safe and keeps the caller useful:

1. With `SUSPEND_FIBER` it may park instead (see "Fiber wait").
2. Otherwise it loops until `IsCounterDone`: pop and run any job from `TryPopJob`, even an unrelated one.
3. If the counter has background jobs pending, it may run one from the background lane.
4. With nothing to run it spins a CPU pause on each of the first 63 turns (`WAIT_SPINS_BEFORE_YIELD` is 64), then yields the thread on every turn from the 64th.
   It never sleeps: the awaited job may finish within a microsecond, and a sleep-and-wake round trip costs microseconds (see the wake-up numbers below).
   The cost is that a long wait with nothing to run keeps a core busy (see "Known limits").
   With the statistics on, the time spent here shows as "wait (idle)".

Because a waiting thread keeps running jobs, a job that calls `ParallelFor` and waits cannot starve the pool, even when every worker is inside such a job.
The price is the stack depth (see "Known limits") and, for a lock holder, the deadlock that `IsolationScope` exists to prevent.

### ParallelFor: lazy binary splitting

`ParallelFor(system, name, count, minimumItemsPerJob, fn)` runs `fn(begin, end, chunk)` once per chunk of `minimumItemsPerJob` items ([ParallelForErased](../../Source/Jobs/JobSystem.cpp#L3218)).

1. `minimumItemsPerJob` is clamped to `[1, count]`, and the chunk count is `ceil(count / minimumItemsPerJob)`.
   Chunk bounds are computed in 64 bits, so a huge `minimumItemsPerJob` cannot wrap.
2. One chunk, inline mode or no system: run the chunks on the caller, in order.
3. Otherwise the caller runs [RunRange](../../Source/Jobs/JobSystem.cpp#L3313) over all chunks and then calls `Wait` on a counter it keeps on its own stack.

```mermaid
flowchart TD
    A["RunRange(first, last)"] --> B{"first < last?"}
    B -- no --> Z["return"]
    B -- yes --> C{"more than one chunk left and my own deque empty?"}
    C -- yes --> D["Submit job RunRange(middle, last); last = middle"]
    D --> B
    C -- no --> E["run chunk first; first = first + 1"]
    E --> B
```

The rule is "split only when my own deque is empty".
My deque is empty exactly when the half I gave away was taken, which means some other thread was idle.
Example: 10 chunks.
The caller finds its deque empty and pushes chunks 5 to 9 as one job, keeping 0 to 4.
Its deque now holds one job, so it runs chunks 0, 1, 2 in a plain loop and creates no more jobs.
When a thief takes 5 to 9, the deque is empty again, so the caller splits what is left of 0 to 4, and the thief splits 5 to 9 the same way.
With every thread busy a range runs its chunks back to back and makes no job at all.

- Cost:
  the number of jobs follows the number of idle moments, not the number of chunks.
  A 65,536-chunk run makes a few hundred queue operations instead of 65,536 ([Benchmarks/Jobs.md](../Benchmarks/Jobs.md#parallelfor)), and a chunk costs 9 to 18 ns at 2 to 28 threads, against 106 to 1,633 ns with one job per chunk ([Benchmarks/Jobs.md](../Benchmarks/Jobs.md#summary)).
- The job captures a pointer to the shared `RangeJob` on the caller's stack plus two chunk numbers (16 bytes of the 40), so splitting allocates nothing.
  The stack record stays valid because `ParallelFor` does not return before its counter is zero.
- Results do not depend on scheduling:
  the chunk index and the bounds of every chunk are fixed by `count` and `minimumItemsPerJob`.
  A job that writes its own chunk's rows gives the same result at any thread count (`JobsEveryVariantGivesTheSameResults` checks every variant).
- Why not one job per chunk:
  every chunk would be a queue push and a possible steal, and for small chunks that is more time than the work.
  The measured gap is in "Choosing a minimumItemsPerJob".

### The counter

```cpp
struct Counter
{
    std::atomic<i32> m_PendingCount;            // jobs not finished yet
    std::atomic<i32> m_BackgroundPendingCount;  // how many of them are background jobs
    std::atomic<void*> m_SuspendedWaiter;       // fiber parked on this counter (SUSPEND_FIBER only)
};
```

It is 16 bytes ([JobSystem.h](../../Source/Jobs/JobSystem.h#L63)), asserted, because many are made per frame.
`Submit` adds, the end of the job subtracts, and zero means done.
Two high bits of `m_PendingCount` (`COUNTER_WAITER_BIT`, `COUNTER_RESUMING_BIT`) mark a parked fiber (see "Fiber wait").
A job queued inside an `IsolationScope` carries one more bit, the low bit of its counter pointer, because the 64-byte record has no free field; the bit exists only between the push and `RunJob`.

## The record and its rows

`JobSystem` is a plain record with public fields; the behaviour is free functions that take it.
`CreateJobSystem` starts the threads and allocates the rows, `DestroyJobSystem` joins and frees them.
The two constructors and the destructor are those two calls, so a system on the stack cleans up on every path.
A default-constructed `JobSystem` is empty until `CreateJobSystem`.
Code outside `Source/Jobs` reads the fields (tests, tools, the debugger) and never writes them.

Seeing the queues in the debugger:

- Visual Studio and VS Code (`cppvsdbg`): `jobs.natvis` is linked into every PDB that uses `engine::jobs`.
  A `JobSystem` expands to `[queues]` (one row per thread), `[thread stats]` and the lanes; a `JobQueue` expands to `[jobs]`, its live range as `Job` rows, oldest first.
- GDB (and VS Code `cppdbg`): `source Source/Jobs/GDB/JobsPrinters.py`, or in a launch configuration `"setupCommands": [{ "text": "source ${workspaceFolder}/Source/Jobs/GDB/JobsPrinters.py" }]`.
  An LLDB version is not written yet.
- The test `JobsQueueRowsShowQueuedJobs` reads a queue the same way.

Three thread-locals stay:
`t_ThreadSlot` (which system and queue the calling thread belongs to, and its isolation region), `t_BlockingThreadSlot` (a blocking thread's scratch slot) and `t_RandomState` (the thief's victim choice).
Why: a thread's identity is per thread, not per system, and `SubmitJob` and `Wait` read it on every call; one thread-local read is the cheapest way to get it.
The isolation region was folded into `t_ThreadSlot` because a second thread-local cost one more lookup per submit and wait on the path where fib(27) showed a slowdown.

## Per-thread records

`JobQueue`, `JobThreadStats`, `FiberThread` and `RingCell` are aligned to `CACHE_LINE_BYTES` (64 bytes).
A `static_assert` in [JobSystem.cpp](../../Source/Jobs/JobSystem.cpp) keeps the first three whole lines, so two threads never write to one line.
A record shared by threads cost 2.8 to 10 times a padded one in a small test that is no longer in the tree ([Benchmarks/Jobs.md](../Benchmarks/Jobs.md), "Per-thread records").

## Memory

Every row of a job system comes from `JobSystemDesc::m_Allocator` (`core::HeapAllocator()` by default): the queues and their rings, the per-thread statistics, the lanes, the thread tables, the sleep state, and the fiber rows and records.
The allocator must be thread-safe, because workers create fibers and the overflow list grows on any thread.
It must stay valid until `DestroyJobSystem` returns, and everything taken from it is given back by then.
A failed allocation logs and aborts, except a fiber record or stack: then the thread helps while it waits, as with `JobWaitType::HELP`.
Thread stacks, fiber stacks and what `std::thread` allocates do not go through it.
That holds when another thread than the creator destroys the system; on Windows the creator then stays a fiber (`SUSPEND_FIBER` only).
The creator may still be running at that time and may make further systems.
Its thread-local slot then keeps the destroyed system's id, so it finds its index in a later system by thread id.

## Extending

- A new parallel helper:
  build it on `ParallelFor` which already provides waiting, zone names and inline mode (for example a loop over a `std::vector`).
- A different queue: change `JobQueue` in [JobSystemTypes.h](../../Source/Jobs/JobSystemTypes.h), and `PushJobs`, `SubmitJob`, `TryPopOwnJob`, `TryPopJob`, `IsQueueEmpty` and the row allocation in `CreateJobSystem` in [JobSystem.cpp](../../Source/Jobs/JobSystem.cpp).
  The public vocabulary stays.
- A new method or policy field:
  add the enumerator behind `JOBS_ENABLE_VARIANTS` (a method that is not the measured best), add its row to the name tables at the end of [JobSystem.cpp](../../Source/Jobs/JobSystem.cpp), and add it to the lists at the top of the variant section in [JobsTests.cpp](../../Source/Jobs/Tests/JobsTests.cpp) so every loop covers it.
- Job dependencies: submit the dependent job from the first job's last line.
  Or build the dependency order with `engine::graph` and submit the jobs in that order.

## Known limits

- With `JobWaitType::HELP` (the default), `Wait` can nest as deep as the work nests: a job waiting inside a job waiting inside ...
  This is fine for engine workloads.
  `JobWaitType::SUSPEND_FIBER` bounds it, at the cost measured in [Benchmarks/Jobs.md](../Benchmarks/Jobs.md).
- Destroying the system drops jobs still queued: wait on your counters first.
- Inside an `IsolationScope`, a push onto a full ring still runs the job on the submitter: only that thread may take a job of its region.
- A full blocking or background queue still runs the job on the caller.
- With `JobWaitType::HELP`, a thread in `Wait` runs other jobs, spins and yields, so a long wait with nothing to run keeps a core busy.
- Future work includes a wait that sleeps after spinning, job dependencies, and a queue for work that must run on the main thread.
- `JobQueueType::SHARED_RING_BUFFER` cannot run jobs that submit and wait, as in recursive fork-join.
  Help-while-wait takes the oldest job, so the stack grows with the number of queued jobs ([Benchmarks/Jobs.md](../Benchmarks/Jobs.md), "Known limits").
- Zone names are string literals.
  Only the pointer is stored.
