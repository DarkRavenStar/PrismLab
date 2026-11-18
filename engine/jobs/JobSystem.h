// engine/jobs/JobSystem.h
// JobSystem: per-thread work-stealing deques, caller-owned counters, help-while-wait, inline mode (0 workers).
// Paradigm: mixed file, labelled per type below.
//   Job, Counter, JobStats, JobSystemDesc: DOD (plain records, no behaviour; the job is one fixed 64-byte row).
//   JobSystem: OOP (it owns the worker threads and the queue memory, and enforces the counter / lifetime rules:
//   a Counter must outlive its jobs, queued jobs are dropped at destruction, thread 0 is the creating thread).
//   Submit / ParallelFor templates: Template machinery (they erase a lambda into one function pointer + payload).
// Model in short: thread 0 = the thread that created the system, workers are 1..N, every thread has one ring deque.
// The owner pushes and pops at the back (LIFO), thieves take from the front (FIFO) starting at a random victim.
// JobSystemDesc picks the variant: the deque is lock-free Chase-Lev (the default) or spin-locked, or all threads share
// one bounded ring (JobQueueKind); idle workers sleep on a futex (the default) or a condition variable (JobWakeKind);
// ParallelFor splits ranges in halves on demand (the default), or submits every chunk up front, or in batches
// (ParallelForKind). The measurements for each are in engine/jobs/BENCHMARKS.md.
// Wait() runs any job while it waits (help-while-wait), so nested parallelism cannot starve the pool.
// 0 workers = inline mode: Submit runs the job on the spot. See engine/jobs/README.md for the measurements.
// Who calls it: the application owns one (editor main) and passes it down; the render systems (RenderSystems.h), the
// material and asset systems and the graph evaluation take it through their context structs. The list is kept true by
// the item-count tests of each system; `git grep "jobs::"` shows the callers.
#pragma once

#include <atomic>
#include <new>
#include <thread>
#include <type_traits>
#include <vector>

#include <core/BasicTypes.h>

