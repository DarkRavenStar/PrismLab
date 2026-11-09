# engine/jobs (`jobs::`)

Work-stealing job system: per-thread deques, caller-owned counters, a `Wait` that helps, and an inline mode (0 workers) for debugging.
Target `engine::jobs` (links `engine::core`, `engine::profile`).
Header: [JobSystem.h](include/jobs/JobSystem.h). Implementation: [JobSystem.cpp](src/JobSystem.cpp). Tests: [JobsTests.cpp](tests/JobsTests.cpp). Benchmarks: [JobsBench.cpp](bench/JobsBench.cpp) (throughput), [JobsFrameBench.cpp](bench/JobsFrameBench.cpp) (frame-shaped latency, `HELP` against `SUSPEND_FIBER`).

## Model in five lines

- Thread 0 is the thread that created the `JobSystem`; threads 1..N are workers. Every thread has one deque.
- A thread pushes and pops at the back of its own deque (LIFO: the job it just made is probably hot in cache).
- Idle threads steal from the front of another deque (FIFO: the oldest job is usually the biggest) starting at a random victim.
- A `Counter` counts unfinished jobs of a group; `Wait(counter)` runs any available job (not only the group's) until it hits zero.
  That is what makes nested parallelism safe: a job may `ParallelFor` and wait without starving the pool.
- `m_WorkerThreads == 0` is inline mode: `Submit` runs the job on the spot, execution order equals submission order, one thread, easy to step through.

`JobSystemDesc` picks the variant: the deque is lock-free Chase-Lev (default) or spin-locked, or all threads share one ring (`m_QueueKind`); idle workers sleep on a futex (default) or a condition variable (`m_WakeKind`); `ParallelFor` splits ranges in halves on demand (default), submits every chunk, or submits in batches (`m_ParallelForKind`); `Wait` helps with other jobs (default) or parks the waiting job's fiber (`m_WaitKind`, see "Fiber wait").
`SubmitBatch` queues an array of jobs built with `MakeJob` at the cost of one submit.
What each costs, side by side with the code before the variants: [BENCHMARKS.md](BENCHMARKS.md).

## All usages

```cpp
#include <jobs/JobSystem.h>

jobs::JobSystem system(8);                          // 8 workers + the calling thread; 0 = inline mode
jobs::JobSystem system2({ .m_WorkerThreadCount = 8, .m_QueueCapacity = 4096, .m_StealSeed = 7 });
jobs::JobSystem fibers({ .m_WorkerThreadCount = 8, .m_WaitKind = jobs::JobWaitKind::SUSPEND_FIBER });  // opt-in

// One job, one group. The counter is yours: stack, member or pool. It must outlive the jobs (Wait guarantees that).
jobs::Counter done;
system.Submit("MyJob", &done, [&result]() { result = Compute(); });
system.Submit("Other", &done, [=]() { ... });       // more jobs in the same group
system.Wait(done);                                  // helps with any job until `done` reaches zero
bool finished = jobs::IsCounterDone(done);                 // poll instead of waiting (acquire load)

system.Submit("FireAndForget", nullptr, fn);        // no counter: you need another way to know it finished

// Long blocking work (a compiler child process, file IO): its own threads, never a worker; same Counter.
jobs::Counter compiled;
system.SubmitBlocking("CompileShader", &compiled, [&request]() { RunCompiler(request); });
if (jobs::IsCounterDone(compiled)) { ... }          // poll from the frame loop instead of waiting inside a job

// Data parallel loop: fn(begin, end, chunkIndex) once per chunk of `grain` items; returns when all are done.
system.ParallelFor("Integrate", count, 512, [&](u32 begin, u32 end, u32 chunk) { ... });

// A loop that must wait for something else: do useful work meanwhile.
while (!SomethingElseReady()) { if (!system.RunOneQueuedJob()) { /* nothing to run */ } }

system.WorkerCount(); system.ThreadCount(); system.IsInlineMode(); system.CurrentThreadIndex();
jobs::JobStats s = system.Stats();  // m_ExecutedCount, m_StolenCount, m_StealMissCount, m_InlineOverflowCount, m_BlockingExecutedCount
```

Rules a job body must follow:

- Its captured state is at most `JOB_PAYLOAD_SIZE` (40) and trivially copyable: capture references, pointers and small values.
  The `static_assert` in `Submit` says so; a larger state goes into a struct you keep alive, captured by pointer.
- Each job writes only what it owns, so results do not depend on the thread count (the renderer's passes follow this rule).
- A job may call `Submit`, `ParallelFor` and `Wait` on the same system (nesting depth is bounded only by the shape of the work).
- Never throw out of a job: the counter would never reach zero.
- A job that blocks for long (a child process, a file, the network) goes through `SubmitBlocking`, not `Submit` (see "Blocking work").
- A job that holds a lock across a `Wait` or a `ParallelFor` puts that wait in a `jobs::Isolate` (see "Isolation").
- A job that computes for a long time and that a frame does not wait for goes through `SubmitBackground` (see "Background work").

## One system per application

There is no global job system: the application creates one `JobSystem` (usually `std::thread::hardware_concurrency() - 1` workers, so that the creating thread is the last core) and passes a reference down to every subsystem that runs jobs (renderer passes, asset decoding, graph evaluation).
Tests and tools create their own; two systems in one process work, but each owns a full set of threads, so the cores are oversubscribed.
The creating thread is thread 0 and keeps queue 0; any other thread may submit and wait too (it shares an extra locked queue).

## Blocking work

`SubmitBlocking(name, counter, fn)` runs `fn` on one of `m_BlockingThreadCount` threads (default 2) that exist only for this, in submission order, so a job that waits on something outside the process never holds a worker while short jobs queue.

- The counter is the ordinary `Counter`: `Wait` and `IsCounterDone` see blocking and normal jobs alike, and one counter may count both kinds.
- A blocking job may `Submit` normal jobs and `Wait` for them; to the deques it is a thread that is not a worker.
- Waiting for a blocking job: from the frame loop, poll `IsCounterDone`; from inside a job, prefer submitting the follow-up work at the end of the blocking job. A `Wait` inside a job with `JobWaitKind::HELP` runs other jobs while it can and spins and yields when there are none; with `SUSPEND_FIBER` the waiting job is parked and the worker keeps running other jobs.
- `m_BlockingThreadCount = 0` or inline mode: `SubmitBlocking` runs the job on the caller. A full queue (`m_BlockingQueueCapacity`, default 256) also runs the job on the caller.
- Destroying the system stops the blocking threads first: a running blocking job finishes, queued ones are dropped (wait on your counters first).

## Background work

`SubmitBackground(name, counter, fn)` is for long work that computes: a shader compile, a mesh build.
`Wait` helps with any job in the deques, so a thread waiting for a short frame job can pick up a long one and return late; a job submitted here cannot be picked up that way.

- `Wait` runs a background job only when the counter it waits on has one pending. A plain `Wait` never does, so the frame-critical path stays free of it.
- Workers take background jobs only when their ordinary pop failed, and at most `m_BackgroundWorkerLimit` at once (default: 75 percent of the workers, at least one, at most all but one), so ordinary jobs always find a worker.
- A background job may `Submit`, `SubmitBackground` and `Wait`; a job waiting on background work helps instead of parking under `SUSPEND_FIBER`.
- Waiting for one from the frame loop: poll `IsCounterDone`, as for `SubmitBlocking`.
- Inline mode, a lane of capacity 0 (`m_BackgroundQueueCapacity`), a full lane and a call inside an `Isolate` run the job on the caller.
- Destroying the system drops queued background jobs, like queued ordinary jobs.
- Work that sleeps rather than computes (a file, a child process) still goes through `SubmitBlocking`.

## Isolation

`Wait` helps with any job, so a thread that holds a lock and waits can pick up an unrelated job that wants the same lock, on the same thread, and deadlock.
`jobs::Isolate isolate(system);` opens a scope in which this thread's `Wait` runs only jobs submitted inside the scope:

```cpp
std::lock_guard<std::mutex> lock(cache.m_Mutex);
if (!cache.m_IsValid)
{
    jobs::Isolate isolate(system);
    system.ParallelFor("BuildCache", count, grain, build);
    cache.m_IsValid = true;
}
```

- Other threads still take the region's jobs, and a thread that does runs them isolated too, so their waits cannot pick up something unrelated either.
- With `SUSPEND_FIBER`, a `Wait` inside a region helps instead of parking: a parked lock holder resumes only on its own thread, and that thread must not go on to run unrelated jobs.
- A thread that has no deque of its own (one that is neither the creator nor a worker, and every thread with `SPIN_LOCK` or `SHARED_RING`) runs its region's jobs where they are submitted: the same guarantee, without parallelism.
- Inside a region, wait only for jobs submitted inside it: a job submitted before the region stays queued, and if no other thread is free to take it, the wait stalls.
- `SubmitBlocking` jobs are not part of the region. Regions nest, and the inner one is stricter.

## Choosing a grain

`ParallelFor`'s `grain` is the items per chunk; pick it from the time a chunk takes, not from a count.

- With the default `SPLIT_HALVES`, about 1 us of work per chunk is enough: below that the loop slows only a little, because few jobs are created.
- With one job per chunk (`EAGER_CHUNKS`, `EAGER_BATCHES`) or with `Submit` per item, a job needs about 5 to 10 us of work to reach its best time.
- A grain so large that there are fewer chunks than threads limits the parallelism.

The measurements behind these are in [BENCHMARKS.md](BENCHMARKS.md), "Grain". To see how long your jobs really take, use the zone summary under "Profiling".

## Profiling

While `engine/profile` captures (`profile::BeginCapture`), every job records a zone named after its `name` argument, on the thread that ran it, including blocking jobs; `Wait` records "wait (idle)" spans and ParallelFor chunks record "jobs::ParallelFor chunk".
`m_ShouldRecordJobZones = false` turns the per-job zones off; with no capture running they cost one call and one load per job: fib(27) at 28 threads took 1.165 ms against 1.146 with the check compiled out (best of 7 interleaved rounds, within the run-to-run spread).
The per-job zones and the wait spans go to the Chrome-trace back end only (`profile::RecordZone`); Tracy sees the ParallelFor chunk zones, which use `PROFILE_ZONE`.

`profile::SummarizeZones` gives the same zones per name, while a capture is running and the workers are idle: count, total, minimum, median, 99th percentile and maximum, in microseconds, most total time first. `profile::WriteZoneSummary` writes that as a tab-separated table.
Job names are system names (`"Integrate"`, `"BuildCache"`), so this is the duration of each system's jobs; compare a median against "Choosing a grain" to see whether a system's jobs are too small.

## What changed from the prototype it was extracted from

| Prototype | Here | Why |
|---|---|---|
| `std::function` per job | fixed 64-byte `Job` record with a type-erased function pointer | no heap allocation per job |
| `shared_ptr<JobCounter>` per group | caller-owned `Counter` | no allocation, no atomic refcount traffic, lifetime is explicit |
| mutex-protected `std::deque` | ring buffer behind a test-and-set spin lock (thieves only try-lock) | 2.5x less time per job in the bench below; a Chase-Lev deque needs atomic 64-byte slots, which hides bugs |
| thieves probe `self+1, self+2, ...` | random start victim per thread (`m_StealSeed`) | idle threads no longer pile onto the same neighbour |
| one global `queued_` atomic | per-queue size + a sleeper count, fenced | no shared counter touched on every push and pop |
| a thread-local index shared by all systems | index valid only for the system that set it | a worker of system A that uses system B no longer corrupts its identity |
| full queue: unbounded growth | full ring: the job runs inline on the submitter | bounded memory, always correct |

## Measurements

The table below is the original spin-locked design, 2026-11-01; every variant, measured again side by side with it, is in [BENCHMARKS.md](BENCHMARKS.md).

Windows 11, 28 logical cores, MSVC 19.44 Release (`/O2`), best of 5, 2026-11-01, `jobs_bench <workers>`.
`ENGINE_JOBS_MUTEX_QUEUES=ON` builds the mutex variant of the same code.

| Test | Spin lock, 7 workers | Mutex, 7 workers | Spin lock, 27 workers | Mutex, 27 workers |
|---|---|---|---|---|
| 1M tiny jobs, one producer (ns/job) | 387 to 421 | 996 to 1134 | 1267 to 1538 | 1550 to 1669 |
| `ParallelFor`, 65,536 chunks of 16 (ns/chunk) | 438 to 494 | 1008 to 1166 | 1211 to 1581 | 1538 to 1605 |
| recursive fork-join `fib(27)` (ms) | 3.0 | 4.1 | 1.3 to 1.5 | 1.9 to 2.0 |

Inline mode (0 workers): 11.5 ns per job.
Reading: a single producer feeding tiny jobs is the worst case for any deque (all thieves contend for one lock); job bodies of a few microseconds hide it.
27 workers on 28 cores leaves no core for the producer, hence the worse single-producer numbers.
Tried and dropped: stealing half of the victim's deque per visit (at most 8 jobs) gave no measurable change, so the simpler single-job steal stays.

### Wake-up cost: burst latency and its fix

Measured 2026-11-01 on the same machine (Intel Core i7-14700KF, WSL2 Ubuntu with 12 vCPUs for linux-gcc 13.3), Release, 8 workers, with other builds possibly running on the PC (noise of about 10 to 20 percent on the Windows numbers).
[JobsBurstBench.cpp](bench/JobsBurstBench.cpp) (`jobs_burst_bench [workers] [rounds]`): one round is "submit N tiny jobs (about 20 ns each), `Wait`"; between rounds the submitter idles for a gap, so with 1 ms every worker is asleep and with 0 or 50 us they are still polling or have just gone to sleep.
Round time in microseconds, 2000 rounds, p50 / p99.

| Burst, gap | linux-gcc before | linux-gcc after | MSVC before | MSVC after | clang-cl before | clang-cl after |
|---|---|---|---|---|---|---|
| 1 job, 50 us | 7.0 / 10.3 | 7.2 / 17.3 | 1.6 / 2.4 | 1.6 / 1.9 | 1.7 / 2.5 | 1.6 / 2.1 |
| 8 jobs, 50 us | 55.7 / 135 | 7.5 / 11.0 | 12.2 / 27.0 | 1.8 / 2.7 | 12.4 / 25.6 | 1.8 / 2.4 |
| 8 jobs, 1 ms | 62.2 / 182 | 8.1 / 21.4 | 14.3 / 37.0 | 2.2 / 9.0 | 16.7 / 44.6 | 2.1 / 4.9 |
| 64 jobs, 50 us | 1004 / 3483 | 9.0 / 14.2 | 39.3 / 84.7 | 3.8 / 6.0 | 45.8 / 69.5 | 3.6 / 4.3 |
| 64 jobs, 1 ms | 726 / 1344 | 9.5 / 34.3 | 40.3 / 103 | 4.0 / 18.8 | 43.5 / 124 | 4.2 / 9.9 |

`jobs_bench` (the throughput table above) did not change beyond run-to-run noise on any compiler: workers rarely sleep while a producer keeps them fed.
After values, 7 workers, MSVC: 419 ns/job, 369 ns/chunk, fib(27) 3.05 ms; linux-gcc: 411 ns/job, 370 ns/chunk, 2.4 ms; clang-cl: 541 ns/job, 411 ns/chunk, 2.3 ms.
The 27-worker lines move by more than 20 percent between runs on the test machine even without changes (steal-miss storms on an oversubscribed machine), so they are not evidence either way.

Cause: `SubmitJob` called `notify_one` for every submitted job while any worker was marked asleep.
A sleeper stays counted in `m_Sleepers` until it has been scheduled and re-taken the mutex, so a burst of 64 submits made about 64 futex wake calls on the submitting thread.
Under WSL2 one such call costs several microseconds, even more when it has to wake a vCPU (the 1 job case shows the price of a single call: 7 us versus 1.6 us on Windows), so 40 chunks per parallel pass times a handful of passes per frame cost about 1.4 ms.
The sub-millisecond rounds in the table are that cost: 64 jobs with a 50 us gap took 1 ms.
Fix: at most one notification is in flight (`m_WakePending`), and the woken worker passes the wake-up on to the next sleeper when work is still queued, so wake-ups fan out over the workers instead of running through the submitter.
Going to sleep and leaving the wait both clear the flag, so a notification nobody consumed cannot silence later submits.
Determinism is unaffected: the schedule of jobs never mattered.

Not verified: the exact cost of one futex wake under WSL2 (inferred from the 1 job row, not measured with `perf` or `strace`); that the chain wake adds no latency for very long jobs (the burst table uses 20 ns jobs).
Not tried: lowering `WORKER_IDLE_POLL_COUNT` or the 2 ms sleep timeout, a batch submit path for `ParallelFor` (the single in-flight notification already makes it one wake per burst), and padding `m_Sleepers` and `m_Quit` onto separate cache lines; the numbers above left no gap for them to close.
Remaining: a single job after an idle gap still pays one wake call (7 us on WSL2), which is the floor of a futex-based wake.

## Fiber wait (`JobWaitKind::SUSPEND_FIBER`)

Opt-in, off by default: on the measured suite it is slower than helping (numbers and verdict in [BENCHMARKS.md](BENCHMARKS.md), "Fiber wait").
What it buys is bounded stacks: with `HELP`, a job that waits runs the next job on top of its own frame, so a wait inside a wait inside a wait nests stacks; with `SUSPEND_FIBER` the waiting job's fiber is parked and the thread continues on another fiber.

- Every thread of the system (the creator and each worker) becomes a fiber and keeps a pool of up to `m_FibersPerThread` fibers with `m_FiberStackSize` bytes of stack each (reserved address space, committed as used), created on demand.
- `Wait` inside a job: take a free fiber, park the running one on the counter, switch. The new fiber runs the worker loop (resume a ready fiber, else run a job, else idle).
- The job that finishes the counter pushes the parked fiber on its owner thread's ready stack; the owner resumes it when it is between jobs. Fibers never change threads, so thread-local storage stays right.
- Falls back to helping: on threads that are neither the creator nor a worker, when a thread's pool is used up, when a second fiber waits on a counter another fiber already waits on, and on platforms without a backend.
- Backends ([Fiber.h](src/Fiber.h)): Windows fibers; a hand-written switch for x86-64 and AArch64 on Linux, Android and HarmonyOS (it saves only the registers a function call must preserve); glibc `ucontext` on other Linux architectures; none elsewhere (`JOBS_HAS_FIBERS` 0, `SUSPEND_FIBER` runs as `HELP`).
- Every backend has a guard page below each fiber stack, so a fiber that overflows its `m_FiberStackSize` faults instead of corrupting memory: Windows through `CreateFiberEx`, the Linux, Android and HarmonyOS backends through one `PROT_NONE` page of their own. A single frame larger than a page could step over it.
- A worker with parked fibers never sleeps (nobody wakes it when their counters finish); it polls and yields instead.

## Per-thread records

`Queue`, `ThreadStats`, `FiberThread` and `RingCell` are aligned to `CACHE_LINE_SIZE` (64 bytes) and a `static_assert` in the constructor keeps the first three whole lines, so two threads never write to one line.
A record shared by threads costs 2.8 to 10 times a padded one ([BENCHMARKS.md](BENCHMARKS.md), "Per-thread records").

## Extending

- A new parallel helper: build it on `ParallelFor` so waiting, zone names and inline mode come for free (for example `ParallelForEach` over a `std::vector`).
- A different queue: change `Queue`, `TryPop` and `SubmitJob` in [JobSystem.cpp](src/JobSystem.cpp) only; the public vocabulary stays.
- Job dependencies: submit the dependent job from the first job's last line, or build the dependency order with `engine::graph` and submit the jobs in that order.

## Known limits

- With `JobWaitKind::HELP` (the default), `Wait` can nest as deep as the work nests (a job waiting inside a job waiting inside ...); fine for engine workloads. `JobWaitKind::SUSPEND_FIBER` bounds it, at the cost measured in [BENCHMARKS.md](BENCHMARKS.md).
- Destroying the system drops jobs still queued: wait on your counters first.
- `JobQueueKind::SharedRing` cannot run jobs that submit and wait (recursive fork-join): help-while-wait takes the oldest job, so the stack grows with the number of queued jobs ([BENCHMARKS.md](BENCHMARKS.md), "Known limits").
- Zone names are string literals; only the pointer is stored.
