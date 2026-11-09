# engine/jobs benchmarks

What each job-system variant costs on one machine, and the defaults that follow from it.
The variants are picked with `JobSystemDesc` (`m_QueueKind`, `m_WakeKind`, `m_ParallelForKind`, `m_WaitKind`); see [JobSystem.h](include/jobs/JobSystem.h).

## Summary

The defaults of `JobSystemDesc` are the first three rows.

| Choice | Pick | Why |
|---|---|---|
| Queue | `JobQueueKind::ChaseLev` | 1.7 to 6.5 times cheaper than the spin-locked deque for one producer at 4 to 28 threads (tiny), and it runs recursive fork-join |
| Wake | `JobWakeKind::Futex` | no timeout polling; against `CondVar` (tables `chaselev` and `chaselev+futex+split`) ahead in fan-out from 16 threads up (10 to 12 against 12 to 14 us) and mixed in tiny jobs (14 percent faster at 4 threads, 33 percent slower at 8) |
| ParallelFor | `ParallelForKind::SplitHalves` | 9 to 18 ns per chunk instead of 106 to 1,633 at 2 to 28 threads: most chunks never touch a queue |
| Not a default | `JobQueueKind::SharedRing` | the cheapest for one producer (69 to 81 ns per job at 4 to 28 threads), but it cannot run jobs that submit and wait (see "Known limits") |
| Wait (default) | `JobWaitKind::HELP` | help-while-wait: as fast or faster in every throughput test, and in frame-shaped work from 12 threads up ("Fiber wait", "Frame-shaped work") |
| Not a default | `JobWaitKind::SUSPEND_FIBER` | shorter frame tails at 4 and 8 threads and about half the 99th-percentile wait-to-resume latency inside long jobs; see "When to choose which" |

At 4 to 28 threads the defaults beat the original design (`baseline`) in every test, most of them several times; at 2 threads tiny-own is slower (76 against 63 ns) and tiny-batch level.
Recursive fork-join (`fib`) also beats engine main 5f3c214, the code before the variants: 1.14 against 1.21 ms at 28 threads ("Recursive fork-join against 5f3c214").

## Machine and method

- Intel Core i7-14700KF: 8 performance cores with two hardware threads each and 12 efficiency cores, 28 logical processors; Windows 11.
- MSVC 19.40.33821, Release (`/O2`), engine preset `msvc`, 2026-11-06.
- `jobs_bench <workers> <queue> <wake> <parallel-for>`, best of 5 repeats per test, one process per table cell.
- Threads = workers + 1: the producer (the thread that created the system) counts as one.
- [jobs_sweep.py](bench/jobs_sweep.py) runs every variant at 1, 2, 4, 8, 12, 16, 20, 24 and 28 threads; the whole sweep ran with nothing else running, so no build or other benchmark shared the machine.
- 1 thread is inline mode (no workers), the same code for every variant, so it is run once and repeated in each column.

### The tables

- One table per variant, named `queue+wake+parallel-for[+wait]` with the arguments `jobs_bench` takes; `baseline` is the original design (`SpinLock`, `CondVar`, `EagerChunks`).
- Variants without a wake or ParallelFor part use `CondVar` and `EagerChunks`; without a wait part, `HELP`.

### How the results are checked

A fast wrong answer must not look like a fast right one, so every repeat checks its results and a mismatch prints `WRONG RESULT`, which stops the sweep:

- tiny: the jobs add 1 each to a shared sum, which must equal the job count (2^20).
- ParallelFor: every chunk adds `end - begin` to the same sum, which must then equal 2 x 2^20: a chunk that is lost or run twice changes it.
- tiny-own and tiny-batch: the per-thread counters must add up to 2 x 2^20.
- fib(27) must return 196,418.

The tests check more strictly, in every variant at 1 and 8 workers ([JobsTests.cpp](tests/JobsTests.cpp), `JobsEveryVariantGivesTheSameResults`): every ParallelFor index is hit exactly once and every chunk has the bounds `[chunk x grain, min(count, (chunk + 1) x grain))`.

## The variants