namespace jobs
{
// Why a fixed record: the queues are plain arrays of these rows, so pushing, popping and stealing are 64-byte copies
// and one job is exactly one cache line. Why not std::function + shared_ptr: that is what the prototype used, and each
// job then cost a heap allocation plus atomic refcount traffic (a few hundred ns); a function pointer and an inline
// payload cost neither.
// A job is one fixed record: 3 pointers + 40 bytes of captured state. No heap allocation per job (the prototype
// this was extracted from used std::function + shared_ptr, a few hundred ns each). A lambda that needs more than
// JOB_CAPTURED_DATA_BYTES captures a pointer to a struct the caller keeps alive (ParallelFor does that for you).
constexpr u32 JOB_SIZE_BYTES = 64;
constexpr u32 JOB_CAPTURED_DATA_BYTES = 40;
// Used by JobSystem.cpp to align each queue and each stats block, so two threads never share a cache line (false sharing).
constexpr u32 CPU_CACHE_LINE_BYTES = 64;
// Per-thread ring size (power of two). The jobs of a push that finds its ring full go to an unbounded overflow list
// that every thread takes from; nothing runs on the submitter before the whole batch is queued.
constexpr u32 DEFAULT_QUEUE_CAPACITY = 4096;

// Number of unfinished jobs in a group. The caller owns it (stack, member, pool): no shared_ptr, no allocation.
// It must outlive every job submitted with it, which Wait() guarantees. It reads zero exactly when all are done.
// DOD: one atomic integer, no ownership logic; SubmitJob adds one per job, RunJob subtracts one when the job returns.
// Inline mode never increments it, so it always reads "done" there.
// JobWaitKind::PAUSE_JOB_AND_RUN_OTHERS only: a fiber parked in Wait() adds COUNTER_HAS_SUSPENDED_WAITER_FLAG to m_PendingCount and leaves
// itself in m_SuspendedWaiter, and the job that brings the count back to that flag alone resumes it (JobSystem.cpp).
struct Counter
{
    std::atomic<i32> m_PendingCount{ 0 };
    // How many of the pending jobs are background jobs (SubmitBackground): Wait on this counter may run those.
    // Beside m_PendingCount on purpose: it fills the padding before the pointer, so the record stays 16 bytes.
    std::atomic<i32> m_BackgroundPendingCount{ 0 };
    std::atomic<void*> m_SuspendedWaiter{ nullptr };  // JobSystem.cpp's SuspendedJob record, set while the flag is in
};
static_assert(sizeof(void*) != 8 || sizeof(Counter) == 16, "a counter stays two words: many are made per frame");
// Far above any real job count, so the flag never mixes with the count of jobs.
constexpr i32 COUNTER_HAS_SUSPENDED_WAITER_FLAG = 1 << 30;

inline bool IsCounterDone(const Counter& counter)
{
    // acquire pairs with the release in job completion: everything the jobs wrote is visible after this returns true.
    return counter.m_PendingCount.load(std::memory_order_acquire) == 0;
}

// The variants below are kept side by side so they can be measured against each other on the same build
// (jobs_bench, engine/jobs/BENCHMARKS.md). Every combination gives the same results; they differ only in cost.

// Where queued jobs live.
enum class JobQueueKind : u8
{
    LOCKED_QUEUE_PER_THREAD,  // one ring deque per thread behind a test-and-set lock; thieves only try-lock (the original design)
    LOCK_FREE_WORK_STEALING_QUEUE,  // one lock-free work-stealing deque per thread (Chase-Lev 2005 in the C11 form of Le et al. 2013)
    // One bounded lock-free MPMC ring shared by all threads (Vyukov), FIFO, nothing to steal.
    // Not for recursive fork-join (jobs that submit and Wait, like fib): Wait() helps by taking the OLDEST queued job,
    // which in a recursion is a high-level node that submits and waits again, so the help-while-wait stack grows with
    // the number of queued jobs instead of the recursion depth and overflows (fib(18) does on one worker). The deque
    // kinds pop their own newest job first, which keeps that stack as deep as the recursion. Measured, not a default.
    SHARED_CIRCULAR_QUEUE,
};

// How an idle worker sleeps and is woken.
enum class JobWakeKind : u8
{
    CONDITION_VARIABLE,  // mutex + condition variable with a 2 ms timeout as a backstop (the original design)
    WAIT_ON_ADDRESS,  // std::atomic wait / notify on a wake epoch (WaitOnAddress on Windows, futex on Linux), no mutex
};

// How ParallelFor hands out its chunks.
enum class ParallelForKind : u8
{
    ONE_JOB_PER_CHUNK,  // the caller submits one job per chunk, then waits (the original design)
    SPLIT_RANGE_WHEN_IDLE,  // lazy binary splitting: a range gives away its upper half whenever its thread's queue is empty
    ONE_JOB_PER_CHUNK_SUBMITTED_IN_GROUPS,  // one job per chunk like EagerChunks, submitted 64 at a time through SubmitBatch
};

// What Wait() does while the counter is not done.
enum class JobWaitKind : u8
{
    // Run other queued jobs on the same stack (the original design). Cheap, but a wait inside a job nests the next
    // job on top of it, so the stack grows with the nesting of waits.
    HELP,
    // A wait inside a job parks that job's fiber and the thread continues on another fiber from a per-thread pool;
    // the parked fiber resumes, on the same thread, once its counter is done. Stacks stay as deep as one job.
    // Windows fibers, or a hand-written switch on x86-64 / AArch64 Linux, Android and HarmonyOS (Fiber.h); without a
    // backend (JOBS_HAS_FIBERS 0), and on threads that are neither the creator nor a worker, it falls back to HELP. Measured in BENCHMARKS.md ("Fiber wait"), not a default.
    PAUSE_JOB_AND_RUN_OTHERS,
};

// JobWaitKind::PAUSE_JOB_AND_RUN_OTHERS: stack of each pooled fiber (reserved address space; pages are committed on use).
constexpr u32 DEFAULT_FIBER_STACK_SIZE = 256 * 1024;
// JobWaitKind::PAUSE_JOB_AND_RUN_OTHERS: fibers a thread may create; when all are parked a wait falls back to helping.
constexpr u32 DEFAULT_FIBERS_PER_THREAD = 128;

// SubmitBlocking: threads that run long blocking jobs (a compiler child process, file IO) outside the work-stealing
// pool, so they never hold a worker while short jobs wait. Two by default: enough to overlap one blocking job with
// another without making the machine oversubscribed when both block on CPU-heavy children.
constexpr u32 DEFAULT_BLOCKING_THREAD_COUNT = 2;
// SubmitBlocking: jobs queued for the blocking threads; a submit that finds the queue full runs the job on the caller.
constexpr u32 DEFAULT_BLOCKING_QUEUE_CAPACITY = 256;

// SubmitBackground: the share of the workers that may run background jobs at once, as reference engine caps its low-priority
// tasks (ratio 0.75), so frame-critical jobs always find a thread.
constexpr u32 DEFAULT_BACKGROUND_WORKER_PERCENT = 75;
// SubmitBackground: jobs queued for the background lane; a submit that finds the lane full runs the job on the caller.
constexpr u32 DEFAULT_BACKGROUND_QUEUE_CAPACITY = 1024;

// Called once on each worker thread, on that thread, before it takes its first job (priority, core placement, trace names).
// `userData` is JobSystemDesc::m_WorkerStartUserData; `workerIndex` is 1..N (thread 0 is the creating thread).
// engine/platform provides platform::ApplyJobWorkerRoleCallback for this slot.
using WorkerStartCallback = void (*)(void* userData, u32 workerIndex);

// Construction parameters, usually a designated initialiser: JobSystem({ .m_WorkerThreads = 8 }).
struct JobSystemDesc
{
    u32 m_WorkerThreadCount = 0;  // 0 = inline mode
    u32 m_QueueCapacity =
        DEFAULT_QUEUE_CAPACITY;  // rounded up to a power of two (RoundUpToPowerOfTwo in JobSystem.cpp)
    // Seeds the victim choice of thieves. Different seeds give different steal orders; results must not change.
    u32 m_RandomSeedForTakingJobs = 1;
    // Defaults: the fastest correct combination in BENCHMARKS.md (1.7 to 6.5 times cheaper single-producer jobs, 9 to
    // 18 ns per ParallelFor chunk instead of 106 to 1,633, 7 times faster fan-out / fan-in at 28 threads), and recursive
    // fork-join 5 percent faster than the spin-locked deque of engine main 5f3c214 (BENCHMARKS.md, "Recursive
    // fork-join against 5f3c214"). JobWaitKind::PAUSE_JOB_AND_RUN_OTHERS is opt-in: it never measured faster than HELP.
    JobQueueKind m_QueueKind = JobQueueKind::LOCK_FREE_WORK_STEALING_QUEUE;
    JobWakeKind m_WakeKind = JobWakeKind::WAIT_ON_ADDRESS;
    ParallelForKind m_ParallelForKind = ParallelForKind::SPLIT_RANGE_WHEN_IDLE;
    JobWaitKind m_WaitKind = JobWaitKind::HELP;
    u32 m_FiberStackSize = DEFAULT_FIBER_STACK_SIZE;  // JobWaitKind::PAUSE_JOB_AND_RUN_OTHERS only
    u32 m_FibersPerThread = DEFAULT_FIBERS_PER_THREAD;  // JobWaitKind::PAUSE_JOB_AND_RUN_OTHERS only
    // SubmitBlocking's own threads; 0 = SubmitBlocking runs the job on the calling thread. Inline mode starts none.
    u32 m_BlockingThreadCount = DEFAULT_BLOCKING_THREAD_COUNT;
    u32 m_BlockingQueueCapacity = DEFAULT_BLOCKING_QUEUE_CAPACITY;
    // SubmitBackground: workers that may run background jobs at once. 0 = DEFAULT_BACKGROUND_WORKER_PERCENT of the
    // workers, at least 1, and at most all but one (one worker on a one-worker system).
    u32 m_BackgroundWorkerLimit = 0;
    u32 m_BackgroundQueueCapacity = DEFAULT_BACKGROUND_QUEUE_CAPACITY;  // 0 = SubmitBackground runs the job on the caller
    // Every job run while engine/profile captures records a zone named after the job (Submit's `name`).
    bool m_ShouldRecordJobZones = true;
    WorkerStartCallback m_WorkerStartCallback = nullptr;  // null = workers start without a hook
    void* m_WorkerStartUserData = nullptr;
};

// Fixed 64-byte record. `Run` receives the payload; the lambda type is erased into that one function pointer.
// Written by Submit(), copied into a queue slot by SubmitJob, read back by TryPop and executed by RunJob.
struct Job
{
    void (*m_RunFunction)(void* payload) = nullptr;
    const char* m_Name = nullptr;  // string literal (profiler zone name)
    Counter* m_Counter = nullptr;  // while queued, its low bit says "submitted inside an OwnJobsOnlyScope" (JobSystem.cpp)
    alignas(8) unsigned char m_CapturedData[JOB_CAPTURED_DATA_BYTES];
};
static_assert(sizeof(Job) == JOB_SIZE_BYTES, "a job is exactly one cache line");

// Cumulative statistics, summed over all threads by Stats(). Each thread bumps its own padded counters with relaxed
// atomics, so collecting them costs the hot path one uncontended increment.
struct JobStats
{
    u64 m_ExecutedCount = 0;
    u64 m_JobsTakenFromOtherThreadsCount = 0;
    u64 m_FailedTakeAttemptCount = 0;  // a thief found a victim's queue busy (contention signal)
    // Jobs whose push found the ring full and went to the overflow list instead (the name is older than that list:
    // such jobs used to run on the submitter).
    u64 m_RanInPlaceBecauseQueueFullCount = 0;
    // Every ParallelFor call (also in inline mode, also with count 0) adds one call and `count` items. A test runs a system
    // on a table of known size and requires the item delta to equal the row count: true for any scheduling, false when
    // the system loops on its own instead of using the job system.
    u64 m_ParallelForCallCount = 0;
    u64 m_ParallelForItemCount = 0;
    u64 m_BlockingExecutedCount = 0;  // SubmitBlocking jobs run by the blocking threads (also in m_ExecutedCount)
    u64 m_BackgroundExecutedCount = 0;  // SubmitBackground jobs (also in m_ExecutedCount)
};

// What a thread remembers about the isolated region it is in: which system, the bottom of its own deque when the region
// began (jobs at or above it were submitted inside the region), and whether it has a deque of its own to queue on.
// DOD: a plain record, held in a thread_local of JobSystem.cpp and saved and restored by OwnJobsOnlyScope.
struct OwnJobsOnlyRegion
{
    u64 m_SystemId = 0;  // 0 = not in a region
    i64 m_QueueBottomAtEntry = 0;
    bool m_CanQueueJobs = false;
};

// OOP on purpose: the class owns the worker std::threads, the aligned queue array and the sleep mutex / condition
// variable, joins and frees them in the destructor, and keeps the invariants (counter incremented before the job is
// visible, a full ring queues the rest in the overflow list, one in-flight wake-up). It is not copyable. The data it
// works on stays in plain records (Job, Queue).
class JobSystem
{
public:
    // The constructing thread is thread index 0 ("main"); workers are 1..N.
    explicit JobSystem(const JobSystemDesc& desc);
    explicit JobSystem(u32 workerThreadCount);
    // Joins the workers, then the blocking threads. Queued jobs are dropped: Wait() on your counters first. Dropped
    // blocking jobs still count their counters down. A SubmitBlocking that runs during destruction asserts and runs
    // the job on the caller.
    ~JobSystem();
    JobSystem(const JobSystem&) = delete;
    JobSystem& operator=(const JobSystem&) = delete;

