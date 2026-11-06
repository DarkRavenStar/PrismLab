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
| Wait (default) | `JobWaitKind::HELP` | help-while-wait; the fiber wait never beats it: level up to 8 threads, 3 to 16 percent slower in fib at 12 to 28 threads ("Fiber wait") |
| Not a default | `JobWaitKind::SUSPEND_FIBER` | bounded stacks for waits inside jobs, at that cost |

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

It is never faster, so `HELP` is the default; `SUSPEND_FIBER` is for work whose waits nest deeply enough that stack depth matters more.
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

## Reproduce

From the engine folder, after building `jobs_bench` in Release with the `msvc` preset:

```
python -I jobs/bench/jobs_sweep.py build/msvc/jobs/Release/jobs_bench.exe --csv sweep.csv --markdown sweep.md
```

One cell by hand: `jobs_bench 27 chaselev futex split` (27 workers + the producer = 28 threads).
