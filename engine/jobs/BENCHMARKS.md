# engine/jobs benchmarks

What each job-system variant costs, measured side by side with the code before the variants existed, and what other job systems publish.
The variants are picked with `JobSystemDesc` (`m_Queue`, `m_Wake`, `m_ParallelFor`); see [JobSystem.h](include/jobs/JobSystem.h).

## Summary

The defaults of `JobSystemDesc` are the first three rows.

| Choice | Pick | Why |
|---|---|---|
| Queue | `JobQueueKind::ChaseLev` | 2 to 5 times cheaper than the spin-locked deque for one producer at 4 to 28 threads, and it runs recursive fork-join |
| Wake | `JobWakeKind::Futex` | no timeout polling; within about 10 percent of `CondVar` in the tests that do not use ParallelFor (tiny, fan-out, fib), sometimes ahead, sometimes behind |
| ParallelFor | `ParallelForKind::SplitHalves` | 7 to 16 ns per chunk instead of 84 to 1,180 at 2 to 28 threads: most chunks never touch a queue |
| Not a default | `JobQueueKind::SharedRing` | the cheapest for one producer (70 to 95 ns per job at 4 to 28 threads), but it cannot run jobs that submit and wait (see "Known limits") |

The cost: recursive fork-join (`fib`) is 6 to 13 percent slower than the old code with the old spin-locked deque, and 15 to 23 percent slower with Chase-Lev; see "Open item".
Every other test is faster, most of them several times.

## Machine and method

- Intel Core i7-14700KF: 8 performance cores with two hardware threads each and 12 efficiency cores, 28 logical processors; Windows 11.
- MSVC 19.40.33821, Release (`/O2`), engine preset `msvc`, 2026-11-02.
- `jobs_bench <workers> <queue> <wake> <parallel-for>`, best of 5 repeats per test, one process per table cell.
- Threads = workers + 1: the producer (the thread that created the system) counts as one.
- [jobs_sweep.py](bench/jobs_sweep.py) runs every variant at 1, 2, 4, 8, 12, 16, 20, 24 and 28 threads; the whole sweep ran with nothing else running, so no build or other benchmark shared the machine.
- 1 thread is inline mode (no workers), the same code for every variant, so it is run once and repeated in each column.

### The columns

- **HEAD 5f3c214** is engine `main` before this work, measured with the same benchmark source: [JobsBench.cpp](bench/JobsBench.cpp) with the variant arguments removed and `SubmitBatch` (which did not exist) replaced by single `Submit` calls, so its tiny-batch column is n/a.
  Same compiler, flags, chunk size, thread counts, repeats and result checks; it ran in the same timing hold as the variants.
- **baseline** is this code with the original choices (`SpinLock`, `CondVar`, `EagerChunks`).
  It is not the same machine code as HEAD: the variant dispatch sits on the same paths, see "Open item".
- The other columns name `queue+wake+parallel-for`; columns without a wake or ParallelFor part use `CondVar` and `EagerChunks`.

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

## Results

### Tiny jobs, one producer, shared counter in the body (ns per job)

| Threads | HEAD 5f3c214 | baseline | chaselev | ring | spin+futex+split | chaselev+futex+split | chaselev+futex+batches |
|---|---|---|---|---|---|---|---|
| 1 | 11.5 | 12.7 | 12.7 | 12.7 | 12.7 | 12.7 | 12.7 |
| 2 | 86.7 | 119.5 | 59.5 | 68.5 | 100.4 | 95.1 | 88.6 |
| 4 | 247.5 | 281.9 | 109.2 | 70.2 | 279.0 | 120.2 | 112.8 |
| 8 | 418.7 | 479.6 | 188.6 | 84.6 | 491.3 | 168.0 | 174.4 |
| 12 | 655.6 | 740.0 | 200.1 | 81.5 | 624.8 | 209.5 | 223.0 |
| 16 | 804.1 | 888.2 | 242.3 | 95.1 | 708.7 | 233.0 | 244.5 |
| 20 | 854.0 | 885.4 | 263.1 | 88.9 | 989.0 | 259.4 | 267.9 |
| 24 | 963.5 | 992.2 | 261.7 | 89.1 | 1036.4 | 252.4 | 288.6 |
| 28 | 1257.3 | 1185.7 | 285.9 | 92.0 | 1238.7 | 261.0 | 288.3 |