    // Called by user code and by ParallelFor. Template machinery: the lambda is copied into the 40-byte payload and
    // the static_asserts below reject anything that would not survive a memcpy between queues.
    // Queues fn(); `counter` (may be null) counts it until it returns. fn must be trivially copyable and fit the
    // payload: capture references, pointers and small values. Inline mode runs it right here, in submission order.
    // The record is written once, in place: going through MakeJob's return value made MSVC build it in one stack
    // temporary and copy it into a second, reading back fields it had just stored (BENCHMARKS.md, "Recursive
    // fork-join against 5f3c214").
    template <typename Function>
    void Submit(const char* name, Counter* counter, Function function)
    {
        Job job;
        FillJob(job, name, counter, function);
        SubmitJob(job);
    }

    // For work that blocks for a long time (waits on a child process, a file, the network): runs fn() on one of the
    // m_BlockingThreadCount blocking threads, never on a worker, so short jobs keep every worker. FIFO. `counter`
    // works as for Submit: Wait(counter) and IsCounterDone see blocking and normal jobs alike. Prefer polling the
    // counter, or submitting the follow-up work from the blocking job, over Wait inside a job: with JobWaitKind::HELP
    // such a Wait spins and yields until the blocking job ends. Inline mode, or 0 blocking threads, runs it here.
    template <typename Function>
    void SubmitBlocking(const char* name, Counter* counter, Function function)
    {
        Job job;
        FillJob(job, name, counter, function);
        SubmitBlockingJob(job);
    }