| Name in code | What it is |
|---|---|
| `JobQueueKind::SpinLock` | One ring deque per thread behind a test-and-set lock; thieves only try-lock; the original design. |
| `JobQueueKind::ChaseLev` | One lock-free work-stealing deque per thread (Chase and Lev 2005, in the C11 form of Le et al. 2013): the owner pushes with a release store and pops with one fence; only popping the last job and stealing cost a compare-and-swap. |
| `JobQueueKind::SharedRing` | One bounded lock-free ring for all threads (Vyukov's MPMC queue, a sequence number per cell): FIFO, nothing to steal. |
| `JobWakeKind::CondVar` | Idle workers sleep on a condition variable with a short timeout (the original). |
| `JobWakeKind::Futex` | Idle workers sleep in `std::atomic::wait` on a wake counter; one wake per push, chained: the woken worker wakes the next if work is left. |
| `ParallelForKind::EagerChunks` | `ParallelFor` submits one job per chunk up front (the original). |
| `ParallelForKind::EagerBatches` | The same jobs, submitted 64 at a time through `SubmitBatch`: one counter add, one publish and one wake per batch. |
| `ParallelForKind::SplitHalves` | The caller runs the range itself and, whenever its own queue is empty, submits the upper half of what is left as one job (lazy binary splitting); thieves split what they take the same way. |

Records stay fixed 64-byte rows in every variant: no allocation per job.
`SubmitBatch(jobs, count)` is new public API in every variant; `MakeJob` builds the rows for it.

The wait kinds (`JobSystemDesc::m_WaitKind`):

| Name in code | What it is |
|---|---|
| `JobWaitKind::HELP` | `Wait` runs other queued jobs on the same stack until its counter is done (the original). |
| `JobWaitKind::SUSPEND_FIBER` | A wait inside a job runs the jobs on top of its own deque, then parks its fiber; the thread continues on a pooled fiber, and the parked one resumes on the same thread once the counter is done ([README.md](README.md), "Fiber wait"). |

## Results

[jobs_sweep.py](bench/jobs_sweep.py), one process per cell, best of 5 repeats.
One cell is an outlier: `spin+futex+split` fib at 28 threads (2.79 ms) was one slow process; the interleaved runs in "Recursive fork-join against 5f3c214" put the spin-locked deque at 1.21 ms there.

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

## Recursive fork-join against 5f3c214

fib(27) alone, the same source built against each version and run interleaved (7 rounds, 9 to 21 runs per process), best time in ms:

| Build | 1 thread | 8 threads | 28 threads |
|---|---|---|---|
| engine main 5f3c214 (spin-locked deque, help) | 10.75 | 2.94 | 1.21 |
| this code, `SpinLock` | 10.84 | 2.98 | 1.22 |
| this code, `ChaseLev` (the default) | 10.84 | 2.82 | 1.14 |
| this code, `ChaseLev` + `SUSPEND_FIBER` | 10.84 | 2.87 | 1.32 |

Inline mode (1 thread) runs the same code for every queue and wait kind.

## Fiber wait

From the tables above (`chaselev+futex+split+fiber` against `chaselev+futex+split`) and the fork-join table:

- tiny-batch, ParallelFor and fan-out: level with `HELP` at every thread count.
- tiny and tiny-own: level from 4 threads up; 22 to 27 percent slower at 2 threads (96 and 97 against 78 and 76 ns per job).
- fib(27): level up to 8 threads, 3 to 16 percent slower at 12 to 28 threads.

In these throughput tests it is never faster; frame-shaped work, where it can be, is the next section.
Linux, Android and HarmonyOS (the hand-written switch) were not measured.

## Run on the merged branch

`jobs_bench 7` (7 workers, so 8 threads), `chaselev` + `futex` + `split`, best of 5, Intel Core i7-14700KF (20 cores, 28 logical processors), Windows 11, MSVC 19.40.33821 Release (`/O2`), engine preset `msvc`, 2026-11-07, nothing else running (timing lock held).
The code is the job system with the fork-join rework, the blocking lane, the job zones and the worker start callback.

| Wait kind | tiny ns/job | tiny-own ns/job | tiny-batch ns/job | ParallelFor ns/chunk | fan-out/in us/round | fib(27) ms |
|---|---|---|---|---|---|---|
| `HELP` | 164.7 | 169.3 | 141.4 | 14.4 | 10.89 | 2.87 |
| `SUSPEND_FIBER` | 169.6 | 166.5 | 141.5 | 15.1 | 10.15 | 2.95 |

The fib column is the total time of the benchmark's fork-join test (its "ns/job" figure is the total divided by a different job count and is not repeated here).
Both runs agree with the tables above: the fiber wait is within 4 percent of `HELP` on every test but fan-out/in (7 percent faster here), so it is no clear gain.

## Reading the tables

### Inline mode

Inline mode is `JobSystem(0)`: no worker threads, and `Submit` runs the job immediately on the calling thread, in submission order.
There is no queue, no counter traffic and no other thread, so it is the floor for the cost of the job API itself, and the easiest mode to step through in a debugger.
Where its 9.5 to 11.7 ns per job go, from the 1-thread rows:

- About 6 ns: building the 64-byte record (the lambda is copied into the payload) and the indirect call through the job's function pointer; that is the tiny-batch row, which skips the rest.
- About 3.4 ns: the per-job part of `Submit` that a batch pays once per batch; tiny-own minus tiny-batch.
  It includes a relaxed atomic add to the executed-jobs statistic (an atomic read-modify-write is a locked instruction on x86 even when relaxed); how much of the 3.4 ns that add is was not measured separately.
- About 2.2 ns: the job body's own atomic add on a shared counter; tiny minus tiny-own.

### One producer, many threads (tiny, tiny-own, tiny-batch)

Every job is created on one core and run on another, so each one moves its record and the queue indices between cores; that transfer, not the job, is what these rows measure.
More threads make it worse with a locked deque: every thief spins on the one lock that the producer also needs, so `baseline` goes from 141 ns per job at 2 threads to 1,482 at 28.
Chase-Lev thieves never block the producer, so it stays near 200 to 235 ns from 20 threads up.
The shared ring spreads the consumers over different cells, which is why it stays flat near 70 to 81 ns.
Real engine jobs run for microseconds, and then this per-job overhead is a small fraction; the fan-out / fan-in test shows that case.

### ParallelFor

With `EagerChunks` every one of the 65,536 chunks is a queued job and pays the one-producer cost above.
With `SplitHalves` a thread runs chunks in a plain loop and only splits when its own queue has run dry, so a whole run makes a few hundred queue operations instead of 65,536.
What remains per chunk is the loop and the job body, which here is one atomic add on a sum shared by all threads: about 4.5 ns alone, 9 to 18 ns when 2 to 28 threads contend for that one cache line.

### Fan-out / fan-in

64 jobs of about 1 us each per round, then wait: the closest test to a frame's system schedule.
At 28 threads Chase-Lev with futex wake-up takes 12 us per round, the original design 91 us.

### Recursive fork-join (fib) and the two core types

Each job submits two and waits, so almost every job is pushed and popped by one thread, and thieves only take the oldest (largest) subtrees.
The default runs fib(27) 6.4 times faster at 16 threads than in inline mode and 9.4 times faster at 28 threads.
Going from 16 to 28 threads adds 12 threads but only 1.4 times the speed: consistent with those threads landing on efficiency cores and on the second hardware thread of busy performance cores, both slower than a performance core of its own.
The benchmark does not pin threads, so which thread ran on which core type is not measured; the ratio is the evidence.
Every variant scales the same way; they differ only by a constant cost per job.

## Known limits

- `SharedRing` cannot run recursive fork-join with `JobWaitKind::HELP`: `Wait` helps by taking the oldest queued job, and in a recursion that is a high-level node that submits and waits again, so the help-while-wait stack grows with the number of queued jobs instead of the recursion depth.
  fib(18) overflowed the stack with one worker; the tests and the benchmark skip fib for this variant, and it is not a default candidate.
- Chase-Lev deques have a single owner: the creating thread owns deque 0, workers own theirs, and any other thread submits to one extra spin-locked queue (`JobsForeignThreadsShareTheSystem` tests it).

## Grain

`ParallelFor` over 4 million items of about 1.4 ns each (a plain loop on one thread: 5.95 ms); ms per pass, best of 7; the machine above, MSVC Release, 2026-11-08. `gN` is a grain of N items.

| Kind, threads | g16 | g64 | g256 | g1024 | g4096 | g16384 | g65536 | g262144 |
|---|---|---|---|---|---|---|---|---|
| eager chunks, 8 | 33.515 | 8.109 | 1.991 | 0.565 | 0.529 | 0.578 | 0.563 | 0.747 |
| eager chunks, 28 | 59.779 | 14.258 | 3.587 | 0.827 | 0.225 | 0.232 | 0.321 | 0.438 |
| split-halves, 8 | 0.561 | 0.592 | 0.462 | 0.491 | 0.422 | 0.645 | 0.645 | 0.797 |
| split-halves, 28 | 0.290 | 0.251 | 0.222 | 0.206 | 0.238 | 0.278 | 0.351 | 0.746 |

- One job per chunk: a 16-item chunk (about 23 ns of work) makes the loop 5.6 to 10 times slower than doing it on one thread; the chunk has to reach about 1.5 us (1,024 items) at 8 threads and about 6 us (4,096) at 28 to reach its best time.
- Split-halves: the grain hardly matters (0.21 to 0.29 ms at 28 threads from 16 to 16,384 items) until it limits parallelism (262,144 items is 16 chunks for 28 threads).

## Per-thread records

Each thread does 20 million relaxed `fetch_add` on its own counter; threads pinned one per P-core of the machine above; ns per increment, best of 3 to 7 repeats, 2026-11-08.

| Threads | 8 bytes apart (one line) | 64 bytes apart | 128 bytes apart |
|---|---|---|---|
| 2 | 10.44 | 3.75 | 3.92 |
| 4 | 26.93 | 3.61 | 6.00 |
| 8 | 66.43 | 6.65 | 7.12 |

Sharing one line costs 2.8, 7.5 and 10 times the padded cost at 2, 4 and 8 threads.
128 bytes gave no gain over 64 in this write-write test, so the job system's per-thread records use 64.

## Frame-shaped work

[JobsFrameBench.cpp](bench/JobsFrameBench.cpp) (`jobs_frame_bench`), the same machine, compiler and timing lock as above, 2026-11-08; one process ran every cell, `HELP` and `SUSPEND_FIBER` alternating per thread count.

- **Frame:** each frame is one main job that fans out 8 long jobs (0.5 to 2 ms) and 64 short jobs (5 to 50 us). Every long job spins half its time, then forks one nested long job (half its length) and 3 short jobs and waits for them, 2 to 4 levels deep, then spins the rest. Job lengths come from a fixed hash, so both wait kinds run the same frames: 1000 frames per cell after 50 warm-up frames.
- **Wait-to-resume latency:** from the end of the last child's body to the return of `Wait` in its parent, for the waits inside the long jobs.
- **Peak stack:** the largest distance seen from the base of the running stack (thread or fiber) to a local of a job body; Windows thread information block.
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

- Median frame time: equal up to 8 threads; from 12 threads up the frame is bound by its longest chain of nested long jobs (3.32 ms with `HELP`), and `SUSPEND_FIBER` takes 3.51 ms.
- Tails: `SUSPEND_FIBER` is shorter at 4 and 8 threads (99.9th percentile 8.23 against 9.31 ms and 5.51 against 6.68 ms) and longer from 12 threads up (4.9 to 5.1 against 3.8 ms).
- Wait-to-resume latency: the 99th percentile is about half with `SUSPEND_FIBER` from 4 threads up (780 to 850 against 1,370 to 1,650 us); the worst case is lower at 2, 4, 8 and 16 to 28 threads and higher at 12 (7,687 us, one wait).
- Peak stack: 3.6 to 6.3 KB in every cell; this frame does not nest deeply in either mode, because a waiting job first runs its own children (the newest jobs of its own deque) in both modes.
- Throughput: equal up to 8 threads, about 8 percent lower with `SUSPEND_FIBER` from 12 threads up.

### Latency inversion

One parent job per four threads forks four 50 us children, works 100 us and waits; idle threads take the children, and each child first queues an unrelated 2 ms job on its own thread's deque. 200 rounds per cell; the wait-to-resume latency of the parents:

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

- From 8 threads up, both wait kinds return from `Wait` about 2 ms after the children ended (median 1.82 to 1.95 ms up to 24 threads, 99th percentile 2.0 ms): the waiting thread has started one of the unrelated jobs before the children end.
- With `HELP` that job runs on top of the parent's stack; with `SUSPEND_FIBER` the parent's fiber is parked and resumes only on its own thread, which is busy with the unrelated job until it ends. A fiber wait that let another thread resume the parent would avoid it; this one does not.
- At 2 and 4 threads most parents find their children still in their own deque and run them themselves (median 0), so there is no unrelated job to pick up; at 4 threads more than 1 percent of the fiber waits still hit one (99th percentile 1,982 against 0 us). At 28 threads the median drops (208 and 347 us) because idle threads outnumber the unrelated jobs.

### The background lane against inversion

The same inversion case with the unrelated 2 ms job submitted through `SubmitBackground`, 2026-11-10, same machine and lock; the wait-to-resume latency of the parents:

| Threads | Unrelated job | wait median (us) | wait p99 (us) | wait worst (us) |
|---|---|---|---|---|
| 8 | ordinary, `HELP` | 36 | 1999 | 2000 |
| 8 | background lane, `HELP` | 0 | 32 | 34 |
| 16 | ordinary, `HELP` | 1887 | 1999 | 2074 |
| 16 | background lane, `HELP` | 1 | 55 | 218 |
| 28 | ordinary, `HELP` | 1677 | 2000 | 2136 |
| 28 | background lane, `HELP` | 10 | 49 | 88 |

A direct form of the same effect, 2026-11-10, 7 workers plus the waiter: the waiter queues one 5 us job and then 64 jobs of 500 us on its own deque and waits for the short one; 200 rounds, us from submit to return, range over 3 process runs.

| Long jobs submitted through | p50 | p90 | p99 |
|---|---|---|---|
| `Submit` (before and after this lane, unchanged) | 502.3 to 503.4 | 503.8 to 504.5 | 505 to 584 |
| `SubmitBackground` | 7.4 to 7.6 | 9.9 to 10.6 | 17.6 to 32.1 |

### Cost on the default path

`SubmitBackground`, the lane and `Isolate` add no work per job on the default path but one comparison in `SubmitJob` and `Wait` and one bit test in `RunJob`. `jobs_bench` before (a46ead4) and after on the default variant, process runs alternating, 5 runs per column, 2026-11-10; median, then range in brackets.

| Test | 8 threads before | 8 threads after | 28 threads before | 28 threads after |
|---|---|---|---|---|
| tiny (ns/job) | 167.8 [158.4 to 172.3] | 163.7 [161.2 to 175.0] | 226.3 [222.7 to 239.6] | 240.2 [221.2 to 245.5] |
| tiny-own (ns/job) | 166.3 [157.4 to 170.1] | 162.7 [153.6 to 170.8] | 226.7 [221.6 to 240.1] | 240.7 [220.6 to 244.1] |
| tiny-batch (ns/job) | 139.4 [136.8 to 147.7] | 142.9 [134.6 to 143.4] | 204.5 [199.9 to 220.7] | 223.4 [198.0 to 225.1] |
| ParallelFor (ns/chunk) | 13.8 [12.7 to 14.8] | 10.2 [8.7 to 13.6] | 16.9 [15.6 to 19.3] | 16.1 [12.3 to 18.1] |
| fan-out/in (us/round) | 10.01 [9.49 to 10.09] | 9.46 [8.95 to 9.66] | 14.83 [14.08 to 15.24] | 15.01 [14.12 to 15.80] |
| fork-join fib(27) (ms) | 2.972 [2.940 to 2.977] | 2.976 [2.973 to 3.003] | 1.228 [1.212 to 1.235] | 1.233 [1.224 to 1.267] |

- The ranges of each pair overlap in every row. The 28-thread single-producer rows moved 6 to 9 percent in their medians between these runs, inside a range of about 10 percent per column; the same rows move by more than 20 percent between runs on this machine ([README](README.md), "Wake-up cost").
- The frame-shaped benchmark is level too: 8, 16 and 28 threads with `HELP` took 3.89, 3.30 and 3.30 ms median per frame before and 3.88, 3.30 and 3.30 ms after, with the p99.9 at 6.42, 3.78 and 3.78 ms before and after.

### When to choose which

| Situation | Choose | Measured above |
|---|---|---|
| Throughput of many small jobs, recursive fork-join | `HELP` | fib(27) 3 to 16 percent slower with fibers at 12 to 28 threads; the rest level |
| Frame-shaped work on many threads (12 and more), median and tail | `HELP` | median 3.32 against 3.51 ms, p99.9 3.8 against 4.9 to 5.1 ms, 8 percent more jobs/s |
| Frame-shaped work on few threads (4 to 8), tail | `SUSPEND_FIBER` | p99.9 8.23 against 9.31 ms (4 threads), 5.51 against 6.68 ms (8) |
| Prompt resume of jobs that wait deep inside long jobs | `SUSPEND_FIBER` | wait p99 780 to 850 against 1,370 to 1,650 us from 4 threads up |
| A waiter whose thread may pick up unrelated long work (inversion) | neither wait kind; submit the long work with `SubmitBackground` | both wait kinds about 2 ms at 8 to 24 threads; with the lane, p99 under 60 us |
| Bounded stack depth when waits nest deeply | `SUSPEND_FIBER` | one fiber per waiting job; in this frame both stay under 7 KB |

## Reproduce

From the engine folder, after building `jobs_bench` in Release with the `msvc` preset:

```
python -I jobs/bench/jobs_sweep.py build/msvc/jobs/Release/jobs_bench.exe --csv sweep.csv --markdown sweep.md
```

One cell by hand: `jobs_bench 27 chaselev futex split` (27 workers + the producer = 28 threads).

Frame-shaped work: `jobs_frame_bench [--threads 2,4,8,...] [--frames 1000] [--rounds 200]` prints both tables.