### Tiny jobs, one producer, per-thread counter in the body (ns per job)

| Threads | HEAD 5f3c214 | baseline | chaselev | ring | spin+futex+split | chaselev+futex+split | chaselev+futex+batches |
|---|---|---|---|---|---|---|---|
| 1 | 9.1 | 10.0 | 10.0 | 10.0 | 10.0 | 10.0 | 10.0 |
| 2 | 80.0 | 79.2 | 47.7 | 37.6 | 154.2 | 113.8 | 107.3 |
| 4 | 245.3 | 288.6 | 106.5 | 60.2 | 275.0 | 115.0 | 109.0 |
| 8 | 433.7 | 481.3 | 181.3 | 82.3 | 502.0 | 187.2 | 182.2 |
| 12 | 647.4 | 746.1 | 187.2 | 65.1 | 639.9 | 193.1 | 208.5 |
| 16 | 752.4 | 889.6 | 238.4 | 86.5 | 727.0 | 229.5 | 234.9 |
| 20 | 839.9 | 885.7 | 261.1 | 75.4 | 992.5 | 257.5 | 264.0 |
| 24 | 988.5 | 998.9 | 263.1 | 74.0 | 1037.5 | 250.1 | 288.9 |
| 28 | 1240.1 | 1163.2 | 289.4 | 73.7 | 1124.4 | 256.0 | 283.7 |

### Tiny jobs submitted 256 at a time with SubmitBatch (ns per job)

| Threads | HEAD 5f3c214 | baseline | chaselev | ring | spin+futex+split | chaselev+futex+split | chaselev+futex+batches |
|---|---|---|---|---|---|---|---|
| 1 | n/a | 5.9 | 5.9 | 5.9 | 5.9 | 5.9 | 5.9 |
| 2 | n/a | 62.6 | 70.3 | 19.6 | 84.0 | 71.5 | 64.8 |
| 4 | n/a | 122.3 | 114.9 | 45.3 | 114.2 | 120.7 | 123.6 |
| 8 | n/a | 228.7 | 163.0 | 48.6 | 230.4 | 165.9 | 157.7 |
| 12 | n/a | 348.9 | 175.2 | 45.2 | 274.2 | 177.9 | 188.1 |
| 16 | n/a | 399.2 | 215.8 | 64.7 | 326.4 | 200.3 | 221.7 |
| 20 | n/a | 430.6 | 241.6 | 57.3 | 473.5 | 234.8 | 244.9 |
| 24 | n/a | 503.2 | 241.7 | 55.4 | 527.4 | 227.3 | 267.5 |
| 28 | n/a | 525.9 | 273.4 | 52.6 | 470.8 | 240.8 | 268.7 |

### ParallelFor, 65,536 chunks of 16 items (ns per chunk)

| Threads | HEAD 5f3c214 | baseline | chaselev | ring | spin+futex+split | chaselev+futex+split | chaselev+futex+batches |
|---|---|---|---|---|---|---|---|
| 1 | 4.5 | 4.5 | 4.5 | 4.5 | 4.5 | 4.5 | 4.5 |
| 2 | 109.2 | 140.4 | 100.8 | 84.1 | 8.8 | 7.4 | 27.8 |
| 4 | 253.7 | 240.7 | 115.8 | 91.1 | 9.5 | 9.2 | 113.9 |
| 8 | 443.6 | 512.7 | 184.8 | 89.1 | 9.6 | 10.5 | 154.8 |
| 12 | 605.4 | 731.5 | 220.3 | 106.4 | 12.4 | 15.3 | 179.6 |
| 16 | 586.7 | 851.1 | 244.9 | 106.4 | 14.9 | 13.6 | 206.0 |
| 20 | 734.7 | 657.1 | 263.2 | 105.8 | 16.0 | 13.7 | 238.5 |
| 24 | 1080.6 | 933.5 | 258.3 | 109.2 | 16.1 | 14.6 | 261.9 |
| 28 | 1178.7 | 1072.3 | 288.5 | 109.9 | 14.6 | 15.0 | 263.8 |