    // For long work that computes (a shader compile, a mesh build, an upload preparation): a job that takes a long
    // time on a worker and that a frame must not wait behind. It goes in a FIFO lane apart from the deques:
    //   - Wait does not run it, except a Wait on a counter that has background jobs pending. So a waiter returns as soon
    //     as its own jobs are done instead of being held by a long job it picked up.
    //   - Workers take it only when no ordinary job is left, and at most m_BackgroundWorkerLimit of them at once, so
    //     ordinary jobs always find a worker.
    // `counter` works as for Submit. Work that sleeps instead of computing (a file, a child process) goes through
    // SubmitBlocking. Inline mode, a lane of capacity 0, a full lane or a call inside an OwnJobsOnlyScope run it here.
    template <typename Function>
    void SubmitBackground(const char* name, Counter* counter, Function function)
    {
        Job job;
        FillJob(job, name, counter, function);
        SubmitBackgroundJob(job);
    }

    // Builds the record Submit would queue, without queueing it: fill an array of these and pass it to SubmitBatch.
    template <typename Function>
    static Job MakeJob(const char* name, Counter* counter, Function function)
    {
        Job job;
        FillJob(job, name, counter, function);
        return job;
    }

    // Writes the record for `function` into `job` (Submit and MakeJob). Template machinery: the lambda type is erased
    // into one function pointer, and the static_asserts reject state that would not survive a memcpy between queues.
    template <typename Function>
    static void FillJob(Job& job, const char* name, Counter* counter, const Function& function)
    {
        static_assert(
            sizeof(Function) <= JOB_CAPTURED_DATA_BYTES,
            "job captures too much: capture a pointer to a struct instead"
        );
        static_assert(alignof(Function) <= alignof(void*), "job state is over-aligned");
        static_assert(std::is_trivially_copyable_v<Function>, "job state is moved with memcpy between queues");
        job.m_Name = name;
        job.m_Counter = counter;
        job.m_RunFunction = [](void* payload)
        {
            (*static_cast<Function*>(payload))();
        };
        ::new (static_cast<void*>(job.m_CapturedData)) Function(function);
    }

