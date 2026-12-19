# Source/Jobs (`jobs::`)

This page explains `Source/Jobs`, the one job system that runs all CPU parallel work in PrismLab.
Read it before you write a parallel loop, submit blocking work, or change how workers sleep and steal.
It is a work-stealing job system: per-thread deques, caller-owned counters, a `Wait` that helps, and an inline mode (0 workers) for debugging.
Target `engine::jobs` (links `engine::core` publicly, `engine::platform` and `engine::profile` privately).

- Header: [JobSystem.h](../../Source/Jobs/JobSystem.h): the `JobSystem` record and the free functions (`CreateJobSystem`, `Submit`, `Wait`, `ParallelFor`, ...)
- The rows it points at (queues, per-thread counters, lanes, fiber records): [JobSystemTypes.h](../../Source/Jobs/JobSystemTypes.h)
- Implementation: [JobSystem.cpp](../../Source/Jobs/JobSystem.cpp)
- Debugger views of the queues as job rows: [jobs.natvis](../../Source/Jobs/jobs.natvis) (Visual Studio, VS Code `cppvsdbg`, linked into every PDB) and [Gdb/jobs_printers.py](../../Source/Jobs/Gdb/jobs_printers.py) (GDB)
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
- `m_WorkerThreadCount == 0` is inline mode: `Submit` runs the job on the spot, execution order equals submission order, one thread, easy to step through.
- A push that finds its ring full puts the jobs that did not fit in an overflow list.
  Every thread takes from that list after its own deque.
  Nothing runs on the submitter, so a job may wait for a later job of the same batch.

`JobSystemDesc` picks the methods, and a field it leaves out takes its value from the default policy (next section):

- `m_QueueType`: the deque is lock-free Chase-Lev (default); the benchmark set adds spin-locked, and one ring shared by all threads.
- `m_WakeType`: idle workers sleep on a futex (default); the benchmark set adds a condition variable.
- `m_ParallelForType`: `ParallelFor` splits ranges in halves on demand (default); the benchmark set adds one job per chunk, and batches of them.
- `m_WaitType`: `Wait` helps with other jobs (default); the benchmark set adds parking the waiting job's fiber.
  See "Fiber wait".

`SubmitBatch` queues an array of jobs built with `MakeJob` at the cost of one submit.
What each variant costs is in [Benchmarks/Jobs.md](../Benchmarks/Jobs.md).

## Job policy: the choices as data

`JobPolicy` ([JobSystem.h](../../Source/Jobs/JobSystem.h)) is one plain record of the run-time choices that change cost and never change results: the four methods above, `m_BlockingThreadCount` and `m_BackgroundQueueCapacity`.
Its field defaults are the measured best mixture (Chase-Lev, futex wake, lazy binary splitting, help-while-wait, 2 blocking threads, a 1024-job background lane), so they equal what `JobSystemDesc` always defaulted to.

- `DefaultJobPolicy()` is the process-wide policy a `JobSystemDesc` reads for every field it does not name.
  `SetDefaultJobPolicy(policy)` changes it; call it before creating job systems and from one thread (it is a plain record, not an atomic).
- `ParseJobPolicy(text, base, policy)` reads `"key=value,key=value"` over `base`.
  Keys: `queue`, `wake`, `pfor`, `wait` (the names `JobQueueTypeName`, `JobWakeTypeName`, `ParallelForTypeName` and `JobWaitTypeName` return: `chase_lev`, `futex`, `lazy`, `help`) and the counts `blocking` and `background`.
  It returns `false` and leaves `policy` unchanged on an unknown key, an unknown or missing value, or a method this build does not have.
- `DescribeJobPolicy(policy, buffer, capacity)` writes the same text back (`queue=chase_lev,wake=futex,pfor=lazy,wait=help,blocking=2,background=1024`), for logs and test names.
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
- Only the values are gated, never the fields: `JobSystemDesc`, `JobPolicy` and `JobSystem` have one layout on every target, so there is no ODR difference between a library and a caller built either way.
  The enumerators keep their numbers (`SPIN_LOCKED_DEQUE` is 0, `CHASE_LEV_DEQUE` is 1, ...) in both builds.
- A value the build does not have (a cast integer, a policy made elsewhere) runs as the production method, and its name prints as `unknown`; `ParseJobPolicy` rejects the names of absent methods.
- The code that serves the absent methods is still compiled but unreachable (`UsesSharedRing` and its siblings in [JobSystem.cpp](../../Source/Jobs/JobSystem.cpp) answer false), so the queue, ring and fiber rows keep one layout.

