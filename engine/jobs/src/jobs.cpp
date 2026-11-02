// engine/jobs/src/jobs.cpp
// Work-stealing JobSystem: spin-locked ring deques, random-victim stealing, help-while-wait, inline mode.
// Paradigm: mixed file, labelled per part.
//   JobSystem member functions: OOP (the class owns the threads and queues and enforces the counter rules, see jobs.h).
//   Queue, ThreadStats, QueueLock, ThreadSlot: DOD (plain records; a Queue is a ring array plus head / tail indices).
//   The anonymous-namespace helpers: plain free functions and constants.
// The scheme, end to end:
//   Submit (SubmitJob): inline mode runs the job now. Otherwise the counter is incremented first, then the job is
//     pushed on the BACK of the calling thread's own ring. A full ring runs the job inline (bounded memory).
//   Pop (TryPop): the owner takes from the back of its ring (LIFO), then tries to steal ONE job from the FRONT of
//     another ring (FIFO), starting at a random victim and only try-locking, so a busy victim is skipped.
//   Wait: runs any job it can pop (help-while-wait), spins a little, then yields; it never sleeps.
//   Workers (WorkerMain): run jobs, poll the queue sizes for a while, then sleep on a condition variable with a short
//     timeout. SubmitJob wakes a sleeper only if one exists, and at most one notification is in flight (m_WakePending).
// That is the original design (JobQueueKind::SpinLock, JobWakeKind::CondVar, ParallelForKind::EagerChunks). The
// default is now ChaseLev + Futex + SplitHalves (measured in BENCHMARKS.md); every variant is picked per JobSystem
// through JobSystemDesc:
//   ChaseLev: the same per-thread deque, lock-free. The owner's push is a slot write and one release store; its pop
//     takes one seq_cst fence and a CAS only for the last job; a thief takes one fence and one CAS on `top`.
//   SharedRing: no per-thread deques; every thread pushes to and pops from one bounded Vyukov MPMC ring (FIFO).
//   Futex: sleepers wait on m_WakeEpoch with std::atomic::wait instead of a condition variable.
//   SplitHalves: ParallelFor runs its range on the caller and gives away the upper half whenever the caller's queue
//     is empty (a thief took the last half), so a few jobs carry all chunks instead of one job per chunk.
//   EagerBatches: ParallelFor submits its per-chunk jobs through SubmitBatch, 64 at a time.
// Where the numbers are: engine/jobs/README.md ("Measurements", "Wake-up cost") and engine/jobs/BENCHMARKS.md.
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <mutex>

#include <core/assert.h>
#include <jobs/jobs.h>
#include <profile/profile.h>

#if defined(_MSC_VER) && (defined(_M_X64) || defined(_M_IX86))
#include <intrin.h>
#define JOBS_CPU_PAUSE() _mm_pause()  // tells the CPU this is a spin loop (saves power, frees the hyper-thread sibling)
#elif defined(__x86_64__) || defined(__i386__)
#define JOBS_CPU_PAUSE() __builtin_ia32_pause()
#elif defined(__aarch64__) || defined(__arm__)
#define JOBS_CPU_PAUSE() __asm__ __volatile__("yield")
#else
#define JOBS_CPU_PAUSE() ((void)0)
#endif