    // Queues `count` jobs at once: one counter update per run of equal counters, one publish of the queue (one lock or
    // one release store) and at most one wake-up, instead of one of each per job. The records are copied, so the
    // array may be reused as soon as this returns. Inline mode runs them here, in order.
    void SubmitBatch(const Job* batch, u32 count);

    // Called by the submitter of a group (and by ParallelFor itself). It never sleeps: see JobSystem::Wait in JobSystem.cpp.
    // Runs jobs (any jobs, not only those of `counter`, but no background job unless `counter` has one) until the
    // counter reaches zero. Helping instead of sleeping is what makes nested parallelism safe: a job may ParallelFor
    // and wait without starving the pool.
    // Inside an OwnJobsOnlyScope it runs only jobs of that region; holding a lock across a Wait needs one (see OwnJobsOnlyScope).
    void Wait(Counter& counter);

    // Returns true when a job was run. Typical caller: a loop that waits for something else and wants to stay useful.
    // Runs one queued job on the calling thread, if there is one. For a scheduling loop that waits on something else.
    // Inside an OwnJobsOnlyScope only a job of that region counts.
    bool RunOneQueuedJob();

    // The chunk body stays on the caller's stack and is only referenced (void* ctx + a function pointer, see
    // ParallelForRaw), never copied into a job, so a lambda of any size works.
    // Splits [0, count) into ceil(count / minimumItemsPerJob) chunks and runs fn(begin, end, chunkIndex) once per chunk, possibly
    // on different threads; returns when all chunks are done. One chunk or inline mode runs them here, in order.
    // Choosing `minimumItemsPerJob`: from time, not from an item count. A chunk of about 1 us of work is enough with the default
    // SPLIT_RANGE_WHEN_IDLE, where a smaller minimumItemsPerJob costs little; one job per chunk (ONE_JOB_PER_CHUNK) needs about 5 to 10 us per job
    // to reach its best time, measured in BENCHMARKS.md ("Minimum items per job"). profile::SummarizeZones shows the real durations.
    template <typename Function>
    void ParallelFor(const char* name, u32 count, u32 minimumItemsPerJob, Function&& fn)
    {
        ParallelForErased
        (
            name,
            count,
            minimumItemsPerJob,
            [](void* context, u32 begin, u32 end, u32 chunk)
            {
                (*static_cast<std::remove_reference_t<Function>*>(context))(begin, end, chunk);
            },
            const_cast<void*>(static_cast<const void*>(&fn))
        );
    }