## All usages

```cpp
#include <Jobs/JobSystem.h>

jobs::JobSystem system(8);                          // 8 workers + the calling thread; 0 = inline mode
jobs::JobSystem system2({ .m_WorkerThreadCount = 8, .m_QueueCapacity = 4096, .m_StealSeed = 7 });
jobs::JobSystem fibers({ .m_WorkerThreadCount = 8, .m_WaitType = jobs::JobWaitType::SUSPEND_FIBER });  // opt-in

// One job, one group. The counter is yours: stack, member or pool. It must outlive the jobs (Wait guarantees that).
jobs::Counter done;
jobs::Submit(system, "MyJob", &done, [&result]() { result = Compute(); });
jobs::Submit(system, "Other", &done, [=]() { ... });       // more jobs in the same group
jobs::Wait(system, done);                                  // helps with any job until `done` reaches zero
bool finished = jobs::IsCounterDone(done);                 // poll instead of waiting (acquire load)

jobs::Submit(system, "FireAndForget", nullptr, fn);        // no counter: you need another way to know it finished

// Long blocking work (a compiler child process, file IO): its own threads, never a worker; same Counter.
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

`SubmitBlocking(name, counter, fn)` runs `fn` on one of `m_BlockingThreadCount` threads, 2 by default.
These threads exist only for this and run jobs in submission order.
So a job that waits on something outside the process never holds a worker while short jobs queue.

- The counter is the ordinary `Counter`: `Wait` and `IsCounterDone` see blocking and normal jobs alike, and one counter may count both kinds.
- A blocking job may `Submit` normal jobs and `Wait` for them.
  To the deques it is a thread that is not a worker.
- Waiting for a blocking job from the frame loop: poll `IsCounterDone`.
- Waiting for a blocking job from inside a job: prefer submitting the follow-up work at the end of the blocking job.
- A `Wait` inside a job with `JobWaitType::HELP` runs other jobs while it can.
  When there are none it spins and yields.
- With `SUSPEND_FIBER` the waiting job is parked and the worker keeps running other jobs.
- `m_BlockingThreadCount = 0` or inline mode: `SubmitBlocking` runs the job on the caller. A full queue (`m_BlockingQueueCapacity`, default 256) also runs the job on the caller.
- Destroying the system stops the workers first and the blocking threads second.
  A running blocking job finishes; queued ones are dropped, but their counters still count down.
  Wait on your counters first: a `SubmitBlocking` during destruction asserts, then runs the job on the caller.

## Background work

`SubmitBackground(name, counter, fn)` is for long work that computes: a shader compile, a mesh build.
`Wait` helps with any job in the deques.
So a thread waiting for a short frame job can pick up a long one and return late.
A job submitted here cannot be picked up that way.

- `Wait` runs a background job only when the counter it waits on has one pending. A plain `Wait` never does, so the frame-critical path stays free of it.
  Such a `Wait` takes the oldest job of the lane, which may be another caller's.
- Workers take background jobs only when their ordinary pop failed.
  Idle workers run at most `m_BackgroundWorkerLimit` of them at once.
  A `Wait` on a background counter runs its jobs outside that limit.
  The default is 75 percent of the workers, at least one and at most all but one.
  So ordinary jobs always find a worker.
- A background job may `Submit`, `SubmitBackground` and `Wait`.
  A job waiting on background work helps instead of parking under `SUSPEND_FIBER`.
- Waiting for one from the frame loop: poll `IsCounterDone`, as for `SubmitBlocking`.
- Inline mode, a lane of capacity 0 (`m_BackgroundQueueCapacity`), a full lane and a call inside an `IsolationScope` run the job on the caller.
- Destroying the system drops queued background jobs, like queued ordinary jobs.
- Work that sleeps rather than computes (a file, a child process) still goes through `SubmitBlocking`.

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
- `SubmitBlocking` jobs are not part of the region. Regions nest, and the inner one is stricter.

## Choosing a minimumItemsPerJob

`ParallelFor`'s `minimumItemsPerJob` is the items per chunk.
Pick it from the time a chunk takes, not from a count.

- With the default `LAZY_BINARY_SPLITTING`, about 1 us of work per chunk is enough.
  Below that the loop slows only a little, because few jobs are created.
- With one job per chunk, or with `Submit` per item, a job needs about 5 to 10 us of work.
  Then it reaches its best time.
  One job per chunk means `ONE_JOB_PER_CHUNK` or `ONE_JOB_PER_CHUNK_BATCHED`.
- A minimumItemsPerJob so large that there are fewer chunks than threads limits the parallelism.

The measurements behind these are in [Benchmarks/Jobs.md](../Benchmarks/Jobs.md), "Minimum items per job". To see how long your jobs really take, use the zone summary under "Profiling".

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
Measured before Tracy was the default, with one call and one load per job: fib(27) at 28 threads took 1.165 ms against 1.146 with the check compiled out.
That is the best of 7 interleaved rounds, within the run-to-run spread.

`profile::SummarizeZones` gives the same zones per name, while the statistics collect and the workers are idle.
It reports count, total, minimum, median, 99th percentile and maximum, in microseconds, most total time first.
`profile::WriteZoneSummary` writes that as a tab-separated table.
Job names are system names such as `"Integrate"` and `"BuildCache"`, so this is the duration of each system's jobs.
Compare a median against "Choosing a minimumItemsPerJob" to see whether a system's jobs are too small.

## Design choices

Each line names the simpler approach that was not used, what the code does instead, and why.

- A job is a fixed 64-byte `Job` record with a type-erased function pointer, not a `std::function`. Why: no heap allocation per job.
- A group of jobs shares a caller-owned `Counter`, not a `shared_ptr<JobCounter>`. Why: no allocation, no atomic refcount traffic, and the lifetime is explicit.
- Each queue is a lock-free Chase-Lev deque, not a mutex-protected `std::deque`. The spin-locked ring is a benchmark-only variant. Why: the numbers in [Benchmarks/Jobs.md](../Benchmarks/Jobs.md).
- A thief starts at a random victim per thread (`m_StealSeed`), not at `self+1, self+2, ...`. Why: idle threads do not all probe the same neighbour.
- Each queue keeps its own size and a sleeper count, fenced, instead of one global `queued_` atomic. Why: no shared counter is touched on every push and pop.
- The thread-local index is valid only for the system that set it, not shared by all systems. Why: a worker of system A that uses system B no longer corrupts its identity.
- A full ring sends the jobs that do not fit to an overflow list, instead of growing without bound. Why: memory grows only while a ring is full, and no job runs before the rest of its batch is queued.

## Measurements

The table below is the original spin-locked design, measured on 2026-11-01.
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
Stealing half of the victim's deque per visit (at most 8 jobs) made no measurable difference, so a thief takes a single job.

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

`jobs_bench` (the throughput table above) did not change beyond run-to-run noise on any compiler: workers rarely sleep while a producer keeps them fed.
After values with 7 workers:

- MSVC: 419 ns/job, 369 ns/chunk, fib(27) 3.05 ms.
- linux-gcc: 411 ns/job, 370 ns/chunk, 2.4 ms.
- clang-cl: 541 ns/job, 411 ns/chunk, 2.3 ms.
The 27-worker lines move by more than 20 percent between runs even without changes.
The cause is steal-miss storms on an oversubscribed machine, so these lines say nothing either way.

Cause: `SubmitJob` called `notify_one` for every submitted job while any worker was marked asleep.
A sleeper stays counted in `m_SleeperCount` until it has been scheduled and re-taken the mutex.
So a burst of 64 submits made about 64 futex wake calls on the submitting thread.
Under WSL2 one such call costs several microseconds, and more when it has to wake a vCPU.
The 1 job case shows the price of a single call: 7 us versus 1.6 us on Windows.
So 40 chunks per parallel pass times a handful of passes per frame cost about 1.4 ms.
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

Remaining: a single job after an idle gap still pays one wake call (7 us on WSL2), which is the floor of a futex-based wake.

## Fiber wait (`JobWaitType::SUSPEND_FIBER`)

Benchmark set only (`ENGINE_JOBS_ENABLE_VARIANTS`), never the default: on the measured suite it is slower than helping (numbers and verdict in [Benchmarks/Jobs.md](../Benchmarks/Jobs.md), "Fiber wait").
The benefit is bounded stack use.
With `HELP`, a job that waits runs the next job on top of its own frame.
So a wait inside a wait inside a wait nests stacks.
With `SUSPEND_FIBER` the waiting job's fiber is parked and the thread continues on another fiber.

- Every thread of the system, the creator and each worker, becomes a fiber.
  Each keeps a pool of up to `m_FibersPerThread` fibers, created on demand.
  Each fiber has `m_FiberStackSize` bytes of stack, reserved as address space and committed as used.
  On Linux, Android and HarmonyOS the stack is mapped with `MAP_NORESERVE`, so strict overcommit does not charge it up front.
- A job should close its `core::ScratchScope`s before waiting: their arenas rewind like stacks, while parked fibers resume in any order.
  A wait with a scope open stays on its current stack and helps; builds with assertions also report the misuse.
- `Wait` inside a job: run the jobs on top of its own deque first; then take a free fiber, park the running one on the counter, switch. The new fiber runs the worker loop (resume a ready fiber, else run a job, else idle).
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
  - A hand-written switch for x86-64 and AArch64 on Linux, Android and HarmonyOS. It saves only the registers a function call must preserve.
  - glibc `ucontext` on other Linux architectures.
  - None elsewhere: `JOBS_HAS_FIBERS` is 0 and `SUSPEND_FIBER` runs as `HELP`.
- Every backend has a guard page below each fiber stack, so a fiber that overflows its `m_FiberStackSize` faults instead of corrupting memory.
  Windows does this through `CreateFiberEx`.
  The Linux, Android and HarmonyOS backends use one `PROT_NONE` page of their own.
  A single frame larger than a page could step over it.
- A worker with parked fibers never sleeps, because nobody wakes it when their counters finish.
  It polls and yields instead.

## The record and its rows

`JobSystem` is a plain record with public fields; the behaviour is free functions that take it.
`CreateJobSystem` starts the threads and allocates the rows, `DestroyJobSystem` joins and frees them.
The two constructors and the destructor are those two calls, so a system on the stack cleans up on every path.
A default-constructed `JobSystem` is empty until `CreateJobSystem`.
Code outside `Source/Jobs` reads the fields (tests, tools, the debugger) and never writes them.

Seeing the queues in the debugger:

- Visual Studio and VS Code (`cppvsdbg`): `jobs.natvis` is linked into every PDB that uses `engine::jobs`.
  A `JobSystem` expands to `[queues]` (one row per thread), `[thread stats]` and the lanes; a `JobQueue` expands to `[jobs]`, its live range as `Job` rows, oldest first.
- GDB (and VS Code `cppdbg`): `source Source/Jobs/Gdb/jobs_printers.py`, or in a launch configuration `"setupCommands": [{ "text": "source ${workspaceFolder}/Source/Jobs/Gdb/jobs_printers.py" }]`.
  An LLDB version is not written yet.
- The test `JobsQueueRowsShowQueuedJobs` reads a queue the same way.

Three thread-locals stay: `t_ThreadSlot` (which system and queue the calling thread belongs to, and its isolation region), `t_BlockingThreadSlot` (a blocking thread's scratch slot) and `t_RandomState` (the thief's victim choice).
Why: a thread's identity is per thread, not per system, and `SubmitJob` and `Wait` read it on every call; one thread-local read is the cheapest way to get it.
The isolation region was folded into `t_ThreadSlot` because a second thread-local cost one more lookup per submit and wait on the path where fib(27) showed a slowdown.

## Per-thread records

`JobQueue`, `JobThreadStats`, `FiberThread` and `RingCell` are aligned to `CACHE_LINE_BYTES` (64 bytes).
A `static_assert` in [JobSystem.cpp](../../Source/Jobs/JobSystem.cpp) keeps the first three whole lines, so two threads never write to one line.
A record shared by threads costs 2.8 to 10 times a padded one ([Benchmarks/Jobs.md](../Benchmarks/Jobs.md), "Per-thread records").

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

- A new parallel helper: build it on `ParallelFor` which already provides waiting, zone names and inline mode (for example `ParallelForEach` over a `std::vector`).
- A different queue: change `JobQueue` in [JobSystemTypes.h](../../Source/Jobs/JobSystemTypes.h), and `PushJobs`, `SubmitJob`, `TryPopOwnJob`, `TryPopJob`, `IsQueueEmpty` and the row allocation in `CreateJobSystem` in [JobSystem.cpp](../../Source/Jobs/JobSystem.cpp).
  The public vocabulary stays.
- A new method or policy field: add the enumerator behind `JOBS_ENABLE_VARIANTS` (a method that is not the measured best), add its row to the name tables at the end of [JobSystem.cpp](../../Source/Jobs/JobSystem.cpp), and add it to the lists at the top of the variant section in [JobsTests.cpp](../../Source/Jobs/Tests/JobsTests.cpp) so every loop covers it.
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