namespace jobs
{
namespace
{
// How many pause instructions a waiting thread burns before it starts yielding its time slice. Never sleeps: the
// jobs it waits for are running on other threads and may finish any microsecond.
constexpr u32 WAIT_SPINS_BEFORE_YIELD = 64;
// An idle worker polls the queues this many times (cheap wake-up for bursts) before it sleeps.
constexpr u32 WORKER_IDLE_POLLS = 256;
// The sleep timeout bounds the cost of a missed notification (see SubmitJob); it is not the normal wake-up path.
constexpr u32 WORKER_SLEEP_TIMEOUT_MS = 2;
// ParallelForKind::EagerBatches: chunk jobs built on the stack per SubmitBatch call (64 records = 4 KB of stack).
constexpr u32 PARALLEL_FOR_BATCH = 64;
// JobQueueKind::SharedRing: the one ring holds this many per-thread capacities (see the constructor).
constexpr u32 SHARED_RING_QUEUES = 4;

// Thread 0 is whoever created the system (and any foreign thread); workers are 1..N. Both thread_locals below are
// thread-wide, not per system, which is why ThreadSlot remembers which system set it.
// Which queue belongs to the current thread. Only workers of *this* system own a queue; every other thread (main, or
// a worker of a different JobSystem) reports index 0 and shares the main queue. That is safe because every queue
// operation is locked; it only costs some contention.
struct ThreadSlot
{
    const void* m_System = nullptr;
    u32 m_Index = 0;
};
thread_local ThreadSlot t_Slot;
// Victim-choice state, per thread (not per system): a thread that is not a worker keeps one too, seeded on first use.
thread_local u32 t_Rng = 0;

// Small, fast pseudo-random generator for the victim choice. Quality does not matter, only that threads differ.
u32 XorShift32(u32& state)
{
    u32 x = state;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    state = x;
    return x;
}

// The ring index is `counter & mask`, so the capacity must be a power of two (minimum 2).
u32 RoundUpPow2(u32 value)
{
    u32 pow = 2;
    while (pow < value)
    {
        pow <<= 1;
    }
    return pow;
}
}  // namespace

// The queue lock. Why a lock at all: a Chase-Lev deque is lock-free but needs atomic slots for 64-byte records
// (a thief may read a slot the owner is overwriting; the CAS only validates it afterwards), which is the kind of
// subtlety that hides bugs. The critical section here is one 64-byte copy and two index updates, so a test-and-set
// spin lock is cheap, and thieves only try-lock (never block). JOBS_MUTEX_QUEUES swaps in std::mutex so the two can
// be measured against each other (see jobs/README.md, "Measurements").
struct QueueLock
{
#if defined(JOBS_MUTEX_QUEUES)
    std::mutex m_Mutex;
    void Lock()
    {
        m_Mutex.lock();
    }
    bool TryLock()
    {
        return m_Mutex.try_lock();
    }
    void Unlock()
    {
        m_Mutex.unlock();
    }
#else
    std::atomic<u32> m_Flag{ 0 };
    void Lock()
    {
        while (m_Flag.exchange(1, std::memory_order_acquire) != 0)
        {
            while (m_Flag.load(std::memory_order_relaxed) != 0)
            {
                JOBS_CPU_PAUSE();
            }
        }
    }
    bool TryLock()
    {
        return m_Flag.load(std::memory_order_relaxed) == 0 && m_Flag.exchange(1, std::memory_order_acquire) == 0;
    }
    void Unlock()
    {
        m_Flag.store(0, std::memory_order_release);
    }
#endif
};

// One deque per thread. The owner pushes and pops at the BACK (LIFO: the job it just created is probably still hot in
// cache); thieves take from the FRONT (FIFO: the oldest job is usually the biggest, e.g. a system that will fan out).
// alignas keeps two queues off one cache line, otherwise a thief spinning on one lock slows another thread's push.
#if defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable : 4324)  // "structure was padded due to alignment specifier": the padding is the point
#endif
namespace
{
// One Chase-Lev slot: the 64-byte job as eight atomic words. A thief reads a slot BEFORE its CAS on `top` decides
// whether the job is its own, so the owner may be rewriting that slot at the same moment (the ring wrapped). With
// plain memory that read is a data race (undefined behaviour); with relaxed atomic words it is defined, the torn copy
// is simply thrown away when the CAS fails. On x86-64 a relaxed 8-byte load or store is a plain mov, so this costs
// nothing over a memcpy except that the compiler cannot use vector moves.
constexpr u32 JOB_WORDS = JOB_RECORD_BYTES / sizeof(u64);
struct alignas(CACHE_LINE_BYTES) JobSlot
{
    std::atomic<u64> m_Words[JOB_WORDS];
};

void StoreSlot(JobSlot& slot, const Job& job)
{
    u64 words[JOB_WORDS];
    std::memcpy(words, &job, sizeof(words));
    for (u32 i = 0; i < JOB_WORDS; ++i)
    {
        slot.m_Words[i].store(words[i], std::memory_order_relaxed);
    }
}

void LoadSlot(const JobSlot& slot, Job& job)
{
    u64 words[JOB_WORDS];
    for (u32 i = 0; i < JOB_WORDS; ++i)
    {
        words[i] = slot.m_Words[i].load(std::memory_order_relaxed);
    }
    std::memcpy(&job, words, sizeof(words));
}

// What a Chase-Lev steal attempt found.
enum class StealResult : u8
{
    Empty,
    Lost,  // another thief (or the owner popping the last job) won the CAS: a contention signal, like a busy lock
    Stolen,
};

}  // namespace

// Ring invariant: m_Tail - m_Head is the number of queued jobs (u32 wrap-around is harmless, only the difference and
// the masked index are used); the ring is full when that difference exceeds m_Mask.
// m_Head, m_Tail and the ring slots are touched only while holding m_Lock.
// m_Mask, m_Ring and m_Slots are set once in the constructor.
// The first cache line is the spin-locked ring (JobQueueKind::SpinLock, and the foreign-thread queue of ChaseLev mode);
// the Chase-Lev indices follow on lines of their own: thieves CAS m_Top while the owner writes m_Bottom on every push,
// and sharing one line would make every push pay for the thieves' traffic.
struct alignas(CACHE_LINE_BYTES) JobSystem::Queue
{
    QueueLock m_Lock;
    std::atomic<u32> m_Size{ 0 };  // approximate count, read without the lock by idle workers deciding whether to sleep
    u32 m_Head = 0;  // grows on steal; slot = index & m_Mask
    u32 m_Tail = 0;  // grows on push
    u32 m_Mask = 0;
    Job* m_Ring = nullptr;

    // Chase-Lev deque: jobs live at indices [m_Top, m_Bottom); signed so that the owner's tentative m_Bottom - 1 may
    // drop below m_Top while it races a thief for the last job.
    alignas(CACHE_LINE_BYTES) std::atomic<i64> m_Top{ 0 };
    alignas(CACHE_LINE_BYTES) std::atomic<i64> m_Bottom{ 0 };
    i64 m_OwnerTop = 0;  // ChaseLev: the owner's last reading of m_Top (see ChaseLevPush); same line as m_Bottom
    JobSlot* m_Slots = nullptr;

    // Owner only. Writes up to `count` jobs and publishes them with one release store; returns how many fit.
    u32 ChaseLevPush(const Job* batch, u32 count)
    {
        const i64 bottom = m_Bottom.load(std::memory_order_relaxed);
        // m_Top only grows, so the owner's last reading of it is a safe lower bound: it can only make the deque look
        // fuller than it is. Re-reading m_Top (a line every thief writes) on every push cost a cache miss per job.
        i64 space = static_cast<i64>(m_Mask) + 1 - (bottom - m_OwnerTop);
        if (space < static_cast<i64>(count))
        {
            // acquire: a slot freed by a steal may be rewritten only after the thief has finished reading it.
            m_OwnerTop = m_Top.load(std::memory_order_acquire);
            space = static_cast<i64>(m_Mask) + 1 - (bottom - m_OwnerTop);
        }
        const u32 pushed = space < static_cast<i64>(count) ? static_cast<u32>(space) : count;
        for (u32 i = 0; i < pushed; ++i)
        {
            StoreSlot(m_Slots[static_cast<u64>(bottom + i) & m_Mask], batch[i]);
        }
        if (pushed != 0)
        {
            // release: a thief that reads the new bottom (acquire) also sees the slot words written above.
            m_Bottom.store(bottom + pushed, std::memory_order_release);
        }
        return pushed;
    }