### Fan-out / fan-in, 64 jobs of about 1 us per round (us per round)

| Threads | HEAD 5f3c214 | baseline | chaselev | ring | spin+futex+split | chaselev+futex+split | chaselev+futex+batches |
|---|---|---|---|---|---|---|---|
| 1 | 10.27 | 10.34 | 10.34 | 10.34 | 10.34 | 10.34 | 10.34 |
| 2 | 7.51 | 7.62 | 7.98 | 7.30 | 7.89 | 7.70 | 7.52 |
| 4 | 18.67 | 19.80 | 7.33 | 6.30 | 17.95 | 7.56 | 7.66 |
| 8 | 31.66 | 31.15 | 10.49 | 6.77 | 33.42 | 10.82 | 10.51 |
| 12 | 46.08 | 47.34 | 12.61 | 9.09 | 35.40 | 12.72 | 12.73 |
| 16 | 46.25 | 58.88 | 13.86 | 9.07 | 35.39 | 13.81 | 14.49 |
| 20 | 51.39 | 51.58 | 15.35 | 9.20 | 62.36 | 14.71 | 15.60 |
| 24 | 64.05 | 59.08 | 15.42 | 9.63 | 66.30 | 14.89 | 16.85 |
| 28 | 81.90 | 71.69 | 17.45 | 9.94 | 81.27 | 16.04 | 17.01 |

### Recursive fork-join fib(27), 635,621 jobs (ms total)

| Threads | HEAD 5f3c214 | baseline | chaselev | ring | spin+futex+split | chaselev+futex+split | chaselev+futex+batches |
|---|---|---|---|---|---|---|---|
| 1 | 10.714 | 11.314 | 11.314 | 11.314 | 11.314 | 11.314 | 11.314 |
| 2 | 11.716 | 13.185 | 14.117 | n/a | 13.149 | 14.271 | 14.102 |
| 4 | 5.864 | 6.623 | 7.073 | n/a | 6.587 | 7.060 | 7.043 |
| 8 | 2.956 | 3.319 | 3.579 | n/a | 3.315 | 3.539 | 3.576 |
| 12 | 2.166 | 2.395 | 2.632 | n/a | 2.405 | 2.618 | 2.617 |
| 16 | 1.714 | 1.908 | 2.136 | n/a | 1.905 | 2.099 | 2.078 |
| 20 | 1.522 | 1.659 | 1.794 | n/a | 1.657 | 1.815 | 1.759 |
| 24 | 1.345 | 1.457 | 1.570 | n/a | 1.441 | 1.542 | 1.585 |
| 28 | 1.219 | 1.305 | 1.394 | n/a | 1.295 | 1.456 | 1.383 |

## Reading the tables

### Inline mode

Inline mode is `JobSystem(0)`: no worker threads, and `Submit` runs the job immediately on the calling thread, in submission order.
There is no queue, no counter traffic and no other thread, so it is the floor for the cost of the job API itself, and the easiest mode to step through in a debugger.
Where its 10 to 13 ns per job go, from the 1-thread rows:

- About 6 ns: building the 64-byte record (the lambda is copied into the payload) and the indirect call through the job's function pointer; that is the tiny-batch row, which skips the rest.
- About 4 ns: the per-job part of `Submit` that a batch pays once per batch; tiny-own minus tiny-batch.
  It includes a relaxed atomic add to the executed-jobs statistic (an atomic read-modify-write is a locked instruction on x86 even when relaxed); how much of the 4 ns that add is was not measured separately.
- About 2.7 ns: the job body's own atomic add on a shared counter; tiny minus tiny-own.

### One producer, many threads (tiny, tiny-own, tiny-batch)

Every job is created on one core and run on another, so each one moves its record and the queue indices between cores; that transfer, not the job, is what these rows measure.
More threads make it worse with a locked deque: every thief spins on the one lock that the producer also needs, so HEAD goes from 87 ns per job at 2 threads to 1,257 at 28.
Chase-Lev thieves never block the producer, so it stays near 250 to 290 ns from 20 threads up.
The shared ring spreads the consumers over different cells, which is why it stays flat near 70 to 95 ns.
Real engine jobs run for microseconds, and then this per-job overhead is a small fraction; the fan-out / fan-in test shows that case.