    u32 WorkerCount() const
    {
        return static_cast<u32>(m_WorkerThreads.size());
    }
    u32 ThreadCount() const
    {
        return WorkerCount() + 1;
    }
    bool IsInlineMode() const
    {
        return m_WorkerThreads.empty();
    }

    // 0 for the main thread and for any thread that is not a worker of this system, 1..N for workers.
    // Implemented with a thread_local slot that remembers which system set it, so two systems never mix up threads.
    // Not a scratch-arena index: blocking and foreign threads share 0 with the main thread. Use CurrentScratchSlot.
    u32 CurrentThreadIndex() const;

    // The calling thread's index into a core::ScratchArenas table: 0 for the creating thread, 1..N for the workers,
    // N + 1 .. N + B for the blocking threads. Any other thread gets core::NO_SCRATCH_SLOT, and a core::ScratchScope
    // opened with it falls back to the persistent heap. No two threads of a system share a slot, so their scratch
    // arenas never mix (CurrentThreadIndex gives 0 to every thread that is not a worker).
    u32 CurrentScratchSlot() const;
    // Slots a core::ScratchArenas table for this system needs: ThreadCount() plus the blocking threads.
    u32 ScratchSlotCount() const;

    JobStats Stats() const;  // summed over threads; counters are cumulative

private:
    // Queue (ring deque + spin lock), ThreadStats (padded counters) and SleepState (mutex + condition variable) are
    // defined in JobSystem.cpp so this header stays free of <mutex> and <condition_variable>.
    struct Queue;
    struct ThreadStats;
    struct SharedCircularQueue;
    struct RangeJob;
    struct PausableJobThread;
    struct SuspendedJob;
    struct BlockingJobQueue;
    struct BackgroundJobQueue;
    struct OverflowLane;
    friend class OwnJobsOnlyScope;
    using ChunkFunction = void (*)(void* ctx, u32 begin, u32 end, u32 chunk);