    // Owner only. Takes the newest job (LIFO). Only the last job can be contested, and only it costs a CAS.
    bool ChaseLevPop(Job& job)
    {
        // Cheap exit without the fence: m_Bottom is exact for its owner and a stale m_Top only looks fuller.
        if (m_Bottom.load(std::memory_order_relaxed) <= m_Top.load(std::memory_order_relaxed))
        {
            return false;
        }
        const i64 bottom = m_Bottom.load(std::memory_order_relaxed) - 1;
        m_Bottom.store(bottom, std::memory_order_relaxed);
        // The fence orders "claim bottom" before "read top" (store-load): either a thief sees the smaller bottom or
        // we see its larger top. This fence is the price of being lock-free; x86 has no cheaper store-load barrier.
        std::atomic_thread_fence(std::memory_order_seq_cst);
        i64 top = m_Top.load(std::memory_order_relaxed);
        if (top > bottom)
        {
            m_Bottom.store(bottom + 1, std::memory_order_relaxed);  // was empty: undo the claim
            return false;
        }
        LoadSlot(m_Slots[static_cast<u64>(bottom) & m_Mask], job);
        if (top != bottom)
        {
            return true;  // more than one job was left: no thief can reach this one
        }
        // The last job: race the thieves for it with the same CAS they use, then leave the deque empty either way.
        const bool won =
            m_Top.compare_exchange_strong(top, top + 1, std::memory_order_seq_cst, std::memory_order_relaxed);
        m_Bottom.store(bottom + 1, std::memory_order_relaxed);
        return won;
    }

    // Any thread but the owner. Takes the oldest job (FIFO).
    StealResult ChaseLevSteal(Job& job)
    {
        // Cheap exit without the fence when the deque looks empty (the common case for an idle thief scanning).
        if (m_Bottom.load(std::memory_order_relaxed) <= m_Top.load(std::memory_order_relaxed))
        {
            return StealResult::Empty;
        }
        i64 top = m_Top.load(std::memory_order_acquire);
        // Pairs with the fence in ChaseLevPop: read top before bottom, as seen by the owner.
        std::atomic_thread_fence(std::memory_order_seq_cst);
        const i64 bottom = m_Bottom.load(std::memory_order_acquire);
        if (top >= bottom)
        {
            return StealResult::Empty;
        }
        // Read first, claim second; a failed CAS means the copy may be torn and is discarded (see JobSlot).
        LoadSlot(m_Slots[static_cast<u64>(top) & m_Mask], job);
        if (!m_Top.compare_exchange_strong(top, top + 1, std::memory_order_seq_cst, std::memory_order_relaxed))
        {
            return StealResult::Lost;
        }
        return StealResult::Stolen;
    }
};

// JobQueueKind::SharedRing: Dmitry Vyukov's bounded MPMC queue. Each cell carries a sequence number that says whose
// turn it is: `pos` means free for the producer that reserves position pos, `pos + 1` means filled for the consumer
// of position pos. Producers and consumers each CAS one shared position counter, so all threads meet on two cache
// lines (no per-thread queues, no stealing, FIFO for everyone). A cell is 128 bytes (sequence + 64-byte job, padded
// to two lines) so neighbouring cells written by different threads do not share a line.
namespace
{
struct alignas(CACHE_LINE_BYTES) RingCell
{
    std::atomic<u64> m_Sequence{ 0 };
    Job m_Job;
};
}  // namespace

struct JobSystem::SharedRing
{
    alignas(CACHE_LINE_BYTES) std::atomic<u64> m_EnqueuePos{ 0 };
    alignas(CACHE_LINE_BYTES) std::atomic<u64> m_DequeuePos{ 0 };
    alignas(CACHE_LINE_BYTES) u64 m_Mask = 0;
    RingCell* m_Cells = nullptr;

    bool Push(const Job& job)
    {
        u64 pos = m_EnqueuePos.load(std::memory_order_relaxed);
        for (;;)
        {
            RingCell& cell = m_Cells[pos & m_Mask];
            const u64 sequence = cell.m_Sequence.load(std::memory_order_acquire);
            const i64 diff = static_cast<i64>(sequence - pos);
            if (diff == 0)
            {
                // compare_exchange_weak reloads `pos` on failure: another producer took this position, try the next.
                if (m_EnqueuePos.compare_exchange_weak(pos, pos + 1, std::memory_order_relaxed))
                {
                    cell.m_Job = job;  // the cell is ours alone until the release below hands it to a consumer
                    cell.m_Sequence.store(pos + 1, std::memory_order_release);
                    return true;
                }
            }
            else if (diff < 0)
            {
                return false;  // the cell still holds a job from one lap ago: the ring is full
            }
            else
            {
                pos = m_EnqueuePos.load(std::memory_order_relaxed);
            }
        }
    }

