# The job system

One `jobs::JobSystem` runs all parallel work in the application.
No module starts a thread of its own for its work; the application creates the system once and passes it down (the exceptions are the crash handler's dump thread, `Source/Platform/CrashHandler.cpp`, and the threads of the Tracy client while the profiler is started).
This guide shows how a job moves from a submit call to a finished counter.

## The problem

Culling thousands of instances, propagating transforms down a hierarchy, decoding images, compiling shaders: all of it should use every core.
Naive solutions have known costs:

- `std::async` or a thread per task:
  expensive to start, and the machine ends up with more threads than cores.
- A shared queue with one lock: every thread fights over the same lock.
- `std::function` per job:
  a heap allocation and reference counting each time (this cost is not measured in this repository).
- A job that waits for its children and sleeps:
  with a few threads, every thread can end up asleep waiting, and nothing runs.

## The idea

- **A job is one 64-byte record**:
  a function pointer, a name for the profiler, a pointer to a counter and 40 bytes of captured state.
  One job is one cache line, and queueing it is a copy.
- **Every thread owns a deque.**
  The owner pushes and pops at the back (the job it just made is hot in its cache).
  Idle threads steal from the *front* of a random victim (the oldest job is usually the biggest).
- **A `Counter` counts a group.**
  The caller owns it (a local variable is fine).
  It reads zero exactly when every job of the group is done.
- **`Wait` helps instead of sleeping.**
  While the counter is not zero, the waiting thread runs any available job (a background job only when the counter has one pending).
  That is why a job may call `ParallelFor` inside a job and wait: the pool cannot starve itself.
- **Zero workers is inline mode**:
  `Submit` runs the job on the spot, in submission order, on one thread.
  This is how to step through parallel code in a debugger.

```mermaid
sequenceDiagram
    participant Main as Thread 0 (owner)
    participant D0 as Deque of thread 0
    participant D1 as Deque of worker 1
    participant W1 as Worker 1 (idle)
    Main->>D0: Submit job A, B, C (push at the back)
    Note over D0: counter = 3
    W1->>D0: steal from the front: job A (the oldest)
    W1->>W1: run A, counter = 2
    Main->>D0: Wait(counter): pop from the back: job C
    Main->>Main: run C, counter = 1
    Main->>D0: pop B, run it, counter = 0
    Main-->>Main: Wait returns, everything the jobs wrote is visible
```

## A small example

```cpp
jobs::JobSystem system(8);                       // 8 workers plus the calling thread; 0 = inline mode
std::vector<f32> output(100000);
jobs::ParallelFor(system, "square", 100000, 1024,       // name, item count, minimum items per job
    [&](u32 begin, u32 end, u32 chunk)
    {
        for (u32 i = begin; i < end; ++i) { output[i] = static_cast<f32>(i) * i; }
    });                                          // returns when every chunk is done
```

`ParallelFor` keeps the lambda on the caller's stack and splits the range in halves on demand, so a lambda of any size works.
A `Submit` lambda is copied into the 40-byte payload, so it must be small and trivially copyable: capture a pointer to a context struct for more.

## The real code

### The records

- [`Job`](../../Source/Jobs/JobSystem.h#L292): the 64-byte row, with a `static_assert` on its size.
  The comment above [`JOB_SIZE_BYTES`](../../Source/Jobs/JobSystem.h#L48) says why it is a fixed record.
- [`Counter`](../../Source/Jobs/JobSystem.h#L71):
  a pending count, a background count and a waiter pointer, 16 bytes.
- [`JobSystemDesc`](../../Source/Jobs/JobSystem.h#L247):
  the variants (queue type, wake type, `ParallelFor` splitting, wait type, blocking lane) with the measured reason for each default in [Benchmarks/Jobs.md](../Benchmarks/Jobs.md).

### The calls

- [`JobSystem`](../../Source/Jobs/JobSystem.h#L362) is the record (public fields, free functions); [`Submit`](../../Source/Jobs/JobSystem.h#L498) erases a lambda into a `Job`.
- [`SubmitBlocking`](../../Source/Jobs/JobSystem.h#L511) runs long blocking work (a shader compiler child process, a file read) on its own two threads, so it never occupies a worker.
  The shader service uses it: [ShaderService.cpp](../../Source/Material/ShaderService.cpp#L1499).
- [`Wait`](../../Source/Jobs/JobSystem.h#L555) is declared here; its body is [`jobs::Wait`](../../Source/Jobs/JobSystem.cpp#L2189).
- [`ParallelFor`](../../Source/Jobs/JobSystem.h#L593) wraps [`ParallelForErased`](../../Source/Jobs/JobSystem.cpp#L3259).
- [`IsolationScope`](../../Source/Jobs/JobSystem.h#L686) lets a thread that holds a lock wait without running unrelated jobs, which could try to take the same lock.

### The queues

The default queue is a lock-free Chase-Lev deque ([`ChaseLevPush`](../../Source/Jobs/JobSystem.cpp#L472), [`ChaseLevPop`](../../Source/Jobs/JobSystem.cpp#L503), [`ChaseLevSteal`](../../Source/Jobs/JobSystem.cpp#L555)).
The owner's push is a slot write and one release store; a thief claims a job with a compare-and-swap on the front index.
A spin-locked ring and a single shared ring are the other variants, kept so the benchmarks can compare them.
[`TryPopJob`](../../Source/Jobs/JobSystem.cpp#L2046) is the order a thread tries things: its own deque, then the shared overflow list, then a steal from a random victim.
A full ring puts the jobs that did not fit in an overflow list instead of running them on the submitter.
[`WorkerMain`](../../Source/Jobs/JobSystem.cpp#L2435) is the loop of a worker; [`RunJob`](../../Source/Jobs/JobSystem.cpp#L1604) runs one and counts the counter down.

### A real use

[`UpdateTransforms`](../../Source/Scene/Scene.cpp#L1175) flushes the scene structure when needed; [`FlushStructure`](../../Source/Scene/Scene.cpp#L896) sorts rows by depth so each level of the hierarchy is one contiguous range.
Each level is one `ParallelFor`; a level with too few rows runs inline, because starting jobs costs more than the work.
The levels run one after another because a child needs its parent's matrix first.

### Rules the code enforces

- **No raw threads outside `Source/Jobs/`.**
  A lint step in `Tools/CheckSource.py --rule integration` (rule file under [Tools/IntegrationRules](../../Tools/IntegrationRules)) fails the check when `Source/` uses `std::thread`, `std::async`, `CreateThread` or `pthread_create`.
- **Pass it down.**
  The system is created by the application and handed to modules in context structs, never found through a global.
- **A counter must outlive its jobs**, which `Wait` guarantees; queued jobs are dropped when the system is destroyed, so wait first.

## Try it

- Read the tests in [JobsTests.cpp](../../Source/Jobs/Tests/JobsTests.cpp#L113): each one pins one rule (`JobsInlineModeRunsInSubmissionOrder`, `JobsNestedParallelForDoesNotDeadlock`, `JobsFullRingLosesNoJob`).
- Run a test with 0 workers and step through a `ParallelFor`; run it with 8 and see the same result.
- Read the recursive `Fibonacci` at the top of the tests:
  each job submits two children and waits for them inside a job, the case where help-while-wait matters.

## Without the VS Code extension

The extension only makes the links in this guide and the `// Guide:` comments in the code clickable.
Everything works without it.

- On GitHub, a link ending in `#L211` opens the file at that line.
- In VS Code, open the file with `Ctrl+P` and the path from the link, then jump with `Ctrl+G` and the line number.
- From a terminal, run `code -g Source/Jobs/JobSystem.h:212` from the repository root.
- A header line `// Guide: Docs/Learn/03-JobSystem.md` is a plain path: copy it into `Ctrl+P`.
- `python -I Tools/CheckRepository.py --rule links` checks the targets and line numbers of the links in the guides, and that a link on a code name still finds it.

## Where next

[The frame graph and the render backends](04-FrameGraphAndBackends.md) use jobs to prepare the passes of a frame in parallel.