    // Inline mode: run now. Otherwise: count, push on the caller's own queue (ring full: the overflow list), wake a
    // sleeper.
    void SubmitJob(const Job& job);
    // SubmitBlocking: count, queue for the blocking threads (full, inline mode or none: run now), wake one.
    void SubmitBlockingJob(const Job& job);
    // SubmitBackground: count, queue in the lane (see SubmitBackground for when it runs here instead), wake one.
    void SubmitBackgroundJob(const Job& job);
    // The oldest background job, if any.
    bool TryPopBackgroundJob(Job& job);
    // A worker with nothing else to run takes one, within the worker limit; false when none was run.
    bool TryRunBackgroundJob();
    void RunBackgroundJob(Job& job);
    // The loop of one blocking thread: take the oldest blocking job, run it, until the system is destroyed.
    // `scratchSlot` is what CurrentScratchSlot returns on this thread.
    void BlockingThreadMain(u32 scratchSlot);
    // A full ring: queues the jobs that did not fit in the overflow list (any thread takes them, see TryPopJob).
    void PushOverflowJobs(u32 ownQueueIndex, const Job* batch, u32 count);
    // The oldest job of the overflow list, if any.
    bool TryPopOverflowJob(Job& job);
    // The destructor's second half: stops the blocking threads after the workers have joined.
    void StopBlockingLane();
    // Calls the job's function, inside a profile zone named after the job while engine/profile captures.
    void CallJobFunction(Job& job) const;
    // The end of every job: one less pending in its counter (release), resuming a parked fiber waiter if this was
    // the last job (see COUNTER_HAS_SUSPENDED_WAITER_FLAG).
    static void CompleteJobCounter(Counter* counter);
    // OwnJobsOnlyScope: makes this thread enter a region of this system and returns the region it was in before.
    OwnJobsOnlyRegion EnterIsolation();
    // OwnJobsOnlyScope: Submit inside a region (the job is tagged, or runs here when this thread has no deque of its own).
    void SubmitIsolatedJob(const Job& job);
    // OwnJobsOnlyScope: the newest job this thread submitted inside its current region; never another thread's.
    bool TryPopIsolatedJob(u32 self, Job& job);
    // RunJob for a job submitted inside a region: runs it in a region, so its own waits stay isolated too.
    void RunIsolatedJob(u32 self, Job& job);
    // Pushes up to `count` jobs on queue `self` in one publish; returns how many fit (the caller queues the rest in the
    // overflow list).
    u32 PushJobs(u32 ownQueueIndex, const Job* batch, u32 count);
    // Wakes a sleeper if one exists (after the fence that pairs with the sleeping side, see JobSystem.cpp).
    void WakeAfterPush();
    void ParallelForErased(const char* name, u32 count, u32 minimumItemsPerJob, ChunkFunction fn, void* ctx);
    // ParallelForKind::SplitHalves: runs chunks [first, last) of `task`, giving away upper halves while idle threads
    // could take them.
    void RunRange(const RangeJob* task, u32 first, u32 last);
    // The queue the calling thread pushes to: its worker index, 0 for the creating thread, and in ChaseLev mode the
    // extra locked queue m_QueueCount for any other thread (a Chase-Lev deque allows only one owner).
    u32 OwnQueueIndex() const;
    // Approximate, unlocked: is queue `index` empty? (index m_QueueCount is the foreign-thread queue in ChaseLev
    // mode)
    bool IsQueueEmpty(u32 index) const;
    // True when queue `index` uses the spin-locked ring code (every queue in SpinLock mode, else the foreign queue).
    bool IsLockedQueue(u32 index) const
    {
        return m_QueueKind == JobQueueKind::LOCKED_QUEUE_PER_THREAD || index == m_QueueCount;
    }
    // Own queue from the back first (LIFO), then the overflow list, then one job from the front of another thread's
    // queue (FIFO steal).
    bool TryPopJob(u32 self, Job& job);
    bool TryPopOwnJob(u32 self, Job& job);
    bool TryRunOneJob(u32 self);
    // Runs the job, then decrements its counter with release semantics (what the job wrote becomes visible to Wait).
    void RunJob(u32 self, Job& job);
    // The worker loop: run, poll, then sleep on the condition variable (see the sleeper scheme in JobSystem.cpp).
    void WorkerMain(u32 threadIndex);
    // Lock-free approximate check of every queue size; idle workers use it to decide whether to sleep.
    bool HasQueuedJobs() const;
    // Notifies one sleeper unless a notification is already in flight (m_WakePending).
    void WakeOneSleeper();
    // The idle part of the worker loop: poll the queues, then sleep unless `canSleep` is false. Returns true when the
    // worker slept (the caller then passes the wake-up on).
    bool WaitForWork(bool canSleep);
    // After a sleep: wake the next sleeper if work is still queued (the chained wake-up, see WakeOneSleeper).
    void WakeAnotherSleepingWorker();
    void CreateFiberThreads();
    void DestroyFiberThreads();
    // JobWaitKind::PAUSE_JOB_AND_RUN_OTHERS. The calling thread's fiber state: the creator's or a worker's, null for other
    // threads.
    PausableJobThread* CurrentFiberThread() const;
    // Runs own-deque jobs, then parks; false when the caller must help instead (see JobSystem.cpp).
    bool WaitBySuspending(PausableJobThread& fiberThread, Counter& counter);
    // Parks the running fiber until `counter` is done; false when no fiber was free (the caller helps instead).
    bool WaitOnFiber(PausableJobThread& fiberThread, Counter& counter);
    // The scheduler loop every pooled fiber and every worker's own fiber runs (JobSystem.cpp, "Fiber wait").
    void RunFiberLoop(PausableJobThread& fiberThread);
    // Switches this thread to `to`, then finishes what the fiber that switched back to us left to do.
    void SwitchThreadToFiber(PausableJobThread& fiberThread, SuspendedJob* to);
    void FinishFiberSwitch(PausableJobThread& fiberThread);
    // Resumes the oldest ready parked fiber of this thread, releasing the running one to the pool; false if none.
    bool ResumeReadyFiber(PausableJobThread& fiberThread);
    // A fiber from the pool, created on demand up to m_FibersPerThread; null when all exist and none is free.
    SuspendedJob* AcquireFiber(PausableJobThread& fiberThread);
    static void FiberMain(void* fiberThread);
    // Called by RunJob when its decrement left only COUNTER_HAS_SUSPENDED_WAITER_FLAG: pushes the waiter on its owner's ready
    // stack.
    static void ResumeParkedWaiter(Counter& counter);