    bool Pop(Job& job)
    {
        u64 pos = m_DequeuePos.load(std::memory_order_relaxed);
        for (;;)
        {
            RingCell& cell = m_Cells[pos & m_Mask];
            const u64 sequence = cell.m_Sequence.load(std::memory_order_acquire);
            const i64 diff = static_cast<i64>(sequence - (pos + 1));
            if (diff == 0)
            {
                if (m_DequeuePos.compare_exchange_weak(pos, pos + 1, std::memory_order_relaxed))
                {
                    job = cell.m_Job;
                    // Free the cell for the producer one lap later.
                    cell.m_Sequence.store(pos + m_Mask + 1, std::memory_order_release);
                    return true;
                }
            }
            else if (diff < 0)
            {
                return false;  // not filled yet: empty (or a producer is between its CAS and its release)
            }
            else
            {
                pos = m_DequeuePos.load(std::memory_order_relaxed);
            }
        }
    }

    bool Empty() const
    {
        return m_EnqueuePos.load(std::memory_order_relaxed) == m_DequeuePos.load(std::memory_order_relaxed);
    }
};

// ParallelForKind::SplitHalves: what every range job of one ParallelFor shares. It lives on the caller's stack, which
// stays alive because ParallelForRaw waits for the counter before returning.
struct JobSystem::RangeTask
{
    const char* m_Name = nullptr;
    ChunkFn m_Fn = nullptr;
    void* m_Ctx = nullptr;
    u32 m_Count = 0;
    u32 m_Grain = 1;
    Counter* m_Counter = nullptr;
};

// One block per thread, each thread writing only its own, so the relaxed increments never bounce a cache line.
// Stats() sums them. The counters are atomic only so that Stats() may read them from another thread without a race.
struct alignas(CACHE_LINE_BYTES) JobSystem::ThreadStats
{
    std::atomic<u64> m_Executed{ 0 };
    std::atomic<u64> m_Stolen{ 0 };
    std::atomic<u64> m_StealMisses{ 0 };
    std::atomic<u64> m_InlineOverflow{ 0 };
};

#if defined(_MSC_VER)
#pragma warning(pop)
#endif

// Idle workers wait here. Shared by all workers; only touched when a worker goes to sleep or is woken, never on the
// hot submit / pop path (which only reads m_Sleepers and m_WakePending).
struct JobSystem::SleepState
{
    std::mutex m_Mutex;
    std::condition_variable m_Cv;
};

// Convenience overload: JobSystem(8) means 8 workers with default capacity and steal seed.
JobSystem::JobSystem(u32 workerThreads)
    : JobSystem(JobSystemDesc{ .m_WorkerThreads = workerThreads })
{
}

// Runs on the creating thread, which becomes thread 0 (it gets queue 0 but no std::thread: it is the caller itself).
JobSystem::JobSystem(const JobSystemDesc& desc)
{
    m_QueueCount = desc.m_WorkerThreads + 1;
    m_StealSeed = desc.m_StealSeed ? desc.m_StealSeed : 1;
    m_QueueKind = desc.m_Queue;
    m_WakeKind = desc.m_Wake;
    m_ParallelForKind = desc.m_ParallelFor;
    m_Creator = std::this_thread::get_id();
    m_ScanCount = m_QueueCount + (m_QueueKind == JobQueueKind::ChaseLev ? 1 : 0);
    m_Queues = new Queue[m_QueueCount + 1];
    m_Stats = new ThreadStats[m_QueueCount + 1];
    m_Sleep = new SleepState;
    const u32 capacity = RoundUpPow2(desc.m_QueueCapacity);
    if (m_QueueKind == JobQueueKind::SharedRing)
    {
        // One ring for everybody, SHARED_RING_QUEUES per-thread rings' worth: a single producer gets more room than its
        // own deque would give it, without 128 bytes x capacity x threads (16 MB at 28 threads) per system.
        const u32 cells = RoundUpPow2(capacity * SHARED_RING_QUEUES);
        m_Ring = new SharedRing;
        m_Ring->m_Cells = new RingCell[cells];
        m_Ring->m_Mask = cells - 1;
        for (u32 i = 0; i < cells; ++i)
        {
            m_Ring->m_Cells[i].m_Sequence.store(i, std::memory_order_relaxed);  // cell i is free for position i
        }
    }
    else
    {
        for (u32 i = 0; i < m_ScanCount; ++i)
        {
            if (LockedQueue(i))
            {
                m_Queues[i].m_Ring = new Job[capacity];
            }
            else
            {
                m_Queues[i].m_Slots = new JobSlot[capacity];
            }
            m_Queues[i].m_Mask = capacity - 1;
        }
    }
    // Workers start last: every queue exists before anyone can steal.
    m_Threads.reserve(desc.m_WorkerThreads);
    for (u32 i = 0; i < desc.m_WorkerThreads; ++i)
    {
        m_Threads.emplace_back
        (
            [this, i]
            {
                WorkerMain(i + 1);
            }
        );
    }
}

// Stops the workers and frees everything. Jobs still queued are dropped, never run: callers Wait() on their counters
// first. A worker that is in the middle of a job finishes it before it sees m_Quit.
JobSystem::~JobSystem()
{
    m_Quit.store(true);
    if (m_WakeKind == JobWakeKind::Futex)
    {
        // seq_cst after the quit store: a sleeper whose epoch read sees this bump also sees m_Quit (WorkerMain).
        m_WakeEpoch.fetch_add(1);
        m_WakeEpoch.notify_all();
    }
    else
    {
        // Taking the sleep mutex orders the quit store before any worker re-checks its predicate, so none can miss the
        // notify below and sleep through shutdown (the timeout would catch it anyway, this just makes it prompt).
        {
            std::lock_guard<std::mutex> lock(m_Sleep->m_Mutex);
        }
        m_Sleep->m_Cv.notify_all();
    }
    for (std::thread& thread : m_Threads)
    {
        thread.join();
    }
    for (u32 i = 0; i <= m_QueueCount; ++i)
    {
        delete[] m_Queues[i].m_Ring;
        delete[] m_Queues[i].m_Slots;
    }
    if (m_Ring)
    {
        delete[] m_Ring->m_Cells;
        delete m_Ring;
    }
    delete[] m_Queues;
    delete[] m_Stats;
    delete m_Sleep;
}

// Queue index of the calling thread: its own index if it is a worker of this system, else 0 (shares the main queue).
u32 JobSystem::CurrentThreadIndex() const
{
    return t_Slot.m_System == this ? t_Slot.m_Index : 0;
}

// Called by the Submit template. Any thread may call it, including a job running on a worker (nested submit).
// The submitter always pushes onto its OWN queue, so the common push never contends with other threads' pushes.
void JobSystem::SubmitJob(const Job& job)
{
    if (m_Threads.empty())
    {
        // Inline mode: run here, in submission order. The counter was never incremented, so it still reads "done".
        Job copy = job;
        copy.m_Run(copy.m_Payload);
        m_Stats[0].m_Executed.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    // Increment BEFORE the job is visible to other threads: a fast thief could otherwise finish it and drive the
    // counter to zero while the submitter still believes work is outstanding.
    if (job.m_Counter)
    {
        job.m_Counter->pending.fetch_add(1, std::memory_order_relaxed);
    }
    const u32 self = OwnQueue();
    bool pushed;
    if (LockedQueue(self))
    {
        // The single-job form of PushJobs' locked path, written out: this is the hottest call in the system (fib
        // submits every job here), and the batch loop measurably slowed it.
        Queue& queue = m_Queues[self];
        queue.m_Lock.Lock();
        pushed = queue.m_Tail - queue.m_Head <= queue.m_Mask;
        if (pushed)
        {
            queue.m_Ring[queue.m_Tail & queue.m_Mask] = job;
            ++queue.m_Tail;
            queue.m_Size.store(queue.m_Tail - queue.m_Head, std::memory_order_relaxed);
        }
        queue.m_Lock.Unlock();
    }
    else
    {
        pushed = PushJobs(self, &job, 1) != 0;
    }
    if (!pushed)
    {
        // A full ring means plenty of work is already queued: running this one here is correct and bounds memory.
        Job copy = job;
        RunJob(self, copy);
        m_Stats[self].m_InlineOverflow.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    WakeAfterPush();
}

// Called by user code (and by ParallelFor in EagerBatches mode). The same steps as SubmitJob, each paid once per batch.
void JobSystem::SubmitBatch(const Job* batch, u32 count)
{
    if (m_Threads.empty())
    {
        for (u32 i = 0; i < count; ++i)
        {
            Job copy = batch[i];
            copy.m_Run(copy.m_Payload);
        }
        m_Stats[0].m_Executed.fetch_add(count, std::memory_order_relaxed);
        return;
    }
    // Count every job before any becomes visible (see SubmitJob), one atomic add per run of jobs sharing a counter.
    for (u32 i = 0; i < count;)
    {
        Counter* counter = batch[i].m_Counter;
        u32 end = i + 1;
        while (end < count && batch[end].m_Counter == counter)
        {
            ++end;
        }
        if (counter)
        {
            counter->pending.fetch_add(static_cast<i32>(end - i), std::memory_order_relaxed);
        }
        i = end;
    }
    const u32 self = OwnQueue();
    u32 done = 0;
    while (done < count)
    {
        const u32 pushed = PushJobs(self, batch + done, count - done);
        if (pushed != 0)
        {
            done += pushed;
            WakeAfterPush();  // before any inline run below, so sleepers start on what was pushed
            continue;
        }
        // Ring full: run one job here (thieves meanwhile drain the ring), then try to push the rest again.
        Job copy = batch[done];
        RunJob(self, copy);
        m_Stats[self].m_InlineOverflow.fetch_add(1, std::memory_order_relaxed);
        ++done;
    }
}

// The one place that knows how each queue kind stores a job. Returns how many of `batch` it queued (0 = full).
u32 JobSystem::PushJobs(u32 self, const Job* batch, u32 count)
{
    if (m_QueueKind == JobQueueKind::SharedRing)
    {
        u32 pushed = 0;
        while (pushed < count && m_Ring->Push(batch[pushed]))
        {
            ++pushed;
        }
        return pushed;
    }
    Queue& queue = m_Queues[self];
    if (!LockedQueue(self))
    {
        return queue.ChaseLevPush(batch, count);
    }
    queue.m_Lock.Lock();
    const u32 space = queue.m_Mask + 1 - (queue.m_Tail - queue.m_Head);
    const u32 pushed = space < count ? space : count;
    for (u32 i = 0; i < pushed; ++i)
    {
        queue.m_Ring[(queue.m_Tail + i) & queue.m_Mask] = batch[i];
    }
    queue.m_Tail += pushed;
    queue.m_Size.store(queue.m_Tail - queue.m_Head, std::memory_order_relaxed);
    queue.m_Lock.Unlock();
    return pushed;
}

// Wake a sleeper only if one exists, so submit stays cheap when everyone is busy. The fence pairs with the one in
// WorkerMain (store-buffer pattern): either the sleeper sees our job, or we see the sleeper (and, in Futex mode, the
// cleared m_WakePending). The CondVar sleep timeout covers anything this reasoning misses.
void JobSystem::WakeAfterPush()
{
    std::atomic_thread_fence(std::memory_order_seq_cst);
    if (m_Sleepers.load(std::memory_order_relaxed) != 0)
    {
        WakeOneSleeper();
    }
}

// At most one notification is in flight: a burst of submits costs one futex wake, not one per job (under WSL2 a wake of
// a sleeping thread costs tens of microseconds on the caller, see jobs/README.md "Measurements"). The woken worker
// clears the flag and wakes the next sleeper itself if work is left, so wake-ups fan out across the workers instead
// of all running through the submitter.
void JobSystem::WakeOneSleeper()
{
    if (!m_WakePending.load(std::memory_order_relaxed) && !m_WakePending.exchange(true, std::memory_order_acq_rel))
    {
        if (m_WakeKind == JobWakeKind::Futex)
        {
            // release: a sleeper whose epoch read sees this bump also sees the job pushed before it.
            m_WakeEpoch.fetch_add(1, std::memory_order_release);
            m_WakeEpoch.notify_one();
        }
        else
        {
            m_Sleep->m_Cv.notify_one();
        }
    }
}

// See the declaration in jobs.h. get_id is only read for threads that are not workers, and only in ChaseLev mode.
u32 JobSystem::OwnQueue() const
{
    if (t_Slot.m_System == this)
    {
        return t_Slot.m_Index;
    }
    if (m_QueueKind != JobQueueKind::ChaseLev)
    {
        return 0;
    }
    return std::this_thread::get_id() == m_Creator ? 0 : m_QueueCount;
}

bool JobSystem::QueueEmpty(u32 index) const
{
    if (m_QueueKind == JobQueueKind::SharedRing)
    {
        return m_Ring->Empty();
    }
    const Queue& queue = m_Queues[index];
    if (LockedQueue(index))
    {
        return queue.m_Size.load(std::memory_order_relaxed) == 0;
    }
    return queue.m_Bottom.load(std::memory_order_relaxed) <= queue.m_Top.load(std::memory_order_relaxed);
}

// Executes one job and retires it. Called by TryRunOne (workers, HelpOne), Wait (help) and SubmitJob (ring-full path).
void JobSystem::RunJob(u32 self, Job& job)
{
    job.m_Run(job.m_Payload);
    m_Stats[self].m_Executed.fetch_add(1, std::memory_order_relaxed);
    // release: everything the job wrote happens-before a waiter that sees the counter at zero (IsDone acquires).
    if (job.m_Counter)
    {
        job.m_Counter->pending.fetch_sub(1, std::memory_order_release);
    }
}

// Called by TryRunOne and Wait. Returns false when the own ring is empty and every victim was empty or busy.
// The unlocked m_Size peeks are only hints to skip empty queues cheaply; the real check repeats under the lock.
bool JobSystem::TryPop(u32 self, Job& job)
{
    if (m_QueueKind == JobQueueKind::SharedRing)
    {
        return m_Ring->Pop(job);  // one queue for all: nothing to steal
    }
    Queue& own = m_Queues[self];
    if (!LockedQueue(self))
    {
        if (own.ChaseLevPop(job))
        {
            return true;
        }
    }
    else if (own.m_Size.load(std::memory_order_relaxed) != 0)
    {
        own.m_Lock.Lock();
        if (own.m_Tail != own.m_Head)
        {
            --own.m_Tail;
            job = own.m_Ring[own.m_Tail & own.m_Mask];
            own.m_Size.store(own.m_Tail - own.m_Head, std::memory_order_relaxed);
            own.m_Lock.Unlock();
            return true;
        }
        own.m_Lock.Unlock();
    }
    // Steal from the front of the others. The start victim is random per thread: with a fixed order (self+1, self+2..)
    // every idle thread hits the same neighbour first and they all pile onto one lock. try-lock: never wait on a busy
    // victim, move to the next; a thief that waits is not doing work either.
    if (m_ScanCount <= 1)
    {
        return false;
    }
    if (t_Rng == 0)
    {
        t_Rng = (m_StealSeed * 2654435761u + self) | 1u;
    }
    const u32 start = XorShift32(t_Rng) % m_ScanCount;
    for (u32 k = 0; k < m_ScanCount; ++k)
    {
        const u32 victimIndex = (start + k) % m_ScanCount;
        if (victimIndex == self)
        {
            continue;
        }
        Queue& victim = m_Queues[victimIndex];
        if (!LockedQueue(victimIndex))
        {
            const StealResult result = victim.ChaseLevSteal(job);
            if (result == StealResult::Stolen)
            {
                m_Stats[self].m_Stolen.fetch_add(1, std::memory_order_relaxed);
                return true;
            }
            if (result == StealResult::Lost)
            {
                m_Stats[self].m_StealMisses.fetch_add(1, std::memory_order_relaxed);
            }
            continue;
        }
        if (victim.m_Size.load(std::memory_order_relaxed) == 0)
        {
            continue;
        }
        if (!victim.m_Lock.TryLock())
        {
            m_Stats[self].m_StealMisses.fetch_add(1, std::memory_order_relaxed);
            continue;
        }
        if (victim.m_Tail != victim.m_Head)
        {
            job = victim.m_Ring[victim.m_Head & victim.m_Mask];
            ++victim.m_Head;
            victim.m_Size.store(victim.m_Tail - victim.m_Head, std::memory_order_relaxed);
            victim.m_Lock.Unlock();
            m_Stats[self].m_Stolen.fetch_add(1, std::memory_order_relaxed);
            return true;
        }
        victim.m_Lock.Unlock();
    }
    return false;
}

// Pop and run in one step (the worker loop and HelpOne use this; Wait splits it to place its trace zone).
bool JobSystem::TryRunOne(u32 self)
{
    Job job;
    if (!TryPop(self, job))
    {
        return false;
    }
    RunJob(self, job);
    return true;
}

// Public form of TryRunOne for the calling thread: lets a loop that waits on something else run queued jobs.
bool JobSystem::HelpOne()
{
    return TryRunOne(OwnQueue());
}

// Help-while-wait. Why it never sleeps: the awaited jobs run on other threads and may finish any microsecond, and
// running any queued job (even an unrelated one) keeps this thread useful. That also makes nesting safe: a job that
// calls ParallelFor and waits keeps executing queued jobs, so the pool cannot deadlock with every thread waiting.
// Back-off when there is nothing to run: WAIT_SPINS_BEFORE_YIELD pause instructions, then a yield per iteration.
void JobSystem::Wait(Counter& counter)
{
    const u32 self = OwnQueue();
    u32 spins = 0;
    u64 idleStart = 0;  // time with nothing to run shows up as "wait (idle)" in the trace
    Job job;
    while (!IsDone(counter))
    {
        // Pop and run are split so the idle span closes *before* the job starts; otherwise the trace would show the
        // stolen job nested inside "wait (idle)".
        if (TryPop(self, job))
        {
            if (idleStart != 0)
            {
                profile::RecordZone("wait (idle)", idleStart, profile::NowMicros() - idleStart);
                idleStart = 0;
            }
            RunJob(self, job);  // help: any job, possibly unrelated to `counter`, shows nested in the trace
            spins = 0;
            continue;
        }
        if (idleStart == 0 && profile::IsActive())
        {
            idleStart = profile::NowMicros();
        }
        if (++spins < WAIT_SPINS_BEFORE_YIELD)
        {
            JOBS_CPU_PAUSE();
        }
        else
        {
            std::this_thread::yield();
        }
    }
    if (idleStart != 0)
    {
        profile::RecordZone("wait (idle)", idleStart, profile::NowMicros() - idleStart);
    }
}

// Approximate (relaxed, unlocked) answer. A false positive or negative only costs one extra poll or a short sleep,
// because sleeping is bounded by WORKER_SLEEP_TIMEOUT_MS and the fence pairing in SubmitJob / WorkerMain.
bool JobSystem::AnyQueued() const
{
    if (m_QueueKind == JobQueueKind::SharedRing)
    {
        return !m_Ring->Empty();
    }
    for (u32 i = 0; i < m_ScanCount; ++i)
    {
        if (!QueueEmpty(i))
        {
            return true;
        }
    }
    return false;
}

// Worker loop, three stages per iteration: (1) TryRunOne, (2) poll AnyQueued up to WORKER_IDLE_POLLS times (cheap
// wake-up for bursts), (3) sleep on the condition variable.
// Sleeper scheme: m_Sleepers is raised under the sleep mutex, then a seq_cst fence, then the queues are re-checked; the
// submitter does push, seq_cst fence, read m_Sleepers (store-buffer pattern), so either the worker sees the new job
// or the submitter sees the sleeper. The 2 ms timeout is the backstop for anything that reasoning misses.
// m_WakePending fix: SubmitJob used to notify_one for every job while any worker counted as asleep, so a burst of 64
// jobs made about 64 futex wake calls on the submitter (see README "Wake-up cost: burst latency and wake-up fix").
// Now only the submit that flips the flag false -> true notifies; the woken worker (justWoke) passes the wake-up on if
// work is still queued, and both going to sleep and leaving the wait clear the flag so a stale one never mutes submits.
void JobSystem::WorkerMain(u32 threadIndex)
{
    t_Slot.m_System = this;
    t_Slot.m_Index = threadIndex;
    t_Rng = (m_StealSeed ^ (threadIndex * 0x85ebca6bu)) | 1u;
    bool justWoke = false;  // the next job found is the first after a sleep: pass the wake-up on if more work is queued
    while (!m_Quit.load(std::memory_order_acquire))
    {
        if (justWoke)
        {
            justWoke = false;
            if (AnyQueued() && m_Sleepers.load(std::memory_order_relaxed) != 0)
            {
                WakeOneSleeper();
            }
        }
        if (TryRunOne(threadIndex))
        {
            continue;
        }
        bool found = false;
        for (u32 i = 0; i < WORKER_IDLE_POLLS && !found; ++i)
        {
            JOBS_CPU_PAUSE();
            found = AnyQueued();
        }
        if (found)
        {
            continue;
        }
        if (m_WakeKind == JobWakeKind::Futex)
        {
            // No mutex and no timeout: the epoch read before the queue check closes the gap a timeout would cover.
            // The submitter pushes, fences, then reads m_Sleepers and m_WakePending; we raise m_Sleepers, clear
            // m_WakePending, read the epoch, fence, then check the queues. Either we see the job, or the submitter sees
            // us and a cleared flag and bumps the epoch, and a bump after our read makes wait() return at once. If the
            // submitter instead sees a flag another submitter set after our clear, that submitter's bump comes later
            // still: either our epoch read is older (wait returns) or it saw the bump and with it that job (release /
            // acquire), so the queue check fails and we never wait.
            m_Sleepers.fetch_add(1, std::memory_order_relaxed);
            m_WakePending.store(false, std::memory_order_relaxed);
            const u32 epoch = m_WakeEpoch.load(std::memory_order_acquire);
            std::atomic_thread_fence(std::memory_order_seq_cst);  // pairs with the fence in WakeAfterPush
            if (!m_Quit.load(std::memory_order_relaxed) && !AnyQueued())
            {
                m_WakeEpoch.wait(epoch, std::memory_order_acquire);
            }
            m_Sleepers.fetch_sub(1, std::memory_order_relaxed);
            m_WakePending.store(false, std::memory_order_relaxed);
            justWoke = true;
            continue;
        }
        std::unique_lock<std::mutex> lock(m_Sleep->m_Mutex);
        m_Sleepers.fetch_add(1, std::memory_order_relaxed);
        // A flag left set by a notification nobody consumed would silence later submits; going to sleep resets it.
        m_WakePending.store(false, std::memory_order_relaxed);
        std::atomic_thread_fence(std::memory_order_seq_cst);  // pairs with the fence in SubmitJob
        if (!m_Quit.load(std::memory_order_relaxed) && !AnyQueued())
        {
            m_Sleep->m_Cv.wait_for(lock, std::chrono::milliseconds(WORKER_SLEEP_TIMEOUT_MS));
        }
        m_Sleepers.fetch_sub(1, std::memory_order_relaxed);
        m_WakePending.store(false, std::memory_order_relaxed);
        justWoke = true;
    }
}

// Non-template body of ParallelFor (keeps the code out of every instantiation). Called with a type-erased chunk
// function and a pointer to the caller's lambda. Blocks until all chunks ran, so `ctx` and the local Counter stay alive
// for every job; that is the lifetime rule the Counter comment in jobs.h relies on.
void JobSystem::ParallelForRaw(const char* name, u32 count, u32 grain, ChunkFn fn, void* ctx)
{
    if (count == 0)
    {
        return;
    }
    if (grain == 0)
    {
        grain = 1;
    }
    const u32 chunks = (count + grain - 1) / grain;
    if (chunks == 1 || m_Threads.empty())
    {
        // Not worth a job: run the chunks here, in order (this is also the inline-mode path).
        for (u32 c = 0; c < chunks; ++c)
        {
            PROFILE_ZONE("jobs::ParallelFor chunk");
            const u32 begin = c * grain;
            const u32 end = begin + grain < count ? begin + grain : count;
            fn(ctx, begin, end, c);
        }
        return;
    }
    if (m_ParallelForKind == ParallelForKind::SplitHalves)
    {
        Counter counter;
        const RangeTask task{
            .m_Name = name,
            .m_Fn = fn,
            .m_Ctx = ctx,
            .m_Count = count,
            .m_Grain = grain,
            .m_Counter = &counter,
        };
        RunRange(&task, 0, chunks);
        Wait(counter);
        return;
    }
    Counter counter;
    if (m_ParallelForKind == ParallelForKind::EagerBatches)
    {
        Job batch[PARALLEL_FOR_BATCH];
        u32 filled = 0;
        for (u32 c = 0; c < chunks; ++c)
        {
            const u32 begin = c * grain;
            const u32 end = begin + grain < count ? begin + grain : count;
            batch[filled++] = MakeJob
            (
                name,
                &counter,
                [fn, ctx, begin, end, c]()
                {
                    PROFILE_ZONE("jobs::ParallelFor chunk");
                    fn(ctx, begin, end, c);
                }
            );
            if (filled == PARALLEL_FOR_BATCH || c + 1 == chunks)
            {
                SubmitBatch(batch, filled);
                filled = 0;
            }
        }
        Wait(counter);
        return;
    }
    for (u32 c = 0; c < chunks; ++c)
    {
        const u32 begin = c * grain;
        const u32 end = begin + grain < count ? begin + grain : count;
        // `fn` and `ctx` stay valid because this function does not return before Wait() below.
        Submit
        (
            name,
            &counter,
            [fn, ctx, begin, end, c]()
            {
                PROFILE_ZONE("jobs::ParallelFor chunk");
                fn(ctx, begin, end, c);
            }
        );
    }
    // The submitting thread works through its own chunks (at the back of its own queue) while it waits.
    Wait(counter);
}

// ParallelForKind::SplitHalves (lazy binary splitting). Splitting only when our own queue is empty means a half is
// offered exactly when the previous one was taken, i.e. when some thread is idle; with every thread busy, a range
// runs its chunks back to back without creating jobs. Chunk indices and bounds are the same as in EagerChunks.
void JobSystem::RunRange(const RangeTask* task, u32 first, u32 last)
{
    const u32 self = OwnQueue();
    while (first < last)
    {
        if (last - first > 1 && QueueEmpty(self))
        {
            const u32 middle = first + (last - first) / 2;
            Submit
            (
                task->m_Name,
                task->m_Counter,
                [this, task, middle, last]()
                {
                    RunRange(task, middle, last);
                }
            );
            last = middle;
            continue;
        }
        PROFILE_ZONE("jobs::ParallelFor chunk");
        const u32 begin = first * task->m_Grain;
        const u32 end = begin + task->m_Grain < task->m_Count ? begin + task->m_Grain : task->m_Count;
        task->m_Fn(task->m_Ctx, begin, end, first);
        ++first;
    }
}

// Sums the per-thread blocks. Relaxed reads, so a call made while jobs run is a snapshot, not a consistent cut.
JobStats JobSystem::Stats() const
{
    JobStats total;
    for (u32 i = 0; i <= m_QueueCount; ++i)
    {
        total.m_Executed += m_Stats[i].m_Executed.load(std::memory_order_relaxed);
        total.m_Stolen += m_Stats[i].m_Stolen.load(std::memory_order_relaxed);
        total.m_StealMisses += m_Stats[i].m_StealMisses.load(std::memory_order_relaxed);
        total.m_InlineOverflow += m_Stats[i].m_InlineOverflow.load(std::memory_order_relaxed);
    }
    return total;
}
}  // namespace jobs
