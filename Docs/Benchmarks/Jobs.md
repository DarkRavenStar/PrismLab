# Source/Jobs benchmarks

This page is for anyone choosing or changing a `JobSystemDesc` variant, or checking why the defaults are what they are.
It records what each job-system variant costs on one machine, and the defaults that follow from it.
To run the benchmarks yourself, see [Reproduce](#reproduce) at the end.

The variants are picked with `JobSystemDesc`: `m_QueueType`, `m_WakeType`, `m_ParallelForType` and `m_WaitType`.
See [JobSystem.h](../../Source/Jobs/JobSystem.h).

## Summary

The defaults of `JobSystemDesc` are the rows marked default: Queue, Wake, ParallelFor and Wait (`HELP`).

| Choice | Pick | Why |
|---|---|---|
| Queue | `JobQueueType::CHASE_LEV_DEQUE` | 1.7 to 6.5 times cheaper than the spin-locked deque for one producer at 4 to 28 threads (tiny), and it runs recursive fork-join |
| Wake | `JobWakeType::WAIT_ON_ADDRESS` | no timeout polling; against `CONDITION_VARIABLE` (tables `chaselev` and `chaselev+futex+split`) ahead in fan-out from 16 threads up (10 to 12 against 12 to 14 us) and mixed in tiny jobs (14 percent faster at 4 threads, 33 percent slower at 8) |
| ParallelFor | `ParallelForType::LAZY_BINARY_SPLITTING` | 9 to 18 ns per chunk instead of 106 to 1,633 at 2 to 28 threads: most chunks never touch a queue |
| Not a default | `JobQueueType::SHARED_RING_BUFFER` | the cheapest for one producer (69 to 81 ns per job at 4 to 28 threads), but it cannot run jobs that submit and wait (see "Known limits") |
| Wait (default) | `JobWaitType::HELP` | help-while-wait: as fast or faster in most throughput tests, and in frame-shaped work from 12 threads up ("Fiber wait", "Frame-shaped work") |
| Not a default | `JobWaitType::SUSPEND_FIBER` | shorter frame tails at 4 and 8 threads and about half the 99th-percentile wait-to-resume latency inside long jobs; see "When to choose which" |

At 4 to 28 threads the defaults beat the original design, `baseline`, in every test.
Most tests are several times faster.
At 2 threads tiny-own is slower (76 against 63 ns) and tiny-batch is level.
Recursive fork-join (`fib`) also beats the earlier code, from before the variants.
It takes 1.14 against 1.21 ms at 28 threads (see "Recursive fork-join against the earlier code").

## Machine and method

- Intel Core i7-14700KF:
  8 performance cores with two hardware threads each and 12 efficiency cores, 28 logical processors.
- Windows 11.
- MSVC 19.40.33821, Release (`/O2`), engine preset `msvc`, 2026-11-06.
- `jobs_bench <workers> <queue> <wake> <parallel-for>`, best of 5 repeats per test, one process per table cell.
- Threads = workers + 1:
  the producer (the thread that created the system) counts as one.
- [JobsSweep.py](../../Source/Jobs/Bench/JobsSweep.py) runs every variant at 1, 2, 4, 8, 12, 16, 20, 24 and 28 threads.
- Nothing else ran on the machine during the sweep.
- 1 thread is inline mode (no workers), the same code for every variant, so it is run once and repeated in each column.
- Source:
  `jobs_bench` (Source/Jobs/Bench/JobsBench.cpp) for the variant tables and the sections that name it, `engine_jobs_frame_bench` (Source/Jobs/Bench/JobsFrameBench.cpp) for the frame-shaped tables.
  Sections whose test has no benchmark source in the tree say so.

### The tables

- One table per variant, named `queue+wake+parallel-for[+wait]` with the arguments `jobs_bench` takes.
- `baseline` is the original design: `SPIN_LOCKED_DEQUE`, `CONDITION_VARIABLE`, `ONE_JOB_PER_CHUNK`.
- Variants without a wake or ParallelFor part use `CONDITION_VARIABLE` and `ONE_JOB_PER_CHUNK`.
- Variants without a wait part use `HELP`.

### How the results are checked

Every repeat checks its results, so a fast wrong answer cannot pass for a fast right one.
A mismatch prints `WRONG RESULT` and stops the sweep:

- tiny:
  the jobs add 1 each to a shared sum, which must equal the job count (2^20).
- ParallelFor: every chunk adds `end - begin` to the same sum.
  The sum must equal 2 x 2^20, so a chunk that is lost or run twice changes it.
- tiny-own and tiny-batch: the per-thread counters must add up to 2 x 2^20.
- fib(27) must return 196,418.

The tests are stricter.
They run every variant at 1 and 8 workers ([JobsTests.cpp](../../Source/Jobs/Tests/JobsTests.cpp), `JobsEveryVariantGivesTheSameResults`): every ParallelFor index is hit exactly once and every chunk has the bounds `[chunk x minimumItemsPerJob, min(count, (chunk + 1) x minimumItemsPerJob))`.

## The variants

| Name in code | What it is |
|---|---|
| `JobQueueType::SPIN_LOCKED_DEQUE` | One ring deque per thread behind a test-and-set lock; thieves only try-lock; the original design. |
| `JobQueueType::CHASE_LEV_DEQUE` | One lock-free work-stealing deque per thread (Chase and Lev 2005, in the C11 form of Le et al. 2013): the owner pushes with a release store and pops with one fence; only popping the last job and stealing cost a compare-and-swap. |
| `JobQueueType::SHARED_RING_BUFFER` | One bounded lock-free ring for all threads (Vyukov's MPMC queue, a sequence number per cell): FIFO, nothing to steal. |
| `JobWakeType::CONDITION_VARIABLE` | Idle workers sleep on a condition variable with a short timeout (the original). |
| `JobWakeType::WAIT_ON_ADDRESS` | Idle workers sleep in `std::atomic::wait` on a wake counter; at most one wake in flight, chained: the woken worker wakes the next if work is left. |
| `ParallelForType::ONE_JOB_PER_CHUNK` | `ParallelFor` submits one job per chunk up front (the original). |
| `ParallelForType::ONE_JOB_PER_CHUNK_BATCHED` | The same jobs, submitted 64 at a time through `SubmitBatch`: one counter add, one publish and one wake per batch. |
| `ParallelForType::LAZY_BINARY_SPLITTING` | The caller runs the range itself and, whenever its own queue is empty, submits the upper half of what is left as one job (lazy binary splitting); thieves split what they take the same way. |

Records stay fixed 64-byte rows in every variant: no allocation per job.
`SubmitBatch(system, jobs, count)` is public API in every variant.
`MakeJob` builds the rows for it.

The wait kinds (`JobSystemDesc::m_WaitType`):

| Name in code | What it is |
|---|---|
| `JobWaitType::HELP` | `Wait` runs other queued jobs on the same stack until its counter is done (the original). |
| `JobWaitType::SUSPEND_FIBER` | A wait inside a job runs the jobs on top of its own deque, then parks its fiber; the thread continues on a pooled fiber, and the parked one resumes on the same thread once the counter is done ([Modules/Jobs.md](../Modules/Jobs.md), "Fiber wait"). |

## Results

[JobsSweep.py](../../Source/Jobs/Bench/JobsSweep.py), one process per cell, best of 5 repeats.
One cell is an outlier: `spin+futex+split` fib at 28 threads (2.79 ms) was one slow process.
The interleaved runs in "Recursive fork-join against the earlier code" put the spin-locked deque at 1.21 ms there.

### baseline (spin / condvar / eager)

| Threads | tiny (ns/job) | tiny-own (ns/job) | tiny-batch (ns/job) | ParallelFor (ns/chunk) | fan-out/in (us/round) | fib(27) (ms) |
|---|---|---|---|---|---|---|
| 1 | 11.7 | 9.5 | 6.1 | 4.5 | 10.28 | 10.855 |
| 2 | 141.2 | 63.2 | 71.2 | 106.3 | 7.27 | 11.821 |
| 4 | 200.6 | 200.0 | 123.8 | 262.9 | 18.15 | 5.991 |
| 8 | 355.0 | 371.6 | 165.9 | 395.2 | 28.89 | 3.004 |
| 12 | 609.5 | 604.3 | 317.2 | 767.6 | 47.21 | 2.298 |
| 16 | 723.9 | 732.5 | 388.9 | 924.2 | 53.94 | 1.895 |
| 20 | 989.1 | 1010.3 | 461.8 | 896.8 | 67.40 | 1.536 |
| 24 | 1025.0 | 930.9 | 488.5 | 1136.9 | 70.69 | 1.453 |
| 28 | 1482.3 | 1468.2 | 540.1 | 1632.9 | 91.06 | 1.280 |

### chaselev (chaselev / condvar / eager)

| Threads | tiny (ns/job) | tiny-own (ns/job) | tiny-batch (ns/job) | ParallelFor (ns/chunk) | fan-out/in (us/round) | fib(27) (ms) |
|---|---|---|---|---|---|---|
| 1 | 11.7 | 9.5 | 6.1 | 4.5 | 10.28 | 10.855 |
| 2 | 56.9 | 60.5 | 77.1 | 34.9 | 6.82 | 11.234 |
| 4 | 120.8 | 131.5 | 107.8 | 108.4 | 6.98 | 5.627 |
| 8 | 130.4 | 184.4 | 139.7 | 155.7 | 9.56 | 2.838 |
| 12 | 186.5 | 184.2 | 146.2 | 175.1 | 10.78 | 2.122 |
| 16 | 202.9 | 208.1 | 185.0 | 202.3 | 12.38 | 1.693 |
| 20 | 233.2 | 235.2 | 215.4 | 231.9 | 13.85 | 1.457 |
| 24 | 231.8 | 235.7 | 205.7 | 231.8 | 14.21 | 1.278 |
| 28 | 228.8 | 225.1 | 204.2 | 226.5 | 14.16 | 1.173 |

### ring (ring / condvar / eager)

| Threads | tiny (ns/job) | tiny-own (ns/job) | tiny-batch (ns/job) | ParallelFor (ns/chunk) | fan-out/in (us/round) | fib(27) (ms) |
|---|---|---|---|---|---|---|
| 1 | 11.7 | 9.5 | 6.1 | 4.5 | 10.28 | 10.855 |
| 2 | 45.8 | 38.8 | 37.7 | 56.3 | 6.24 | n/a |
| 4 | 69.4 | 57.3 | 44.6 | 73.4 | 5.17 | n/a |
| 8 | 71.0 | 54.2 | 41.1 | 83.8 | 7.47 | n/a |
| 12 | 80.6 | 52.6 | 76.3 | 96.7 | 8.76 | n/a |
| 16 | 73.9 | 65.6 | 56.0 | 109.5 | 8.55 | n/a |
| 20 | 72.0 | 57.2 | 76.0 | 105.5 | 9.53 | n/a |
| 24 | 70.7 | 59.8 | 53.1 | 104.8 | 10.65 | n/a |
| 28 | 74.2 | 63.8 | 48.9 | 103.6 | 10.63 | n/a |

### spin+futex+split (spin / futex / split)

| Threads | tiny (ns/job) | tiny-own (ns/job) | tiny-batch (ns/job) | ParallelFor (ns/chunk) | fan-out/in (us/round) | fib(27) (ms) |
|---|---|---|---|---|---|---|
| 1 | 11.7 | 9.5 | 6.1 | 4.5 | 10.28 | 10.855 |
| 2 | 83.4 | 97.1 | 63.0 | 12.7 | 7.48 | 11.843 |
| 4 | 218.1 | 219.5 | 99.9 | 13.8 | 16.03 | 5.916 |
| 8 | 386.2 | 396.3 | 224.7 | 9.7 | 29.96 | 2.995 |
| 12 | 574.4 | 582.7 | 313.8 | 11.1 | 41.90 | 2.204 |
| 16 | 707.2 | 739.4 | 370.4 | 16.6 | 53.86 | 1.910 |
| 20 | 731.8 | 788.0 | 392.0 | 18.6 | 50.91 | 1.546 |
| 24 | 900.8 | 1003.1 | 491.3 | 16.8 | 45.15 | 1.346 |
| 28 | 1192.6 | 1217.8 | 434.2 | 15.3 | 82.10 | 2.794 |

### chaselev+futex+split (chaselev / futex / split)

| Threads | tiny (ns/job) | tiny-own (ns/job) | tiny-batch (ns/job) | ParallelFor (ns/chunk) | fan-out/in (us/round) | fib(27) (ms) |
|---|---|---|---|---|---|---|
| 1 | 11.7 | 9.5 | 6.1 | 4.5 | 10.28 | 10.855 |
| 2 | 78.0 | 76.2 | 71.0 | 8.6 | 7.09 | 11.244 |
| 4 | 104.2 | 132.9 | 100.9 | 12.0 | 7.21 | 5.624 |
| 8 | 173.5 | 163.3 | 146.9 | 11.2 | 10.39 | 2.886 |
| 12 | 192.3 | 220.1 | 161.5 | 15.1 | 11.63 | 2.127 |
| 16 | 215.5 | 211.1 | 205.5 | 16.3 | 10.17 | 1.699 |
| 20 | 203.3 | 200.8 | 184.8 | 17.9 | 10.33 | 1.420 |
| 24 | 211.1 | 214.4 | 196.2 | 15.3 | 11.12 | 1.310 |
| 28 | 216.6 | 214.3 | 194.7 | 14.5 | 11.85 | 1.154 |

### chaselev+futex+batches (chaselev / futex / batches)

| Threads | tiny (ns/job) | tiny-own (ns/job) | tiny-batch (ns/job) | ParallelFor (ns/chunk) | fan-out/in (us/round) | fib(27) (ms) |
|---|---|---|---|---|---|---|
| 1 | 11.7 | 9.5 | 6.1 | 4.5 | 10.28 | 10.855 |
| 2 | 80.3 | 80.3 | 72.6 | 68.5 | 6.72 | 11.396 |
| 4 | 102.8 | 124.4 | 109.1 | 76.2 | 7.20 | 5.619 |
| 8 | 175.2 | 174.3 | 148.5 | 136.6 | 10.35 | 2.846 |
| 12 | 188.9 | 188.7 | 172.5 | 138.6 | 12.15 | 2.125 |
| 16 | 217.1 | 203.9 | 190.3 | 188.8 | 12.06 | 1.718 |
| 20 | 200.4 | 206.0 | 185.9 | 175.7 | 12.24 | 1.474 |
| 24 | 182.4 | 187.0 | 166.7 | 162.7 | 11.04 | 1.273 |
| 28 | 213.1 | 212.5 | 190.1 | 192.8 | 12.78 | 1.155 |

### chaselev+futex+split+fiber (chaselev / futex / split / fiber)

| Threads | tiny (ns/job) | tiny-own (ns/job) | tiny-batch (ns/job) | ParallelFor (ns/chunk) | fan-out/in (us/round) | fib(27) (ms) |
|---|---|---|---|---|---|---|
| 1 | 11.7 | 9.5 | 6.1 | 4.5 | 10.28 | 10.855 |
| 2 | 95.8 | 97.1 | 70.8 | 8.1 | 7.02 | 11.156 |
| 4 | 106.5 | 108.3 | 104.5 | 13.3 | 6.40 | 5.682 |
| 8 | 162.7 | 166.4 | 142.5 | 14.2 | 10.07 | 2.922 |
| 12 | 193.2 | 192.6 | 172.4 | 12.0 | 11.53 | 2.191 |
| 16 | 215.5 | 197.5 | 189.8 | 17.5 | 11.49 | 1.785 |
| 20 | 215.9 | 206.7 | 185.6 | 17.1 | 10.87 | 1.571 |
| 24 | 214.6 | 208.5 | 189.7 | 13.5 | 13.03 | 1.424 |
| 28 | 205.3 | 212.6 | 190.9 | 18.8 | 11.25 | 1.278 |

## Recursive fork-join against the earlier code

fib(27) alone, the same source built against each version and run interleaved.
Each cell is the best time in ms over 7 rounds of 9 to 21 runs per process:

| Build | 1 thread | 8 threads | 28 threads |
|---|---|---|---|
| earlier code (spin-locked deque, help) | 10.75 | 2.94 | 1.21 |
| this code, `SPIN_LOCKED_DEQUE` | 10.84 | 2.98 | 1.22 |
| this code, `CHASE_LEV_DEQUE` (the default) | 10.84 | 2.82 | 1.14 |
| this code, `CHASE_LEV_DEQUE` + `SUSPEND_FIBER` | 10.84 | 2.87 | 1.32 |

Inline mode (1 thread) runs the same code for every queue and wait kind.
The "earlier code" row ran a version that is no longer in the tree.

## Fiber wait

From the tables above (`chaselev+futex+split+fiber` against `chaselev+futex+split`) and the fork-join table:

- tiny-batch and fan-out:
  level with `HELP` at every thread count; ParallelFor is within 30 % either way (10 to 19 ns per chunk, the noise of that test).
- tiny and tiny-own: level from 4 threads up.
  At 2 threads they are 22 to 27 percent slower (96 and 97 against 78 and 76 ns per job).
- fib(27):
  level up to 8 threads, 3 to 11 percent slower at 12 to 28 threads.

In these throughput tests it is rarely faster.
Frame-shaped work, where it can be, is the next section.
Not measured on Linux, Android and HarmonyOS (the hand-written switch).

## HELP against SUSPEND_FIBER (2026-11-07)

- `jobs_bench 7`: 7 workers, so 8 threads.
- Variant `chaselev` + `futex` + `split`, best of 5.
- Machine:
  Intel Core i7-14700KF (20 cores, 28 logical processors), Windows 11.
- Build: MSVC 19.40.33821 Release (`/O2`), engine preset `msvc`.
- Nothing else running.

| Wait kind | tiny ns/job | tiny-own ns/job | tiny-batch ns/job | ParallelFor ns/chunk | fan-out/in us/round | fib(27) ms |
|---|---|---|---|---|---|---|
| `HELP` | 164.7 | 169.3 | 141.4 | 14.4 | 10.89 | 2.87 |
| `SUSPEND_FIBER` | 169.6 | 166.5 | 141.5 | 15.1 | 10.15 | 2.95 |

The fib column is the total time of the benchmark's fork-join test.
Its "ns/job" figure divides that total by a different job count, so it is not repeated here.
Both runs agree with the tables above.
The fiber wait is within 5 percent of `HELP` on every test but fan-out/in, where it is 7 percent faster.
It is no clear gain.

## Reading the tables

### Inline mode

Inline mode is `JobSystem(0)`:
no worker threads, and `Submit` runs the job immediately on the calling thread, in submission order.
There is no queue, no counter traffic and no other thread.
So it is the floor for the cost of the job API itself.
It is also the easiest mode to step through in a debugger.
Where its 9.5 to 11.7 ns per job go, from the 1-thread rows:

- About 6 ns:
  building the 64-byte record and the indirect call through the job's function pointer.
  The lambda is copied into the payload.
  That is the tiny-batch row, which skips the rest.
- About 3.4 ns: the per-job part of `Submit`, which a batch pays once per batch.
  This is tiny-own minus tiny-batch.
  It includes a relaxed atomic add to the executed-jobs statistic.
  An atomic read-modify-write is a locked instruction on x86 even when relaxed.
  How much of the 3.4 ns that add makes up is not measured separately.
- About 2.2 ns: the job body's own atomic add on a shared counter.
  This is tiny minus tiny-own.

### One producer, many threads (tiny, tiny-own, tiny-batch)

Every job is created on one core and run on another.
So each job moves its record and the queue indices between cores.
That transfer, not the job, is what these rows measure.
More threads make it worse with a locked deque.
Every thief spins on the one lock that the producer also needs.
So `baseline` goes from 141 ns per job at 2 threads to 1,482 at 28.
Chase-Lev thieves never block the producer, so it stays near 200 to 235 ns from 20 threads up.
The shared ring spreads the consumers over different cells, which is why it stays flat near 70 to 81 ns.
Real engine jobs run for microseconds, so this per-job overhead is a small fraction of their time.
The fan-out / fan-in test shows that case.

### ParallelFor

With `ONE_JOB_PER_CHUNK` every one of the 65,536 chunks is a queued job and pays the one-producer cost above.
With `LAZY_BINARY_SPLITTING` a thread runs chunks in a plain loop.
It splits only when its own queue has run dry.
So a whole run makes a few hundred queue operations instead of 65,536.
What remains per chunk is the loop and the job body.
Here the body is one atomic add on a sum shared by all threads.
That costs about 4.5 ns alone and 9 to 18 ns when 2 to 28 threads contend for that one cache line.

### Fan-out / fan-in

64 jobs of about 1 us each per round, then wait: the closest test to a frame's system schedule.
At 28 threads Chase-Lev with futex wake-up takes 12 us per round, the original design 91 us.

### Recursive fork-join (fib) and the two core types

Each job submits two and waits, so almost every job is pushed and popped by one thread, and thieves only take the oldest (largest) subtrees.
The default runs fib(27) 6.4 times faster at 16 threads than in inline mode and 9.4 times faster at 28 threads.
Going from 16 to 28 threads adds 12 threads but only 1.5 times the speed.
That fits with those threads landing on efficiency cores and on the second hardware thread of busy performance cores.
Both are slower than a performance core of its own.
The benchmark does not pin threads, so the core type each thread ran on is not recorded.
Every variant scales the same way.
They differ only by a constant cost per job.

## Known limits

- `JobQueueType::SHARED_RING_BUFFER` cannot run recursive fork-join with `JobWaitType::HELP`.
  `Wait` helps by taking the oldest queued job.
  In a recursion that is a high-level node that submits and waits again.
  So the help-while-wait stack grows with the number of queued jobs instead of the recursion depth.
  fib(18) overflowed the stack with one worker.
  The tests and the benchmark skip fib for this variant, and it is not a default candidate.
- Chase-Lev deques have a single owner.
  The creating thread owns deque 0 and workers own theirs.
  Any other thread submits to one extra spin-locked queue (`JobsForeignThreadsShareTheSystem` tests it).

## Minimum items per job

`ParallelFor` over 4 million items of about 1.4 ns each.
A plain loop on one thread takes 5.95 ms.
Times are ms per pass, best of 7, on the machine above with MSVC Release, 2026-11-08.
`gN` is a minimumItemsPerJob of N items.
No benchmark in `Source/Jobs/Bench` runs this test, so the table cannot be reproduced from the tree.

| Type, threads | g16 | g64 | g256 | g1024 | g4096 | g16384 | g65536 | g262144 |
|---|---|---|---|---|---|---|---|---|
| eager chunks, 8 | 33.515 | 8.109 | 1.991 | 0.565 | 0.529 | 0.578 | 0.563 | 0.747 |
| eager chunks, 28 | 59.779 | 14.258 | 3.587 | 0.827 | 0.225 | 0.232 | 0.321 | 0.438 |
| split-halves, 8 | 0.561 | 0.592 | 0.462 | 0.491 | 0.422 | 0.645 | 0.645 | 0.797 |
| split-halves, 28 | 0.290 | 0.251 | 0.222 | 0.206 | 0.238 | 0.278 | 0.351 | 0.746 |

- One job per chunk:
  a 16-item chunk makes the loop 5.6 to 10 times slower than doing it on one thread.
  That chunk holds about 23 ns of work.
  To reach its best time the chunk has to hold about 1.5 us of work at 8 threads, which is 1,024 items.
  At 28 threads it needs about 6 us, which is 4,096 items.
- Split-halves:
  the minimumItemsPerJob hardly matters until it limits parallelism.
  At 28 threads it stays at 0.21 to 0.29 ms from 16 to 16,384 items.
  A minimumItemsPerJob of 262,144 items gives 16 chunks for 28 threads.

## Per-thread records

Each thread does 20 million relaxed `fetch_add` on its own counter.
Threads are pinned one per P-core of the machine above.
Times are ns per increment, best of 3 to 7 repeats, 2026-11-08.
[FalseSharingBench.cpp](../../Source/Jobs/Bench/FalseSharingBench.cpp) (`engine_jobs_false_sharing_bench`) runs this test.
The table below was measured before that program existed and has not been measured with it.

| Threads | 8 bytes apart (one line) | 64 bytes apart | 128 bytes apart |
|---|---|---|---|
| 2 | 10.44 | 3.75 | 3.92 |
| 4 | 26.93 | 3.61 | 6.00 |
| 8 | 66.43 | 6.65 | 7.12 |

Sharing one line costs 2.8, 7.5 and 10 times the padded cost at 2, 4 and 8 threads.
128 bytes gave no gain over 64 in this write-write test, so the job system's per-thread records use 64.

## Frame-shaped work

[JobsFrameBench.cpp](../../Source/Jobs/Bench/JobsFrameBench.cpp) (`engine_jobs_frame_bench`) ran on the same machine and compiler as above, 2026-11-08.
One process ran every cell, with `HELP` and `SUSPEND_FIBER` alternating per thread count.

- **Frame:** each frame is one main job.
  It fans out 8 long jobs of 0.5 to 2 ms and 64 short jobs of 5 to 50 us.
  Every long job spins half its time.
  Then it forks one nested long job of half its length plus 3 short jobs, and waits for them.
  This nests 2 to 4 levels deep.
  Then the job spins the rest of its time.
  Job lengths come from a fixed hash, so both wait kinds run the same frames.
  Each cell runs 1000 frames after 50 warm-up frames.
- **Wait-to-resume latency:**
  the time from the end of the last child's body to the return of `Wait` in its parent.
  Only the waits inside the long jobs count.
- **Peak stack:**
  the largest distance seen from the base of the running stack to a local of a job body.
  The stack is that of a thread or a fiber.
  The base comes from the Windows thread information block.
- **jobs/s:** jobs run per second of frame time.

| Threads | Wait | median (ms) | p99 (ms) | p99.9 (ms) | wait p99 (us) | wait worst (us) | peak stack (KB) | jobs/s |
|---|---|---|---|---|---|---|---|---|
| 2 | HELP | 10.67 | 13.57 | 14.36 | 1 | 231 | 5.2 | 12823 |
| 2 | SUSPEND_FIBER | 10.67 | 13.54 | 14.17 | 5 | 52 | 5.2 | 12837 |
| 4 | HELP | 6.05 | 8.10 | 9.31 | 1479 | 5602 | 6.3 | 22495 |
| 4 | SUSPEND_FIBER | 6.05 | 7.87 | 8.23 | 793 | 3445 | 5.2 | 22621 |
| 8 | HELP | 3.94 | 5.88 | 6.68 | 1374 | 3493 | 5.6 | 34039 |
| 8 | SUSPEND_FIBER | 3.89 | 5.33 | 5.51 | 782 | 1687 | 4.0 | 34695 |
| 12 | HELP | 3.32 | 3.77 | 3.80 | 1592 | 2522 | 5.1 | 42185 |
| 12 | SUSPEND_FIBER | 3.51 | 4.64 | 4.97 | 838 | 7687 | 3.6 | 38647 |
| 16 | HELP | 3.32 | 3.77 | 3.78 | 1638 | 2456 | 5.1 | 42158 |
| 16 | SUSPEND_FIBER | 3.51 | 4.80 | 5.13 | 847 | 1549 | 3.6 | 38850 |
| 20 | HELP | 3.32 | 3.77 | 3.79 | 1644 | 2685 | 5.1 | 42119 |
| 20 | SUSPEND_FIBER | 3.51 | 4.67 | 4.95 | 838 | 1634 | 3.6 | 38871 |
| 24 | HELP | 3.32 | 3.77 | 3.81 | 1604 | 2440 | 5.3 | 42140 |
| 24 | SUSPEND_FIBER | 3.51 | 4.75 | 5.01 | 833 | 1554 | 3.6 | 38886 |
| 28 | HELP | 3.32 | 3.76 | 3.80 | 1580 | 2434 | 5.1 | 42156 |
| 28 | SUSPEND_FIBER | 3.52 | 4.68 | 4.91 | 852 | 1550 | 3.6 | 38946 |

- Median frame time: equal up to 8 threads.
  From 12 threads up the frame is bound by its longest chain of nested long jobs, which takes 3.32 ms with `HELP`.
  `SUSPEND_FIBER` takes 3.51 ms.
- Tails: `SUSPEND_FIBER` is shorter at 4 and 8 threads.
  The 99.9th percentile is 8.23 against 9.31 ms and 5.51 against 6.68 ms.
  From 12 threads up it is longer: 4.9 to 5.1 against 3.8 ms.
- Wait-to-resume latency:
  the 99th percentile is about half with `SUSPEND_FIBER` from 4 threads up, 780 to 850 against 1,370 to 1,650 us.
  The worst case is lower at 2, 4, 8 and 16 to 28 threads.
  It is higher at 12 threads, at 7,687 us from one wait.
- Peak stack: 3.6 to 6.3 KB in every cell.
  This frame does not nest deeply in either mode.
  A waiting job first runs its own children, the newest jobs of its own deque, in both modes.
- Throughput:
  equal up to 8 threads, about 8 percent lower with `SUSPEND_FIBER` from 12 threads up.

### Latency inversion

One parent job per four threads forks four 50 us children, works 100 us and waits.
Idle threads take the children, and each child first queues an unrelated 2 ms job on its own thread's deque.
Each cell runs 200 rounds.
The table gives the wait-to-resume latency of the parents:

| Threads | Wait | wait median (us) | wait p99 (us) | wait worst (us) |
|---|---|---|---|---|
| 2 | HELP | 0 | 0 | 0 |
| 2 | SUSPEND_FIBER | 0 | 0 | 1970 |
| 4 | HELP | 0 | 0 | 1994 |
| 4 | SUSPEND_FIBER | 0 | 1982 | 1996 |
| 8 | HELP | 1946 | 1998 | 2001 |
| 8 | SUSPEND_FIBER | 1940 | 1999 | 2000 |
| 12 | HELP | 1917 | 1999 | 2000 |
| 12 | SUSPEND_FIBER | 1886 | 1998 | 2001 |
| 16 | HELP | 1887 | 1999 | 2100 |
| 16 | SUSPEND_FIBER | 1892 | 1999 | 2001 |
| 20 | HELP | 1889 | 1999 | 2148 |
| 20 | SUSPEND_FIBER | 1879 | 1998 | 2000 |
| 24 | HELP | 1828 | 2000 | 2134 |
| 24 | SUSPEND_FIBER | 1824 | 2000 | 2150 |
| 28 | HELP | 208 | 2005 | 2160 |
| 28 | SUSPEND_FIBER | 347 | 2000 | 2205 |

- From 8 threads up the 99th percentile is about 2 ms for both wait kinds.
  The median depends on the run: between 45 us and 1,946 us at 8 threads, 1.82 to 1.92 ms at 12 to 24 threads, and 0.2 to 1.8 ms at 28 threads (this table and a later run on 2026-12-21).
  The waiting thread has started one of the unrelated jobs before the children end.
- With `HELP` that job runs on top of the parent's stack.
- With `SUSPEND_FIBER` the parent's fiber is parked and resumes only on its own thread.
  That thread is busy with the unrelated job until it ends.
  A fiber wait that let another thread resume the parent would avoid this.
  This one does not.
- At 2 and 4 threads most parents find their children still in their own deque and run them themselves.
  The median is 0, because there is no unrelated job to pick up.
  At 4 threads more than 1 percent of the fiber waits still hit one: the 99th percentile is 1,982 against 0 us.
- At 28 threads the median of the table above dropped to 208 and 347 us, because idle threads outnumber the unrelated jobs; a later run (2026-12-21, same machine) measured 1,830 and 1,829 us there, so this drop was not repeated.

### The background lane against inversion

This is the same inversion case, with the unrelated 2 ms job submitted through `SubmitBackground`.
It ran on 2026-11-10 on the same machine.
The table gives the wait-to-resume latency of the parents:

| Threads | Unrelated job | wait median (us) | wait p99 (us) | wait worst (us) |
|---|---|---|---|---|
| 8 | ordinary, `HELP` | 36 | 1999 | 2000 |
| 8 | background lane, `HELP` | 0 | 32 | 34 |
| 16 | ordinary, `HELP` | 1887 | 1999 | 2074 |
| 16 | background lane, `HELP` | 1 | 55 | 218 |
| 28 | ordinary, `HELP` | 1677 | 2000 | 2136 |
| 28 | background lane, `HELP` | 10 | 49 | 88 |

A direct form of the same effect ran on 2026-11-10 with 7 workers plus the waiter.
The waiter queues one 5 us job and then 64 jobs of 500 us on its own deque, and waits for the short one.
Each cell runs 200 rounds.
Times are us from submit to return, as a range over 3 process runs.
`engine_jobs_frame_bench` does not run this test, so the table cannot be reproduced from the tree.

| Long jobs submitted through | p50 | p90 | p99 |
|---|---|---|---|
| `Submit` | 502.3 to 503.4 | 503.8 to 504.5 | 505 to 584 |
| `SubmitBackground` | 7.4 to 7.6 | 9.9 to 10.6 | 17.6 to 32.1 |

### Cost on the default path

`SubmitBackground`, the lane and `IsolationScope` add no work per job on the default path.
They add only one comparison in `SubmitJob` and `Wait` and one bit test in `RunJob`.
`jobs_bench` on the default variant with the lane built in (2026-11-10), 5 process runs, given as median and then range in brackets:

| Test | 8 threads | 28 threads |
|---|---|---|
| tiny (ns/job) | 163.7 [161.2 to 175.0] | 240.2 [221.2 to 245.5] |
| tiny-own (ns/job) | 162.7 [153.6 to 170.8] | 240.7 [220.6 to 244.1] |
| tiny-batch (ns/job) | 142.9 [134.6 to 143.4] | 223.4 [198.0 to 225.1] |
| ParallelFor (ns/chunk) | 10.2 [8.7 to 13.6] | 16.1 [12.3 to 18.1] |
| fan-out/in (us/round) | 9.46 [8.95 to 9.66] | 15.01 [14.12 to 15.80] |
| fork-join fib(27) (ms) | 2.976 [2.973 to 3.003] | 1.233 [1.224 to 1.267] |

- The frame-shaped benchmark with `HELP` took 3.88, 3.30 and 3.30 ms median per frame at 8, 16 and 28 threads, with a p99.9 of 6.42, 3.78 and 3.78 ms.
- Medians of the single-producer rows move by more than 20 percent between runs on this machine ([Modules/Jobs.md](../Modules/Jobs.md), "Wake-up cost").

### When to choose which

| Situation | Choose | Measured above |
|---|---|---|
| Throughput of many small jobs, recursive fork-join | `HELP` | fib(27) 3 to 11 percent slower with fibers at 12 to 28 threads; the rest level |
| Frame-shaped work on many threads (12 and more), median and tail | `HELP` | median 3.32 against 3.51 ms, p99.9 3.8 against 4.9 to 5.1 ms, 8 percent more jobs/s |
| Frame-shaped work on few threads (4 to 8), tail | `SUSPEND_FIBER` | p99.9 8.23 against 9.31 ms (4 threads), 5.51 against 6.68 ms (8) |
| Prompt resume of jobs that wait deep inside long jobs | `SUSPEND_FIBER` | wait p99 780 to 850 against 1,370 to 1,650 us from 4 threads up |
| A waiter whose thread may pick up unrelated long work (inversion) | neither wait kind; submit the long work with `SubmitBackground` | both wait kinds about 2 ms at 8 to 24 threads; with the lane, p99 under 60 us |
| Bounded stack depth when waits nest deeply | `SUSPEND_FIBER` | one fiber per waiting job; in this frame both stay under 7 KB |

## Reproduce

From the engine folder, after building `jobs_bench` in Release with the `msvc` preset
(`cmake --build --preset msvc-release --target jobs_bench`; the benchmark exists when `ENGINE_JOBS_ENABLE_VARIANTS` is on, which is the default in a build with tests):

```
python -I Source/Jobs/Bench/JobsSweep.py build/msvc/bin/Release/jobs_bench.exe --csv sweep.csv --markdown sweep.md
```

One cell by hand: `jobs_bench 27 chaselev futex split` (27 workers + the producer = 28 threads).

Frame-shaped work:
`engine_jobs_frame_bench [--threads 2,4,8,...] [--frames 1000] [--rounds 200]` (same build folder, built the same way) prints the frame table and the inversion table (one `HELP, background lane` row per thread count).

## Timing run 2026-12-21

Commit `c787bc53ea`, build preset `msvc-release`.
Machine: Intel Core i7-14700KF (20 cores, 28 threads), 32 GB, Windows 11 Home 10.0.26300, MSVC 19.40.33821.0 (preset msvc-release).
The new column is the median of the runs given for each benchmark; the old column is the value the page held before, or - when it held none.
Numbers are rounded to 3 decimals, to 1 decimal from 1000 up, and a whole number is shown without decimals.
Each table shows the largest sizes only; the [full table of this run](Timing_2026-12-21.md) lists every number.

### `engine_jobs_burst_bench`

Command: `build\msvc\bin\Release\engine_jobs_burst_bench.exe`; 3 run(s).

| label | old | new | unit |
|---|---:|---:|---|
| 64 jobs, gap 1000 us: p50 | - | 3.7 | us |
| 64 jobs, gap 1000 us: p90 | - | 4.8 | us |
| 64 jobs, gap 1000 us: p99 | - | 15.4 | us |
| 64 jobs, gap 1000 us: max | - | 190.8 | us |

4 of 36 numbers shown.

### `engine_jobs_frame_bench`

Command: `build\msvc\bin\Release\engine_jobs_frame_bench.exe`; 1 run(s).

| label | old | new | unit |
|---|---:|---:|---|
| threads 28 HELP: median | - | 3.31 | ms |
| threads 28 HELP: jobs/s | - | 42259 | jobs/s |
| threads 28 SUSPEND_FIBER: median | - | 3.5 | ms |
| threads 28 SUSPEND_FIBER: jobs/s | - | 38807 | jobs/s |

4 of 112 numbers shown.