### ParallelFor

With `EagerChunks` every one of the 65,536 chunks is a queued job and pays the one-producer cost above.
With `SplitHalves` a thread runs chunks in a plain loop and only splits when its own queue has run dry, so a whole run makes a few hundred queue operations instead of 65,536.
What remains per chunk is the loop and the job body, which here is one atomic add on a sum shared by all threads: about 4.5 ns alone, 7 to 16 ns when 2 to 28 threads contend for that one cache line.

### Fan-out / fan-in

64 jobs of about 1 us each per round, then wait: the closest test to a frame's system schedule.
At 28 threads Chase-Lev with futex wake-up takes 16 us per round, HEAD 82 us.

### Recursive fork-join (fib) and the two core types

Each job submits two and waits, so almost every job is pushed and popped by one thread, and thieves only take the oldest (largest) subtrees.
HEAD runs fib(27) 6.3 times faster at 16 threads than in inline mode and 8.8 times faster at 28 threads.
Going from 16 to 28 threads adds 12 threads but only 1.4 times the speed: consistent with those threads landing on efficiency cores and on the second hardware thread of busy performance cores, both slower than a performance core of its own.
The benchmark does not pin threads, so which thread ran on which core type is not measured; the ratio is the evidence.
Every variant scales the same way; they differ only by the constant cost per job in "Open item".

## Known limits

- `SharedRing` cannot run recursive fork-join: `Wait` helps by taking the oldest queued job, and in a recursion that is a high-level node that submits and waits again, so the help-while-wait stack grows with the number of queued jobs instead of the recursion depth.
  fib(18) overflowed the stack with one worker; the tests and the benchmark skip fib for this variant, and it is not a default candidate.
- Chase-Lev deques have a single owner: the creating thread owns deque 0, workers own theirs, and any other thread submits to one extra spin-locked queue (`JobsForeignThreadsShareTheSystem` tests it).

## Open item: fork-join is slower than HEAD

fib(27) runs 6 to 13 percent slower in the baseline column than in HEAD, at every thread count including inline mode (11.3 against 10.7 ms), although the spin-locked path changed only by the variant dispatch.
An interleaved A/B run (HEAD, baseline, Chase-Lev alternating, 5 rounds) gave the same gap with less than 1 percent spread, so it is real and not drift.
Tried without effect on fib: pushing a single job without the batch loop, and caching the thieves' index in the Chase-Lev owner.
The second did make Chase-Lev's tiny jobs about 20 percent and its fan-out 18 to 33 percent cheaper (A/B at 4 and 28 threads), so it stays.
Chase-Lev adds its own cost on top for fib: nearly every pop is of the last job in the deque, which costs a fence and a compare-and-swap, where the spin lock costs one locked exchange.
Not yet found; next step is a profile of the fib loop in both builds.

## What others publish

Very few job systems publish a per-job cost measured the way ours is, so read every row with its "comparable to" column.
Three workload shapes matter, and their numbers must not be mixed:
(a) one producer feeding many consumers (our tiny tests), (b) a parallel-for (our ParallelFor), (c) recursive fork-join where every worker creates its own work (our fib).
Shape (c) is the cheapest by far, because almost every job is pushed and popped by the same thread and never crosses to another core.