    std::vector<std::thread> m_WorkerThreads;
    // m_Queues and m_Stats hold m_QueueCount + 1 entries each: the main thread, every worker, and one extra queue that
    // only ChaseLev mode uses (for threads that are neither the creator nor a worker).
    Queue* m_Queues = nullptr;  // [0] = main, [i] = worker i; allocated aligned, see JobSystem.cpp
    ThreadStats* m_ThreadStats = nullptr;
    SharedCircularQueue* m_SharedRing = nullptr;  // SharedCircularQueue mode only
    u32 m_QueueCount = 0;  // main thread + workers
    u32 m_ScannedQueueCount = 0;  // queues a thief or an idle check scans: m_QueueCount, + 1 in ChaseLev mode
    u32 m_RandomSeedForTakingJobs = 1;
    JobQueueKind m_QueueKind = JobQueueKind::LOCKED_QUEUE_PER_THREAD;
    JobWakeKind m_WakeKind = JobWakeKind::CONDITION_VARIABLE;
    ParallelForKind m_ParallelForKind = ParallelForKind::ONE_JOB_PER_CHUNK;
    JobWaitKind m_WaitKind = JobWaitKind::HELP;
    u32 m_FiberStackSize = DEFAULT_FIBER_STACK_SIZE;
    u32 m_FibersPerThread = DEFAULT_FIBERS_PER_THREAD;
    PausableJobThread* m_FiberThreads = nullptr;  // PAUSE_JOB_AND_RUN_OTHERS with workers only: one per queue (creator + workers)
    u64 m_SystemId = 0;  // unique per JobSystem ever made: the thread-local slot names its system by this
    std::thread::id m_CreatorThreadId;  // owns Chase-Lev deque 0
    std::atomic<bool> m_ShouldQuit{ false };  // set by the destructor; workers leave their loop when they see it
    std::atomic<u32> m_SleeperCount{ 0 };  // workers asleep or about to sleep; Submit reads it
    std::atomic<bool> m_IsWakePending{ false };  // a sleeper was notified and has not started looking for work yet
    std::atomic<u32> m_WakeCounter{ 0 };  // JobWakeKind::Futex: bumped by every wake; sleepers wait for it to change
    struct SleepState;
    SleepState* m_SleepState = nullptr;
    BlockingJobQueue* m_BlockingLane = nullptr;  // null in inline mode and with 0 blocking threads
    std::vector<std::thread> m_BlockingThreads;
    BackgroundJobQueue* m_BackgroundLane = nullptr;  // null in inline mode and with a capacity of 0
    OverflowLane* m_OverflowLane = nullptr;  // null in inline mode (which has no rings)
    bool m_ShouldRecordJobZones = true;
};

// A scope in which this thread's Wait runs only jobs submitted inside the scope. For a job that holds a lock and then
// waits: without it, Wait may pick up an unrelated job that wants the same lock, on the same thread, and deadlock.
//
//     std::lock_guard<std::mutex> lock(cache.m_Mutex);
//     if (!cache.m_IsValid)
//     {
//         jobs::OwnJobsOnlyScope isolate(system);
//         system.ParallelFor("BuildCache", count, minimumItemsPerJob, build);  // threads that take a chunk are isolated too
//         cache.m_IsValid = true;
//     }
//
// RAII because the region must end on every path out of the scope. Regions nest; the inner one is stricter.
// Rule: inside a region, wait only for jobs submitted inside it. A job submitted before the region stays queued and
// another thread has to take it, so waiting for it can stall when no other thread is free.
// Not covered: SubmitBlocking jobs (they run on their own threads and may help with anything if they Wait).
// One region per thread at a time across JobSystems: a region of another system on the same thread replaces this one
// until it ends.
class OwnJobsOnlyScope
{
public:
    explicit OwnJobsOnlyScope(JobSystem& system);
    ~OwnJobsOnlyScope();
    OwnJobsOnlyScope(const OwnJobsOnlyScope&) = delete;
    OwnJobsOnlyScope& operator=(const OwnJobsOnlyScope&) = delete;

private:
    OwnJobsOnlyRegion m_PreviousRegion;
};
}  // namespace jobs