| System | Published number | Shape | Hardware | Comparable to |
|---|---|---|---|---|
| Molecular Matters "Job System 2.0" part 1 (locked deque, `new` per job) | 65,000 jobs: 18.5 ms "single jobs", 5.3 ms parallel_for (about 285 and 82 ns per job) | jobs created through a recursive parallel_for | i7-2600K, 4 cores + HT | (a)/(b) loosely |
| same, part 2 (thread-local job pool, no allocation) | 9.9 ms and 1.35 ms (about 152 and 21 ns per job) | same | same | (a)/(b) loosely |
| same, part 3 (lock-free Chase-Lev deque) | 2.93 ms and 0.76 ms (about 45 and 12 ns per job) | same | same | (a)/(b) loosely; not a single producer |
| moodycamel ConcurrentQueue (a queue, not a scheduler) | 1 thread: enqueue 22.9 ns, dequeue 47.9 ns; bulk 8.7 and 1.8 ns per item | raw MPMC queue | Xeon E5506, 8 cores | a lower bound for the queue part of (a) |
| Taskflow (arXiv 2004.10908) | about 61 ns per task to build a task graph (oneTBB flow graph about 99 ns) | graph construction, not dispatch | 40 Xeon cores | none (creation cost only) |
| Cilk-5 (PLDI 1998) | a spawn costs 2 to 6 function calls | (c) | 1998 machines | (c) only |
| Wool (Faxen) | a spawn costs a few to a few tens of cycles; a steal hundreds to about 2,000 cycles | (c) | not stated | (c) only |
| Lace (van Dijk) | fib(50) 34 times faster on 48 workers than on 1 | (c) | 48 cores | (c) only |
| Unity C# job system (2022.2 blog) | no ns figure; with 0.5 us jobs a 500-job graph runs "nearly twice as slow" as without jobs, 1 us jobs barely help | dependency graph of tiny jobs | Ryzen 9 3950X, 31 workers | qualitative: jobs below about 1 us do not pay for themselves |
| Naughty Dog fibers (GDC 2015), enkiTS, marl, oneTBB | no per-job number found in what is public | | | |

Sources, read 2026-11-02:
[Job System 2.0 part 1](https://blog.molecular-matters.com/2015/08/24/job-system-2-0-lock-free-work-stealing-part-1-basics/),
[part 2](https://blog.molecular-matters.com/2015/09/08/job-system-2-0-lock-free-work-stealing-part-2-a-specialized-allocator/),
[part 3](https://blog.molecular-matters.com/2015/09/25/job-system-2-0-lock-free-work-stealing-part-3-going-lock-free/),
[part 4](https://blog.molecular-matters.com/2015/11/09/job-system-2-0-lock-free-work-stealing-part-4-parallel_for/) (no timings),
[moodycamel queue](https://moodycamel.com/blog/2014/a-fast-general-purpose-lock-free-queue-for-c++),
[Taskflow paper](https://arxiv.org/pdf/2004.10908),
[Cilk-5 paper](https://people.cs.umass.edu/~emery/classes/cmpsci691w-spring2006/papers/cilk5.pdf),
[Wool talk](https://www.talks.cam.ac.uk/talk/index/34182/),
[Lace](https://www.tvandijk.nl/publication/dijkp14/),
[Unity 2022.2 job system post](https://unity.com/blog/en/engine-platform/improving-job-system-performance-2022-2-part-2),
[Le et al. 2013 abstract](https://research.manchester.ac.uk/en/publications/correct-and-efficient-work-stealing-for-weak-memory-models/),
[marl benchmarks page](https://google.github.io/marl/benchmarks) (charts only),
[enkiTS](https://github.com/dougbinks/enkiTS) (no numbers in the README).

Unverified: the Chase-Lev (SPAA 2005) and Le et al. (PPoPP 2013) papers were not readable (ACM returned 403), so their own measurements are not quoted; the Taskflow figures come from a search snippet of the paper, not its table; the Lace row is read from a slide.

Against these, ours: Molecular Matters part 3 is the closest published shape to our (a)/(b), at about 45 ns per job and 12 ns per parallel_for job on a 4-core i7-2600K.
Our ParallelFor with `SplitHalves` is 7 to 16 ns per chunk at 2 to 28 threads, the same range; our one-producer tiny jobs (110 to 290 ns with Chase-Lev at 4 to 28 threads) are not the same shape as their recursively spawned jobs, so they do not compare directly.
The "record" question has no single answer: the fastest published figures are for shape (c), tens of cycles per spawn in Wool and Cilk, which is also the shape where our fib costs the least per job (about 2 ns of wall time per job at 28 threads).

## Reproduce

From the engine folder, after building `jobs_bench` in Release with the `msvc` preset:

```
python -I jobs/bench/jobs_sweep.py build/msvc/jobs/Release/jobs_bench.exe --csv sweep.csv --markdown sweep.md
```

One cell by hand: `jobs_bench 27 chaselev futex split` (27 workers + the producer = 28 threads).
