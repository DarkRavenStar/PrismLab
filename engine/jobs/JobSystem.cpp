// engine/jobs/JobSystem.cpp
// Work-stealing JobSystem: spin-locked ring deques, random-victim stealing, help-while-wait, inline mode.
// Paradigm: mixed file, labelled per part.
//   JobSystem member functions: OOP (the class owns the threads and queues and enforces the counter rules, see JobSystem.h).
//   Queue, ThreadStats, QueueLock, ThreadSlot: DOD (plain records; a Queue is a ring array plus head / tail indices).
//   The anonymous-namespace helpers: plain free functions and constants.
// The scheme, end to end:
//   Submit (SubmitJob): inline mode runs the job now. Otherwise the counter is incremented first, then the job is
//     pushed on the BACK of the calling thread's own ring. What a full ring cannot take goes to the overflow list.
//   Pop (TryPop): the owner takes from the back of its ring (LIFO), then tries to steal ONE job from the FRONT of
//     another ring (FIFO), starting at a random victim and only try-locking, so a busy victim is skipped.
//   Wait: runs any job it can pop (help-while-wait), spins a little, then yields; it never sleeps.
//   Workers (WorkerMain): run jobs, poll the queue sizes for a while, then sleep on a condition variable with a short
//     timeout. SubmitJob wakes a sleeper only if one exists, and at most one notification is in flight (m_WakePending).
// That is the original design (JobQueueType::SPIN_LOCKED_DEQUE, JobWakeType::CONDITION_VARIABLE, ParallelForType::ONE_JOB_PER_CHUNK). The
// default is now ChaseLev + Futex + SplitHalves (measured in BENCHMARKS.md); every variant is picked per JobSystem
// through JobSystemDesc:
//   ChaseLev: the same per-thread deque, lock-free. The owner's push is a slot write and one release store; its pop
//     takes one seq_cst fence and a CAS only for the last job; a thief takes one fence and one CAS on `top`.
//   SharedRingBuffer: no per-thread deques; every thread pushes to and pops from one bounded Vyukov MPMC ring (FIFO).
//   Futex: sleepers wait on m_WakeCounter with std::atomic::wait instead of a condition variable.
//   SplitHalves: ParallelFor runs its range on the caller and gives away the upper half whenever the caller's queue
//     is empty (a thief took the last half), so a few jobs carry all chunks instead of one job per chunk.
//   EagerBatches: ParallelFor submits its per-chunk jobs through SubmitBatch, 64 at a time.
// Where the numbers are: engine/jobs/README.md ("Measurements", "Wake-up cost") and engine/jobs/BENCHMARKS.md.
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <mutex>

#include <core/Assert.h>
#include <core/MemoryContext.h>
#include <jobs/JobSystem.h>
#include <platform/ThreadQos.h>
#include <profile/Profile.h>

#include "Fiber.h"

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
// Room for a job thread's name ("Job worker 27"); Linux keeps 15 bytes of it, which these names fit.
constexpr std::size_t JOB_THREAD_NAME_CAPACITY = 32;

// Names a job thread in the debugger and, when Tracy runs, in its timeline: "Job worker 3", "Job blocking 0".
void NameJobThread(const char* role, u32 index)
{
    char name[JOB_THREAD_NAME_CAPACITY];
    std::snprintf(name, sizeof(name), "Job %s %u", role, index);
    platform::SetCurrentThreadName(name);
    profile::SetThreadName(name);
}

// How many pause instructions a waiting thread burns before it starts yielding its time slice. Never sleeps: the
// jobs it waits for are running on other threads and may finish any microsecond.
constexpr u32 WAIT_SPINS_BEFORE_YIELD = 64;
// An idle worker polls the queues this many times (cheap wake-up for bursts) before it sleeps.
constexpr u32 WORKER_IDLE_POLL_COUNT = 256;
// The sleep timeout bounds the cost of a missed notification (see SubmitJob); it is not the normal wake-up path.
constexpr u32 WORKER_SLEEP_TIMEOUT_MILLISECONDS = 2;
// ParallelForType::ONE_JOB_PER_CHUNK_BATCHED: chunk jobs built on the stack per SubmitBatch call (64 records = 4 KB of stack).
constexpr u32 PARALLEL_FOR_BATCH_JOB_COUNT = 64;
// JobQueueType::SHARED_RING_BUFFER: the one ring holds this many per-thread capacities (see the constructor).
constexpr u32 SHARED_RING_CAPACITY_MULTIPLIER = 4;
#if JOBS_HAS_FIBERS
// JobWaitType::SUSPEND_FIBER: a waiting fiber first runs the jobs on top of its own deque (see WaitBySuspending).
constexpr bool OWN_JOBS_BEFORE_PARKING = true;
#endif

// Thread 0 is whoever created the system (and any foreign thread); workers are 1..N. Both thread_locals below are
// thread-wide, not per system, which is why ThreadSlot remembers which system set it.
// Which queue belongs to the current thread: workers of *this* system and its creator (index 0) are recorded here;
// every other thread (a foreign thread, or a worker of a different JobSystem) misses and OwnQueueIndex decides.
// The system is named by a unique id, not its address: a later system allocated at the same address must not
// inherit a slot that a destroyed one left on some thread.
// The IsolationScope region is here too, not in a thread_local of its own: SubmitJob and Wait read this block anyway, and a
// second thread_local meant one more TLS lookup per submit and wait, on the path where fib(27) showed a slowdown.
struct ThreadSlot
{
    u64 m_SystemId = 0;
    u32 m_Index = 0;
    IsolationRegion m_Isolation;  // set by IsolationScope and by a thread that runs a job of a region (RunIsolatedJob)
};
thread_local ThreadSlot t_ThreadSlot;
// A blocking thread's identity, apart from ThreadSlot: a blocking thread owns no deque, so OwnQueueIndex must keep
// treating it as a foreign thread, but it still needs a scratch slot of its own (CurrentScratchSlot).
struct BlockingThreadSlot
{
    u64 m_SystemId = 0;
    u32 m_ScratchSlot = 0;
};
thread_local BlockingThreadSlot t_BlockingThreadSlot;
// Source of JobSystem::m_SystemId; 0 is never handed out, so an untouched slot matches no system.
std::atomic<u64> g_NextSystemId{ 1 };
// Victim-choice state, per thread (not per system): a thread that is not a worker keeps one too, seeded on first use.
thread_local u32 t_RandomState = 0;
// A job submitted inside a region carries one bit, in the low bit of its counter pointer: the 64-byte record has no
// free field. The bit tells a thief to run the job in a region of its own. It exists only between the push and RunJob.
constexpr std::uintptr_t JOB_ISOLATED_COUNTER_BIT = 1;
static_assert(alignof(Counter) > JOB_ISOLATED_COUNTER_BIT, "the low bit of a Counter pointer must be free");

Counter* TagCounterAsIsolated(Counter* counter)
{
    return reinterpret_cast<Counter*>(reinterpret_cast<std::uintptr_t>(counter) | JOB_ISOLATED_COUNTER_BIT);
}

Counter* RemoveIsolatedTag(Counter* counter)
{
    return reinterpret_cast<Counter*>(reinterpret_cast<std::uintptr_t>(counter) & ~JOB_ISOLATED_COUNTER_BIT);
}

bool IsCounterTaggedIsolated(const Counter* counter)
{
    return (reinterpret_cast<std::uintptr_t>(counter) & JOB_ISOLATED_COUNTER_BIT) != 0;
}

// Small, fast pseudo-random generator for the victim choice. Quality does not matter, only that threads differ.
u32 NextXorShift32(u32& state)
{
    u32 x = state;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    state = x;
    return x;
}

// The ring index is `counter & mask`, so the capacity must be a power of two (minimum 2).
u32 RoundUpToPowerOfTwo(u32 value)
{
    u32 power = 2;
    while (power < value)
    {
        power <<= 1;
    }
    return power;
}

// ParallelFor: ceil(count / minimumItemsPerJob) without `count + minimumItemsPerJob - 1`, which wraps in 32 bits when minimumItemsPerJob is near UINT32_MAX
// (the chunk count then came out 0 and nothing ran). `minimumItemsPerJob` is at least 1.
u32 ComputeChunkCount(u32 count, u32 minimumItemsPerJob)
{
    return count / minimumItemsPerJob + (count % minimumItemsPerJob != 0 ? 1u : 0u);
}

// ParallelFor: the item range of chunk `chunkIndex`, computed in 64 bits because `begin + minimumItemsPerJob` wraps in 32 bits for
// a large minimumItemsPerJob (end then came out below begin). Both bounds fit in u32 again: begin < count and end <= count.
struct ChunkRange
{
    u32 m_Begin = 0;
    u32 m_End = 0;
};

ChunkRange ComputeChunkRange(u32 chunkIndex, u32 minimumItemsPerJob, u32 count)
{
    const u64 begin = static_cast<u64>(chunkIndex) * minimumItemsPerJob;
    const u64 end = begin + minimumItemsPerJob < count ? begin + minimumItemsPerJob : count;
    return ChunkRange{ .m_Begin = static_cast<u32>(begin), .m_End = static_cast<u32>(end) };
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
    std::atomic<u32> m_LockedFlag{ 0 };
    void Lock()
    {
        while (m_LockedFlag.exchange(1, std::memory_order_acquire) != 0)
        {
            while (m_LockedFlag.load(std::memory_order_relaxed) != 0)
            {
                JOBS_CPU_PAUSE();
            }
        }
    }
    bool TryLock()
    {
        return m_LockedFlag.load(std::memory_order_relaxed) == 0 &&
               m_LockedFlag.exchange(1, std::memory_order_acquire) == 0;
    }
    void Unlock()
    {
        m_LockedFlag.store(0, std::memory_order_release);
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
// is simply thrown away when the CAS fails. On x86-64 a relaxed 8-byte load or store is a plain mov.
// Each word goes straight between the job and the slot. The first version staged the words in a local array and
// copied that array with one memcpy: MSVC then wrote the array with eight 8-byte stores and read it back with four
// 16-byte loads, which cannot be forwarded from the store buffer and stall until the stores retire (and the array
// added a /GS stack cookie and kept the function out of line). That copy was the whole extra cost of Chase-Lev in
// recursive fork-join.
constexpr u32 JOB_WORD_COUNT = JOB_SIZE_BYTES / sizeof(u64);
struct alignas(CACHE_LINE_BYTES) JobSlot
{
    std::atomic<u64> m_Words[JOB_WORD_COUNT];
};

void StoreSlot(JobSlot& slot, const Job& job)
{
    const unsigned char* bytes = reinterpret_cast<const unsigned char*>(&job);
    for (u32 i = 0; i < JOB_WORD_COUNT; ++i)
    {
        u64 word;
        std::memcpy(&word, bytes + i * sizeof(u64), sizeof(u64));
        slot.m_Words[i].store(word, std::memory_order_relaxed);
    }
}

void LoadSlot(const JobSlot& slot, Job& job)
{
    unsigned char* bytes = reinterpret_cast<unsigned char*>(&job);
    for (u32 i = 0; i < JOB_WORD_COUNT; ++i)
    {
        const u64 word = slot.m_Words[i].load(std::memory_order_relaxed);
        std::memcpy(bytes + i * sizeof(u64), &word, sizeof(u64));
    }
}

// What a Chase-Lev steal attempt found.
enum class StealResult : u8
{
    EMPTY,
    LOST,  // another thief (or the owner popping the last job) won the CAS: a contention signal, like a busy lock
    STOLEN,
};

}  // namespace

// Ring invariant: m_Tail - m_Head is the number of queued jobs (u32 wrap-around is harmless, only the difference and
// the masked index are used); the ring is full when that difference exceeds m_Mask.
// m_Head, m_Tail and the ring slots are touched only while holding m_Lock.
// m_Mask, m_Ring and m_Slots are set once in the constructor.
// The first cache line is the spin-locked ring (JobQueueType::SPIN_LOCKED_DEQUE, and the foreign-thread queue of ChaseLev mode);
// the Chase-Lev indices follow on lines of their own: thieves CAS m_Top while the owner writes m_Bottom on every push,
// and sharing one line would make every push pay for the thieves' traffic.
struct alignas(CACHE_LINE_BYTES) JobSystem::Queue
{
    QueueLock m_Lock;
    std::atomic<u32> m_JobCount{
        0,
    };  // approximate count, read without the lock by idle workers deciding whether to sleep
    u32 m_Head = 0;  // grows on steal; slot = index & m_Mask
    u32 m_Tail = 0;  // grows on push
    u32 m_IndexMask = 0;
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
        i64 freeSlotCount = static_cast<i64>(m_IndexMask) + 1 - (bottom - m_OwnerTop);
        if (freeSlotCount < static_cast<i64>(count))
        {
            // acquire: a slot freed by a steal may be rewritten only after the thief has finished reading it.
            m_OwnerTop = m_Top.load(std::memory_order_acquire);
            freeSlotCount = static_cast<i64>(m_IndexMask) + 1 - (bottom - m_OwnerTop);
        }
        const u32 pushedCount = freeSlotCount < static_cast<i64>(count) ? static_cast<u32>(freeSlotCount) : count;
        for (u32 i = 0; i < pushedCount; ++i)
        {
            StoreSlot(m_Slots[static_cast<u64>(bottom + i) & m_IndexMask], batch[i]);
        }
        if (pushedCount != 0)
        {
            // release: a thief that reads the new bottom (acquire) also sees the slot words written above.
            m_Bottom.store(bottom + pushedCount, std::memory_order_release);
        }
        return pushedCount;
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
        LoadSlot(m_Slots[static_cast<u64>(bottom) & m_IndexMask], job);
        if (top != bottom)
        {
            return true;  // more than one job was left: no thief can reach this one
        }
        // The last job: race the thieves for it with the same CAS they use, then leave the deque empty either way.
        const bool hasWonRace =
            m_Top.compare_exchange_strong(top, top + 1, std::memory_order_seq_cst, std::memory_order_relaxed);
        m_Bottom.store(bottom + 1, std::memory_order_relaxed);
        return hasWonRace;
    }

    // Owner only. ChaseLevPop that leaves everything below `watermark` (the bottom when a region began) in the deque.
    // m_Bottom is exact for its owner, so one relaxed load decides.
    bool ChaseLevPopAbove(i64 watermark, Job& job)
    {
        if (m_Bottom.load(std::memory_order_relaxed) <= watermark)
        {
            return false;
        }
        return ChaseLevPop(job);
    }

    // Any thread but the owner. Takes the oldest job (FIFO).
    StealResult ChaseLevSteal(Job& job)
    {
        // Cheap exit without the fence when the deque looks empty (the common case for an idle thief scanning).
        if (m_Bottom.load(std::memory_order_relaxed) <= m_Top.load(std::memory_order_relaxed))
        {
            return StealResult::EMPTY;
        }
        i64 top = m_Top.load(std::memory_order_acquire);
        // Pairs with the fence in ChaseLevPop: read top before bottom, as seen by the owner.
        std::atomic_thread_fence(std::memory_order_seq_cst);
        const i64 bottom = m_Bottom.load(std::memory_order_acquire);
        if (top >= bottom)
        {
            return StealResult::EMPTY;
        }
        // Read first, claim second; a failed CAS means the copy may be torn and is discarded (see JobSlot).
        LoadSlot(m_Slots[static_cast<u64>(top) & m_IndexMask], job);
        if (!m_Top.compare_exchange_strong(top, top + 1, std::memory_order_seq_cst, std::memory_order_relaxed))
        {
            return StealResult::LOST;
        }
        return StealResult::STOLEN;
    }
};

// JobQueueType::SHARED_RING_BUFFER: Dmitry Vyukov's bounded MPMC queue. Each cell carries a sequence number that says whose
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

struct JobSystem::SharedRingBuffer
{
    alignas(CACHE_LINE_BYTES) std::atomic<u64> m_EnqueuePosition{ 0 };
    alignas(CACHE_LINE_BYTES) std::atomic<u64> m_DequeuePosition{ 0 };
    alignas(CACHE_LINE_BYTES) u64 m_IndexMask = 0;
    RingCell* m_Cells = nullptr;

    bool Push(const Job& job)
    {
        u64 position = m_EnqueuePosition.load(std::memory_order_relaxed);
        for (;;)
        {
            RingCell& cell = m_Cells[position & m_IndexMask];
            const u64 sequence = cell.m_Sequence.load(std::memory_order_acquire);
            const i64 difference = static_cast<i64>(sequence - position);
            if (difference == 0)
            {
                // compare_exchange_weak reloads `pos` on failure: another producer took this position, try the next.
                if (m_EnqueuePosition.compare_exchange_weak(position, position + 1, std::memory_order_relaxed))
                {
                    cell.m_Job = job;  // the cell is ours alone until the release below hands it to a consumer
                    cell.m_Sequence.store(position + 1, std::memory_order_release);
                    return true;
                }
            }
            else if (difference < 0)
            {
                return false;  // the cell still holds a job from one lap ago: the ring is full
            }
            else
            {
                position = m_EnqueuePosition.load(std::memory_order_relaxed);
            }
        }
    }

    bool Pop(Job& job)
    {
        u64 pos = m_DequeuePosition.load(std::memory_order_relaxed);
        for (;;)
        {
            RingCell& cell = m_Cells[pos & m_IndexMask];
            const u64 sequence = cell.m_Sequence.load(std::memory_order_acquire);
            const i64 diff = static_cast<i64>(sequence - (pos + 1));
            if (diff == 0)
            {
                if (m_DequeuePosition.compare_exchange_weak(pos, pos + 1, std::memory_order_relaxed))
                {
                    job = cell.m_Job;
                    // Free the cell for the producer one lap later.
                    cell.m_Sequence.store(pos + m_IndexMask + 1, std::memory_order_release);
                    return true;
                }
            }
            else if (diff < 0)
            {
                return false;  // not filled yet: empty (or a producer is between its CAS and its release)
            }
            else
            {
                pos = m_DequeuePosition.load(std::memory_order_relaxed);
            }
        }
    }

    bool IsEmpty() const
    {
        return m_EnqueuePosition.load(std::memory_order_relaxed) == m_DequeuePosition.load(std::memory_order_relaxed);
    }
};

// ParallelForType::LAZY_BINARY_SPLITTING: what every range job of one ParallelFor shares. It lives on the caller's stack, which
// stays alive because ParallelForRaw waits for the counter before returning.
struct JobSystem::RangeJob
{
    const char* m_Name = nullptr;
    ChunkFunction m_ChunkFunction = nullptr;
    void* m_Context = nullptr;
    u32 m_Count = 0;
    u32 m_MinimumItemsPerJob = 1;
    Counter* m_Counter = nullptr;
};

// One block per thread, each thread writing only its own, so the relaxed increments never bounce a cache line.
// Stats() sums them. The counters are atomic only so that Stats() may read them from another thread without a race.
struct alignas(CACHE_LINE_BYTES) JobSystem::ThreadStats
{
    std::atomic<u64> m_ExecutedCount{ 0 };
    std::atomic<u64> m_StealCount{ 0 };
    std::atomic<u64> m_FailedStealCount{ 0 };
    std::atomic<u64> m_QueueFullInlineCount{ 0 };
    std::atomic<u64> m_ParallelForCallCount{ 0 };
    std::atomic<u64> m_ParallelForItemCount{ 0 };
};

// JobWaitType::SUSPEND_FIBER: one fiber of one thread (a pooled fiber, or the thread's own context). It is parked
// while its job waits on a counter, and is then resumed only by its owner thread (fibers never change threads).
struct JobSystem::SuspendedFiber
{
    fiber::FiberContext* m_Context = nullptr;
    FiberThread* m_Owner = nullptr;
    SuspendedFiber* m_NextReady = nullptr;  // link in the owner's ready stack / list
};

// JobWaitType::SUSPEND_FIBER: the fiber state of one thread (the creator's or a worker's). Everything but the ready
// stack is touched only by its own thread. A fiber cannot park or release itself while it still runs, so it leaves
// that to the fiber that runs next (m_FiberToRelease, m_FiberToPark), which does it in FinishFiberSwitch.
struct alignas(CACHE_LINE_BYTES) JobSystem::FiberThread
{
    JobSystem* m_System = nullptr;
    u32 m_ThreadIndex = 0;
    SuspendedFiber m_ThreadFiber;  // the thread's own context: the creator's caller, or the worker loop
    SuspendedFiber* m_RunningFiber = nullptr;  // null until the thread is a fiber (then fiber waits are possible)
    SuspendedFiber* m_PooledFibers = nullptr;  // m_FibersPerThread records, created on demand
    u32 m_CreatedFiberCount = 0;
    SuspendedFiber** m_FreeFibers = nullptr;  // stack of fibers ready to run the loop (a worker's own fiber can be one)
    u32 m_FreeFiberCount = 0;
    u32 m_ParkedFiberCount = 0;  // parked and not yet resumed; a worker with any never sleeps (nobody would wake it)
    SuspendedFiber* m_FiberToRelease = nullptr;
    SuspendedFiber* m_FiberToPark = nullptr;
    Counter* m_CounterToPark = nullptr;
    SuspendedFiber* m_ReadyList = nullptr;  // owner only: ready fibers taken from m_ReadyStack, resumed one by one
    // Parked fibers whose counter is done, pushed by the job that finished the counter (any thread).
    alignas(CACHE_LINE_BYTES) std::atomic<SuspendedFiber*> m_ReadyStack{ nullptr };
};

#if defined(_MSC_VER)
#pragma warning(pop)
#endif

// SubmitBlocking's queue: a FIFO ring behind a mutex, served by m_BlockingThreads. A mutex and a condition variable
// are the right tools here: a blocking job runs for milliseconds to seconds, so the lock is never the cost, and the
// threads sleep in the condition variable (no polling) while nothing blocking is queued.
struct JobSystem::BlockingJobQueue
{
    std::mutex m_Mutex;
    std::condition_variable m_HasWork;
    Job* m_Ring = nullptr;  // m_Capacity records
    u32 m_Capacity = 0;
    u32 m_Head = 0;  // oldest queued job
    u32 m_QueuedCount = 0;
    bool m_ShouldQuit = false;  // under m_Mutex
    std::atomic<u64> m_ExecutedCount{ 0 };
};

// SubmitBackground's queue: a FIFO ring behind a mutex, taken only by workers that have nothing else to run and by a
// Wait on a counter with background jobs. A job here runs for at least hundreds of microseconds, so the lock is never
// the cost, and the deques stay as they are: a worker looks at this lane only once its ordinary pop has failed.
struct JobSystem::BackgroundJobQueue
{
    std::mutex m_Mutex;
    Job* m_Ring = nullptr;  // m_Capacity records
    u32 m_Capacity = 0;
    u32 m_Head = 0;  // oldest queued job; under m_Mutex
    u32 m_WorkerLimit = 1;
    std::atomic<u32> m_QueuedCount{ 0 };  // written under m_Mutex; idle workers read it without the lock
    std::atomic<u32> m_RunningCount{ 0 };  // workers inside TryRunBackgroundJob
    std::atomic<u64> m_ExecutedCount{ 0 };
};

// A push that finds its ring full puts the jobs that did not fit here, so no job runs before the rest of its batch is
// queued: running one on the submitter (the old way) hung when it waited for a later job of the same batch, which was
// not queued yet. reference engine's WorkerThreadPool queues instead of running inline too (core/object/worker_thread_pool.cpp).
// Unbounded and behind a mutex: it is used only when a ring of DEFAULT_QUEUE_CAPACITY is full, so the lock is never on
// the common path. Every thread takes from it (TryPopJob) right after its own deque, before stealing.
struct JobSystem::OverflowLane
{
    std::mutex m_Mutex;
    std::deque<Job> m_Jobs;  // FIFO; under m_Mutex
    std::atomic<u32> m_QueuedCount{ 0 };  // written under m_Mutex; read without the lock to skip an empty list
};

// Idle workers wait here. Shared by all workers; only touched when a worker goes to sleep or is woken, never on the
// hot submit / pop path (which only reads m_Sleepers and m_WakePending).
struct JobSystem::SleepState
{
    std::mutex m_Mutex;
    std::condition_variable m_ConditionVariable;
};

// Convenience overload: JobSystem(8) means 8 workers with default capacity and steal seed.
JobSystem::JobSystem(u32 workerThreadCount)
    : JobSystem(JobSystemDesc{ .m_WorkerThreadCount = workerThreadCount })
{
}

// Runs on the creating thread, which becomes thread 0 (it gets queue 0 but no std::thread: it is the caller itself).
JobSystem::JobSystem(const JobSystemDesc& desc)
{
    // Records written by one thread and read by another each own whole cache lines: two threads on one line cost 2.8
    // to 10 times a padded line (BENCHMARKS.md, "Per-thread records"). The checks live here because the types are
    // private to this class.
    static_assert(alignof(Queue) == CACHE_LINE_BYTES && sizeof(Queue) % CACHE_LINE_BYTES == 0);
    static_assert(alignof(ThreadStats) == CACHE_LINE_BYTES && sizeof(ThreadStats) % CACHE_LINE_BYTES == 0);
    static_assert(alignof(FiberThread) == CACHE_LINE_BYTES && sizeof(FiberThread) % CACHE_LINE_BYTES == 0);
    m_QueueCount = desc.m_WorkerThreadCount + 1;
    m_StealSeed = desc.m_StealSeed ? desc.m_StealSeed : 1;
    m_QueueType = desc.m_QueueType;
    m_WakeType = desc.m_WakeType;
    m_ParallelForType = desc.m_ParallelForType;
    m_WaitType = JOBS_HAS_FIBERS ? desc.m_WaitType : JobWaitType::HELP;  // no fiber backend: help (Fiber.h)
    m_FiberStackSize = desc.m_FiberStackSize;
    m_FibersPerThread = desc.m_FibersPerThread != 0 ? desc.m_FibersPerThread : 1;
    m_SystemId = g_NextSystemId.fetch_add(1, std::memory_order_relaxed);
    m_CreatorThreadId = std::this_thread::get_id();
    // Remember the creator in its thread slot, so OwnQueueIndex finds queue 0 without asking the OS for the thread id
    // on every submit and wait. Only an empty slot is taken: a worker of another system that creates this one keeps
    // its own identity there (it then goes through the thread-id comparison, which is correct, only slower).
    if (t_ThreadSlot.m_SystemId == 0)
    {
        t_ThreadSlot.m_SystemId = m_SystemId;
        t_ThreadSlot.m_Index = 0;
    }
    m_ScannedQueueCount = m_QueueCount + (m_QueueType == JobQueueType::CHASE_LEV_DEQUE ? 1 : 0);
    m_Queues = new Queue[m_QueueCount + 1];
    m_ThreadStats = new ThreadStats[m_QueueCount + 1];
    // Over-aligned new[] is C++17; this catches a toolchain or replaced operator new that ignores the alignment.
    CORE_ASSERT(reinterpret_cast<std::uintptr_t>(m_Queues) % CACHE_LINE_BYTES == 0);
    CORE_ASSERT(reinterpret_cast<std::uintptr_t>(m_ThreadStats) % CACHE_LINE_BYTES == 0);
    m_SleepState = new SleepState;
    const u32 capacity = RoundUpToPowerOfTwo(desc.m_QueueCapacity);
    if (m_QueueType == JobQueueType::SHARED_RING_BUFFER)
    {
        // One ring for everybody, SHARED_RING_CAPACITY_MULTIPLIER per-thread rings' worth: a single producer gets more room than its
        // own deque would give it, without 128 bytes x capacity x threads (16 MB at 28 threads) per system.
        const u32 cellCount = RoundUpToPowerOfTwo(capacity * SHARED_RING_CAPACITY_MULTIPLIER);
        m_SharedRing = new SharedRingBuffer;
        m_SharedRing->m_Cells = new RingCell[cellCount];
        m_SharedRing->m_IndexMask = cellCount - 1;
        for (u32 i = 0; i < cellCount; ++i)
        {
            m_SharedRing->m_Cells[i].m_Sequence.store(i, std::memory_order_relaxed);  // cell i is free for position i
        }
    }
    else
    {
        for (u32 i = 0; i < m_ScannedQueueCount; ++i)
        {
            if (IsLockedQueue(i))
            {
                m_Queues[i].m_Ring = new Job[capacity];
            }
            else
            {
                m_Queues[i].m_Slots = new JobSlot[capacity];
            }
            m_Queues[i].m_IndexMask = capacity - 1;
        }
    }
    if (m_WaitType == JobWaitType::SUSPEND_FIBER && desc.m_WorkerThreadCount != 0)
    {
        CreateFiberThreads();
    }
    m_ShouldRecordJobZones = desc.m_ShouldRecordJobZones;
    if (desc.m_WorkerThreadCount != 0)
    {
        m_OverflowLane = new OverflowLane;
    }
    if (desc.m_WorkerThreadCount != 0 && desc.m_BlockingThreadCount != 0)
    {
        m_BlockingLane = new BlockingJobQueue;
        m_BlockingLane->m_Capacity = desc.m_BlockingQueueCapacity != 0 ? desc.m_BlockingQueueCapacity : 1;
        m_BlockingLane->m_Ring = new Job[m_BlockingLane->m_Capacity];
    }
    if (desc.m_WorkerThreadCount != 0 && desc.m_BackgroundQueueCapacity != 0)
    {
        const u32 workerCount = desc.m_WorkerThreadCount;
        const u32 maxWorkers = workerCount > 1 ? workerCount - 1 : 1;
        const u32 shareWorkers = workerCount * DEFAULT_BACKGROUND_WORKER_PERCENT / 100;
        const u32 defaultLimit = shareWorkers < 1 ? 1 : (shareWorkers > maxWorkers ? maxWorkers : shareWorkers);
        m_BackgroundLane = new BackgroundJobQueue;
        m_BackgroundLane->m_Capacity = desc.m_BackgroundQueueCapacity;
        m_BackgroundLane->m_Ring = new Job[m_BackgroundLane->m_Capacity];
        m_BackgroundLane->m_WorkerLimit =
            desc.m_BackgroundWorkerLimit != 0 ? desc.m_BackgroundWorkerLimit : defaultLimit;
    }
    // Workers start last: every queue exists before anyone can steal.
    m_WorkerThreads.reserve(desc.m_WorkerThreadCount);
    for (u32 i = 0; i < desc.m_WorkerThreadCount; ++i)
    {
        m_WorkerThreads.emplace_back
        (
            [this, i, startCallback = desc.m_WorkerStartCallback, startUserData = desc.m_WorkerStartUserData]
            {
                NameJobThread("worker", i + 1);
                if (startCallback != nullptr)
                {
                    startCallback(startUserData, i + 1);
                }
                WorkerMain(i + 1);
            }
        );
    }
    if (m_BlockingLane != nullptr)
    {
        m_BlockingThreads.reserve(desc.m_BlockingThreadCount);
        for (u32 i = 0; i < desc.m_BlockingThreadCount; ++i)
        {
            // Scratch slots after the creator and the workers: m_QueueCount = workers + 1.
            const u32 scratchSlot = m_QueueCount + i;
            m_BlockingThreads.emplace_back
            (
                [this, scratchSlot, i]
                {
                    NameJobThread("blocking", i);
                    BlockingThreadMain(scratchSlot);
                }
            );
        }
    }
}

// Stops the workers and frees everything. Jobs still queued are dropped, never run: callers Wait() on their counters
// first. A worker that is in the middle of a job finishes it before it sees m_Quit.
// Order: workers first, blocking threads second. A running worker job may still call SubmitBlocking (a broken contract,
// which asserts), so the blocking lane must outlive every worker; freeing it first was a use after free. A running
// blocking job that submits normal jobs and waits needs no worker: Wait runs them on its own thread.
JobSystem::~JobSystem()
{
    m_ShouldQuit.store(true);
    if (m_WakeType == JobWakeType::WAIT_ON_ADDRESS)
    {
        // seq_cst after the quit store: a sleeper whose epoch read sees this bump also sees m_Quit (WorkerMain).
        m_WakeCounter.fetch_add(1);
        m_WakeCounter.notify_all();
    }
    else
    {
        // Taking the sleep mutex orders the quit store before any worker re-checks its predicate, so none can miss the
        // notify below and sleep through shutdown (the timeout would catch it anyway, this just makes it prompt).
        {
            std::lock_guard<std::mutex> lock(m_SleepState->m_Mutex);
        }
        m_SleepState->m_ConditionVariable.notify_all();
    }
    for (std::thread& thread : m_WorkerThreads)
    {
        thread.join();
    }
    StopBlockingLane();
    if (m_FiberThreads)
    {
        DestroyFiberThreads();
    }
    delete m_OverflowLane;  // after every thread joined; queued jobs are dropped like the ones in the rings
    m_OverflowLane = nullptr;
    if (m_BackgroundLane != nullptr)
    {
        delete[] m_BackgroundLane->m_Ring;  // after the workers joined; queued jobs are dropped like normal ones
        delete m_BackgroundLane;
    }
    if (t_ThreadSlot.m_SystemId == m_SystemId)
    {
        t_ThreadSlot.m_SystemId = 0;  // destroyed on its creator thread: free the slot for the next system
    }
    for (u32 i = 0; i <= m_QueueCount; ++i)
    {
        delete[] m_Queues[i].m_Ring;
        delete[] m_Queues[i].m_Slots;
    }
    if (m_SharedRing)
    {
        delete[] m_SharedRing->m_Cells;
        delete m_SharedRing;
    }
    delete[] m_Queues;
    delete[] m_ThreadStats;
    delete m_SleepState;
}

// Called by the destructor once the workers have joined. Queued blocking jobs are dropped, but their counters still
// count down: a running blocking job may wait on one of them, and its thread could then never be joined.
void JobSystem::StopBlockingLane()
{
    if (m_BlockingLane == nullptr)
    {
        return;
    }
    BlockingJobQueue& lane = *m_BlockingLane;
    std::deque<Counter*> droppedCounters;
    {
        std::lock_guard<std::mutex> lock(lane.m_Mutex);
        lane.m_ShouldQuit = true;
        for (u32 i = 0; i < lane.m_QueuedCount; ++i)
        {
            droppedCounters.push_back(lane.m_Ring[(lane.m_Head + i) % lane.m_Capacity].m_Counter);
        }
        lane.m_QueuedCount = 0;
    }
    lane.m_HasWork.notify_all();
    for (Counter* counter : droppedCounters)
    {
        CompleteJobCounter(counter);
    }
    for (std::thread& thread : m_BlockingThreads)
    {
        thread.join();
    }
    delete[] lane.m_Ring;
    delete m_BlockingLane;
    m_BlockingLane = nullptr;  // a late SubmitBlocking (a broken contract) then runs on its caller
}

// Queue index of the calling thread: its own index if it is a worker of this system, else 0 (shares the main queue).
u32 JobSystem::CurrentThreadIndex() const
{
    return t_ThreadSlot.m_SystemId == m_SystemId ? t_ThreadSlot.m_Index : 0;
}

// The creator and the workers keep their queue index; blocking threads were numbered when they started; a creator
// whose thread slot belongs to another system is still found by its thread id. Everyone else has no slot.
u32 JobSystem::CurrentScratchSlot() const
{
    if (t_ThreadSlot.m_SystemId == m_SystemId)
    {
        return t_ThreadSlot.m_Index;
    }
    if (t_BlockingThreadSlot.m_SystemId == m_SystemId)
    {
        return t_BlockingThreadSlot.m_ScratchSlot;
    }
    if (std::this_thread::get_id() == m_CreatorThreadId)
    {
        return 0;
    }
    return core::NO_SCRATCH_SLOT;
}

u32 JobSystem::ScratchSlotCount() const
{
    return ThreadCount() + static_cast<u32>(m_BlockingThreads.size());
}

// Called by the Submit template. Any thread may call it, including a job running on a worker (nested submit).
// The submitter always pushes onto its OWN queue, so the common push never contends with other threads' pushes.
void JobSystem::SubmitJob(const Job& job)
{
    if (m_WorkerThreads.empty())
    {
        // Inline mode: run here, in submission order. The counter was never incremented, so it still reads "done".
        Job copy = job;
        CallJobFunction(copy);
        m_ThreadStats[0].m_ExecutedCount.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    // One thread-local lookup for both questions: this is the hottest function in the system.
    const ThreadSlot& slot = t_ThreadSlot;
    if (slot.m_Isolation.m_SystemId == m_SystemId) [[unlikely]]
    {
        SubmitIsolatedJob(job);
        return;
    }
    // Increment BEFORE the job is visible to other threads: a fast thief could otherwise finish it and drive the
    // counter to zero while the submitter still believes work is outstanding.
    if (job.m_Counter)
    {
        job.m_Counter->m_PendingCount.fetch_add(1, std::memory_order_relaxed);
    }
    const u32 ownQueueIndex = slot.m_SystemId == m_SystemId ? slot.m_Index : OwnQueueIndex();
    bool wasPushed;
    if (IsLockedQueue(ownQueueIndex))
    {
        // The single-job form of PushJobs' locked path, written out: this is the hottest call in the system (fib
        // submits every job here), and the batch loop measurably slowed it.
        Queue& queue = m_Queues[ownQueueIndex];
        queue.m_Lock.Lock();
        wasPushed = queue.m_Tail - queue.m_Head <= queue.m_IndexMask;
        if (wasPushed)
        {
            queue.m_Ring[queue.m_Tail & queue.m_IndexMask] = job;
            ++queue.m_Tail;
            queue.m_JobCount.store(queue.m_Tail - queue.m_Head, std::memory_order_relaxed);
        }
        queue.m_Lock.Unlock();
    }
    else
    {
        wasPushed = PushJobs(ownQueueIndex, &job, 1) != 0;
    }
    if (!wasPushed)
    {
        // Not run here: the caller may submit, right after this, a job that this one waits for (see OverflowLane).
        PushOverflowJobs(ownQueueIndex, &job, 1);
    }
    WakeAfterPush();
}

// Called by user code (and by ParallelFor in EagerBatches mode). The same steps as SubmitJob, each paid once per batch.
void JobSystem::SubmitBatch(const Job* batch, u32 count)
{
    if (m_WorkerThreads.empty())
    {
        for (u32 i = 0; i < count; ++i)
        {
            Job copy = batch[i];
            CallJobFunction(copy);
        }
        m_ThreadStats[0].m_ExecutedCount.fetch_add(count, std::memory_order_relaxed);
        return;
    }
    if (t_ThreadSlot.m_Isolation.m_SystemId == m_SystemId)
    {
        for (u32 i = 0; i < count; ++i)
        {
            SubmitIsolatedJob(batch[i]);
        }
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
            counter->m_PendingCount.fetch_add(static_cast<i32>(end - i), std::memory_order_relaxed);
        }
        i = end;
    }
    const u32 self = OwnQueueIndex();
    const u32 pushedCount = PushJobs(self, batch, count);
    if (pushedCount != count)
    {
        // Ring full: the rest goes to the overflow list, so the whole batch is queued before any of it runs. A job of
        // the batch may wait for a later one (see OverflowLane).
        PushOverflowJobs(self, batch + pushedCount, count - pushedCount);
    }
    WakeAfterPush();
}

void JobSystem::PushOverflowJobs(u32 ownQueueIndex, const Job* batch, u32 count)
{
    OverflowLane& lane = *m_OverflowLane;
    {
        std::lock_guard<std::mutex> lock(lane.m_Mutex);
        lane.m_Jobs.insert(lane.m_Jobs.end(), batch, batch + count);
        // Before the caller's WakeAfterPush fence: a sleeper that checks after it sees the count (HasQueuedJobs).
        lane.m_QueuedCount.store(static_cast<u32>(lane.m_Jobs.size()), std::memory_order_relaxed);
    }
    m_ThreadStats[ownQueueIndex].m_QueueFullInlineCount.fetch_add(count, std::memory_order_relaxed);
}

bool JobSystem::TryPopOverflowJob(Job& job)
{
    if (m_OverflowLane == nullptr || m_OverflowLane->m_QueuedCount.load(std::memory_order_relaxed) == 0)
    {
        return false;
    }
    OverflowLane& lane = *m_OverflowLane;
    std::lock_guard<std::mutex> lock(lane.m_Mutex);
    if (lane.m_Jobs.empty())
    {
        return false;
    }
    job = lane.m_Jobs.front();
    lane.m_Jobs.pop_front();
    lane.m_QueuedCount.store(static_cast<u32>(lane.m_Jobs.size()), std::memory_order_relaxed);
    return true;
}

// The one place that knows how each queue kind stores a job. Returns how many of `batch` it queued (0 = full).
u32 JobSystem::PushJobs(u32 ownQueueIndex, const Job* batch, u32 count)
{
    if (m_QueueType == JobQueueType::SHARED_RING_BUFFER)
    {
        u32 pushed = 0;
        while (pushed < count && m_SharedRing->Push(batch[pushed]))
        {
            ++pushed;
        }
        return pushed;
    }
    Queue& queue = m_Queues[ownQueueIndex];
    if (!IsLockedQueue(ownQueueIndex))
    {
        return queue.ChaseLevPush(batch, count);
    }
    queue.m_Lock.Lock();
    const u32 space = queue.m_IndexMask + 1 - (queue.m_Tail - queue.m_Head);
    const u32 pushed = space < count ? space : count;
    for (u32 i = 0; i < pushed; ++i)
    {
        queue.m_Ring[(queue.m_Tail + i) & queue.m_IndexMask] = batch[i];
    }
    queue.m_Tail += pushed;
    queue.m_JobCount.store(queue.m_Tail - queue.m_Head, std::memory_order_relaxed);
    queue.m_Lock.Unlock();
    return pushed;
}

// Wake a sleeper only if one exists, so submit stays cheap when everyone is busy. The fence pairs with the one in
// WorkerMain (store-buffer pattern): either the sleeper sees our job, or we see the sleeper (and, in Futex mode, the
// cleared m_WakePending). The CondVar sleep timeout covers anything this reasoning misses.
void JobSystem::WakeAfterPush()
{
    std::atomic_thread_fence(std::memory_order_seq_cst);
    if (m_SleeperCount.load(std::memory_order_relaxed) != 0)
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
    if (!m_IsWakePending.load(std::memory_order_relaxed) && !m_IsWakePending.exchange(true, std::memory_order_acq_rel))
    {
        if (m_WakeType == JobWakeType::WAIT_ON_ADDRESS)
        {
            // release: a sleeper whose epoch read sees this bump also sees the job pushed before it.
            m_WakeCounter.fetch_add(1, std::memory_order_release);
            m_WakeCounter.notify_one();
        }
        else
        {
            m_SleepState->m_ConditionVariable.notify_one();
        }
    }
}

// See the declaration in JobSystem.h. get_id is only read for threads that are not workers, and only in ChaseLev mode.
u32 JobSystem::OwnQueueIndex() const
{
    if (t_ThreadSlot.m_SystemId == m_SystemId)
    {
        return t_ThreadSlot.m_Index;
    }
    if (m_QueueType != JobQueueType::CHASE_LEV_DEQUE)
    {
        return 0;
    }
    return std::this_thread::get_id() == m_CreatorThreadId ? 0 : m_QueueCount;
}

bool JobSystem::IsQueueEmpty(u32 index) const
{
    if (m_QueueType == JobQueueType::SHARED_RING_BUFFER)
    {
        return m_SharedRing->IsEmpty();
    }
    const Queue& queue = m_Queues[index];
    if (IsLockedQueue(index))
    {
        return queue.m_JobCount.load(std::memory_order_relaxed) == 0;
    }
    return queue.m_Bottom.load(std::memory_order_relaxed) <= queue.m_Top.load(std::memory_order_relaxed);
}

// Executes one job and retires it. Called by TryRunOne (workers, HelpOne), Wait (help) and SubmitJob (ring-full path).
void JobSystem::RunJob(u32 self, Job& job)
{
    if (IsCounterTaggedIsolated(job.m_Counter)) [[unlikely]]
    {
        RunIsolatedJob(self, job);
        return;
    }
    CallJobFunction(job);
    m_ThreadStats[self].m_ExecutedCount.fetch_add(1, std::memory_order_relaxed);
    CompleteJobCounter(job.m_Counter);
}

// Every job is a zone named after the job: in Tracy while it runs, and in the zone statistics while they collect.
// With nothing recording the check costs two loads. The statistics store the name pointer, not a copy: job names are
// string literals (Submit's contract).
// With fiber waits (SUSPEND_FIBER) a job can park in the middle of its zone while the thread runs other jobs, so zones
// on one thread stop nesting; Tracy requires nesting per thread, so then only the statistics time the job (they record
// a finished span and need no nesting).
void JobSystem::CallJobFunction(Job& job) const
{
    const bool isCollecting = profile::IsCollectingZoneStatistics();
    if (m_ShouldRecordJobZones && (isCollecting || profile::IsProfilerRunning()))
    {
        const char* name = job.m_Name != nullptr ? job.m_Name : "job";
        const u64 startMicroseconds = isCollecting ? profile::CurrentTimeMicroseconds() : 0;
        {
            const profile::TracyZone tracyZone(name, m_FiberThreads == nullptr);
            job.m_RunFunction(job.m_CapturedData);
        }
        if (startMicroseconds != 0)
        {
            profile::RecordZone(name, startMicroseconds, profile::CurrentTimeMicroseconds() - startMicroseconds);
        }
        return;
    }
    job.m_RunFunction(job.m_CapturedData);
}

void JobSystem::CompleteJobCounter(Counter* counter)
{
    // release: everything the job wrote happens-before a waiter that sees the counter at zero (IsCounterDone acquires).
    // acquire as well, for the fiber wait: the job that finds only the parked-waiter flag left must see the waiter.
    if (counter != nullptr)
    {
        const i32 previousCount = counter->m_PendingCount.fetch_sub(1, std::memory_order_acq_rel);
        if (previousCount == COUNTER_WAITER_BIT + 1)
        {
            ResumeParkedWaiter(*counter);
        }
    }
}

// ---- Blocking lane (SubmitBlocking) --------------------------------------------------------------------------------
// Long blocking work (a shader compiler child process, file IO) must not sit on a worker: the work-stealing pool has
// one worker per core, and a blocked worker is a core short jobs cannot use. Blocking jobs therefore go to a FIFO
// served by a few threads of their own (m_BlockingThreadCount). They count in the same Counter as normal jobs, so
// Wait and IsCounterDone need nothing new. A blocking job may Submit normal jobs; it is a foreign thread for the
// deques (OwnQueueIndex), and a Wait on it helps like any non-worker thread.
void JobSystem::SubmitBlockingJob(const Job& job)
{
    // m_ShouldQuit is set when destruction starts. Submitting then breaks the contract (wait on your counters first);
    // the job runs here instead of in a lane that is about to stop.
    const bool isShuttingDown = m_ShouldQuit.load(std::memory_order_relaxed);
    CORE_ASSERT_MESSAGE(!isShuttingDown, "SubmitBlocking while the JobSystem is being destroyed: Wait on your counters first");
    if (m_BlockingLane == nullptr || isShuttingDown)
    {
        // Inline mode or no blocking threads: run here, like an inline-mode Submit (the counter is never touched).
        Job copy = job;
        CallJobFunction(copy);
        m_ThreadStats[0].m_ExecutedCount.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    if (job.m_Counter)
    {
        job.m_Counter->m_PendingCount.fetch_add(1, std::memory_order_relaxed);  // before the job is visible
    }
    BlockingJobQueue& lane = *m_BlockingLane;
    {
        std::lock_guard<std::mutex> lock(lane.m_Mutex);
        if (lane.m_QueuedCount != lane.m_Capacity)
        {
            lane.m_Ring[(lane.m_Head + lane.m_QueuedCount) % lane.m_Capacity] = job;
            ++lane.m_QueuedCount;
            lane.m_HasWork.notify_one();  // under the lock: the woken thread cannot miss the job
            return;
        }
    }
    // Full: plenty of blocking work is queued already; running this one here is correct and bounds memory.
    Job copy = job;
    CallJobFunction(copy);
    lane.m_ExecutedCount.fetch_add(1, std::memory_order_relaxed);
    CompleteJobCounter(copy.m_Counter);
}

// ---- Background lane (SubmitBackground) ------------------------------------------------------------------------------
// The waiter of a frame-critical job must not be handed a long job. Marking the long job does what marking the short
// job cannot: a Wait whose job is already running on another thread would still help with anything queued. So
// help-while-wait sees only the ordinary deques, and the ordinary path pays nothing per job: the lane is read when a
// worker is about to idle, and by HasQueuedJobs on that same idle path.
void JobSystem::SubmitBackgroundJob(const Job& job)
{
    if (m_BackgroundLane == nullptr || t_ThreadSlot.m_Isolation.m_SystemId == m_SystemId)
    {
        // Inline mode, no lane, or inside a region (which must not depend on another thread): run here, like an
        // inline-mode Submit (the counter is never touched).
        Job copy = job;
        CallJobFunction(copy);
        m_ThreadStats[0].m_ExecutedCount.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    BackgroundJobQueue& lane = *m_BackgroundLane;
    bool wasQueued = false;
    {
        std::lock_guard<std::mutex> lock(lane.m_Mutex);
        const u32 queuedCount = lane.m_QueuedCount.load(std::memory_order_relaxed);
        if (queuedCount != lane.m_Capacity)
        {
            if (job.m_Counter)
            {
                job.m_Counter->m_PendingCount.fetch_add(1, std::memory_order_relaxed);  // before the job is visible
                job.m_Counter->m_BackgroundPendingCount.fetch_add(1, std::memory_order_relaxed);
            }
            lane.m_Ring[(lane.m_Head + queuedCount) % lane.m_Capacity] = job;
            lane.m_QueuedCount.store(queuedCount + 1, std::memory_order_relaxed);
            wasQueued = true;
        }
    }
    if (wasQueued)
    {
        WakeAfterPush();
        return;
    }
    // Full: plenty of background work is queued already; running this one here is correct and bounds memory.
    Job copy = job;
    CallJobFunction(copy);
    lane.m_ExecutedCount.fetch_add(1, std::memory_order_relaxed);
}

bool JobSystem::TryPopBackgroundJob(Job& job)
{
    BackgroundJobQueue& lane = *m_BackgroundLane;
    std::lock_guard<std::mutex> lock(lane.m_Mutex);
    const u32 queuedCount = lane.m_QueuedCount.load(std::memory_order_relaxed);
    if (queuedCount == 0)
    {
        return false;
    }
    job = lane.m_Ring[lane.m_Head];
    lane.m_Head = (lane.m_Head + 1) % lane.m_Capacity;
    lane.m_QueuedCount.store(queuedCount - 1, std::memory_order_relaxed);
    return true;
}

void JobSystem::RunBackgroundJob(Job& job)
{
    CallJobFunction(job);
    m_BackgroundLane->m_ExecutedCount.fetch_add(1, std::memory_order_relaxed);
    if (job.m_Counter)
    {
        // Before the counter can reach zero: the caller may destroy it as soon as it reads done.
        job.m_Counter->m_BackgroundPendingCount.fetch_sub(1, std::memory_order_relaxed);
    }
    CompleteJobCounter(job.m_Counter);
}

bool JobSystem::TryRunBackgroundJob()
{
    if (m_BackgroundLane == nullptr)
    {
        return false;
    }
    BackgroundJobQueue& lane = *m_BackgroundLane;
    if (lane.m_QueuedCount.load(std::memory_order_relaxed) == 0)
    {
        return false;
    }
    u32 runningCount = lane.m_RunningCount.load(std::memory_order_relaxed);
    do
    {
        if (runningCount >= lane.m_WorkerLimit)
        {
            return false;
        }
    } while (!lane.m_RunningCount.compare_exchange_weak(runningCount, runningCount + 1, std::memory_order_relaxed));
    Job job;
    const bool wasPopped = TryPopBackgroundJob(job);
    if (wasPopped)
    {
        RunBackgroundJob(job);
    }
    lane.m_RunningCount.fetch_sub(1, std::memory_order_relaxed);
    return wasPopped;
}

void JobSystem::BlockingThreadMain(u32 scratchSlot)
{
    t_BlockingThreadSlot.m_SystemId = m_SystemId;
    t_BlockingThreadSlot.m_ScratchSlot = scratchSlot;
    BlockingJobQueue& lane = *m_BlockingLane;
    for (;;)
    {
        Job job;
        {
            std::unique_lock<std::mutex> lock(lane.m_Mutex);
            lane.m_HasWork.wait
            (
                lock,
                [&lane]()
                {
                    return lane.m_ShouldQuit || lane.m_QueuedCount != 0;
                }
            );
            if (lane.m_ShouldQuit)
            {
                return;
            }
            job = lane.m_Ring[lane.m_Head];
            lane.m_Head = (lane.m_Head + 1) % lane.m_Capacity;
            --lane.m_QueuedCount;
        }
        CallJobFunction(job);
        lane.m_ExecutedCount.fetch_add(1, std::memory_order_relaxed);
        CompleteJobCounter(job.m_Counter);
    }
}

// Called by TryRunOne and Wait. Returns false when the own ring is empty and every victim was empty or busy.
// The unlocked m_Size peeks are only hints to skip empty queues cheaply; the real check repeats under the lock.
// The newest job of the calling thread's own deque (LIFO); never called in SharedRingBuffer mode, which has no own queue.
bool JobSystem::TryPopOwnJob(u32 self, Job& job)
{
    Queue& ownQueue = m_Queues[self];
    if (!IsLockedQueue(self))
    {
        return ownQueue.ChaseLevPop(job);
    }
    if (ownQueue.m_JobCount.load(std::memory_order_relaxed) == 0)
    {
        return false;
    }
    ownQueue.m_Lock.Lock();
    if (ownQueue.m_Tail != ownQueue.m_Head)
    {
        --ownQueue.m_Tail;
        job = ownQueue.m_Ring[ownQueue.m_Tail & ownQueue.m_IndexMask];
        ownQueue.m_JobCount.store(ownQueue.m_Tail - ownQueue.m_Head, std::memory_order_relaxed);
        ownQueue.m_Lock.Unlock();
        return true;
    }
    ownQueue.m_Lock.Unlock();
    return false;
}

bool JobSystem::TryPopJob(u32 self, Job& job)
{
    if (m_QueueType == JobQueueType::SHARED_RING_BUFFER)
    {
        return m_SharedRing->Pop(job) || TryPopOverflowJob(job);  // one queue for all: nothing to steal
    }
    if (TryPopOwnJob(self, job) || TryPopOverflowJob(job))
    {
        return true;
    }
    // Steal from the front of the others. The start victim is random per thread: with a fixed order (self+1, self+2..)
    // every idle thread hits the same neighbour first and they all pile onto one lock. try-lock: never wait on a busy
    // victim, move to the next; a thief that waits is not doing work either.
    if (m_ScannedQueueCount <= 1)
    {
        return false;
    }
    if (t_RandomState == 0)
    {
        t_RandomState = (m_StealSeed * 2654435761u + self) | 1u;
    }
    const u32 startVictimIndex = NextXorShift32(t_RandomState) % m_ScannedQueueCount;
    for (u32 k = 0; k < m_ScannedQueueCount; ++k)
    {
        const u32 victimIndex = (startVictimIndex + k) % m_ScannedQueueCount;
        if (victimIndex == self)
        {
            continue;
        }
        Queue& victim = m_Queues[victimIndex];
        if (!IsLockedQueue(victimIndex))
        {
            const StealResult result = victim.ChaseLevSteal(job);
            if (result == StealResult::STOLEN)
            {
                m_ThreadStats[self].m_StealCount.fetch_add(1, std::memory_order_relaxed);
                return true;
            }
            if (result == StealResult::LOST)
            {
                m_ThreadStats[self].m_FailedStealCount.fetch_add(1, std::memory_order_relaxed);
            }
            continue;
        }
        if (victim.m_JobCount.load(std::memory_order_relaxed) == 0)
        {
            continue;
        }
        if (!victim.m_Lock.TryLock())
        {
            m_ThreadStats[self].m_FailedStealCount.fetch_add(1, std::memory_order_relaxed);
            continue;
        }
        if (victim.m_Tail != victim.m_Head)
        {
            job = victim.m_Ring[victim.m_Head & victim.m_IndexMask];
            ++victim.m_Head;
            victim.m_JobCount.store(victim.m_Tail - victim.m_Head, std::memory_order_relaxed);
            victim.m_Lock.Unlock();
            m_ThreadStats[self].m_StealCount.fetch_add(1, std::memory_order_relaxed);
            return true;
        }
        victim.m_Lock.Unlock();
    }
    return false;
}

// Pop and run in one step (the worker loop and HelpOne use this; Wait splits it to place its trace zone).
bool JobSystem::TryRunOneJob(u32 self)
{
    Job job;
    if (!TryPopJob(self, job))
    {
        return false;
    }
    RunJob(self, job);
    return true;
}

// Closes a "wait (idle)" span if one is open; returns the new start time (none). By value so that Wait's start time
// stays in a register: taking its address in a lambda put it in memory on the path of every help.
static u64 RecordIdleSpan(u64 idleStartMicroseconds)
{
    if (idleStartMicroseconds != 0)
    {
        profile::RecordZone
        (
            "wait (idle)",
            idleStartMicroseconds,
            profile::CurrentTimeMicroseconds() - idleStartMicroseconds
        );
    }
    return 0;
}

// Public form of TryRunOne for the calling thread: lets a loop that waits on something else run queued jobs.
bool JobSystem::RunOneQueuedJob()
{
    const u32 self = OwnQueueIndex();
    if (t_ThreadSlot.m_Isolation.m_SystemId == m_SystemId)
    {
        Job job;
        if (!TryPopIsolatedJob(self, job))
        {
            return false;
        }
        RunJob(self, job);
        return true;
    }
    return TryRunOneJob(self);
}

// Help-while-wait. Why it never sleeps: the awaited jobs run on other threads and may finish any microsecond, and
// running any queued job (even an unrelated one) keeps this thread useful. That also makes nesting safe: a job that
// calls ParallelFor and waits keeps executing queued jobs, so the pool cannot deadlock with every thread waiting.
// Back-off when there is nothing to run: WAIT_SPINS_BEFORE_YIELD pause instructions, then a yield per iteration.
void JobSystem::Wait(Counter& counter)
{
    const ThreadSlot& slot = t_ThreadSlot;
    const bool isIsolated = slot.m_Isolation.m_SystemId == m_SystemId;
    // A region does not park: the thread would go on to run unrelated jobs on another fiber, and a parked lock holder
    // resumes only on this thread (IsolationScope), so one of those jobs waiting for that lock would deadlock it.
    // A wait on background jobs does not park either: if it runs inside a background job it holds a slot of the worker
    // limit, and with all slots parked like that nobody could take the jobs it waits for.
    if (m_FiberThreads != nullptr && !isIsolated && !IsCounterDone(counter) &&
        counter.m_BackgroundPendingCount.load(std::memory_order_relaxed) == 0)
    {
        FiberThread* fiberThread = CurrentFiberThread();
        if (fiberThread != nullptr && WaitBySuspending(*fiberThread, counter))
        {
            return;
        }
    }
    const u32 self = slot.m_SystemId == m_SystemId ? slot.m_Index : OwnQueueIndex();
    u32 spinCount = 0;
    u64 idleStartMicroseconds = 0;  // time with nothing to run shows up as "wait (idle)" in the trace
    Job job;
    while (!IsCounterDone(counter))
    {
        // Pop and run are split so the idle span closes *before* the job starts; otherwise the trace would show the
        // stolen job nested inside "wait (idle)".
        if (isIsolated ? TryPopIsolatedJob(self, job) : TryPopJob(self, job))
        {
            idleStartMicroseconds = RecordIdleSpan(idleStartMicroseconds);
            RunJob(self, job);  // help: any job, possibly unrelated to `counter`, shows nested in the trace
            spinCount = 0;
            continue;
        }
        // Only a wait that asked for background work runs it. No limit here: this thread is waiting for that work.
        if (!isIsolated && m_BackgroundLane != nullptr &&
            counter.m_BackgroundPendingCount.load(std::memory_order_relaxed) != 0 && TryPopBackgroundJob(job))
        {
            idleStartMicroseconds = RecordIdleSpan(idleStartMicroseconds);
            RunBackgroundJob(job);
            spinCount = 0;
            continue;
        }
        if (idleStartMicroseconds == 0 && profile::IsCollectingZoneStatistics())
        {
            idleStartMicroseconds = profile::CurrentTimeMicroseconds();
        }
        if (++spinCount < WAIT_SPINS_BEFORE_YIELD)
        {
            JOBS_CPU_PAUSE();
        }
        else
        {
            std::this_thread::yield();
        }
    }
    RecordIdleSpan(idleStartMicroseconds);
}

// ---- Isolation (IsolationScope) ---------------------------------------------------------------------------------------------
// A job that holds a lock and Waits may help with an unrelated job on the same thread, and that job may want the same
// lock. A region restricts what its Wait runs, without an id in the record. A thread that owns a Chase-Lev deque remembers
// m_Bottom when the region begins: everything it pops above that was submitted inside the region by this thread, and it
// never steals. A thief that takes a job of the region runs it in a region of its own (the tag on the counter), because
// otherwise its nested Wait could help with an unrelated job that blocks on the holder's lock while the holder waits
// for this job.
// A thread without a deque of its own has no bottom to remember (a foreign thread, or the JobQueueType variants that
// share queues): its region's jobs run where they were submitted. Serial, but the same guarantee.
IsolationRegion JobSystem::EnterIsolation()
{
    const IsolationRegion previous = t_ThreadSlot.m_Isolation;
    const u32 self = OwnQueueIndex();
    const bool canQueueJobs = !m_WorkerThreads.empty() && m_QueueType == JobQueueType::CHASE_LEV_DEQUE && !IsLockedQueue(self);
    t_ThreadSlot.m_Isolation = IsolationRegion{
        .m_SystemId = m_SystemId,
        .m_QueueBottomAtEntry = canQueueJobs ? m_Queues[self].m_Bottom.load(std::memory_order_relaxed) : 0,
        .m_CanQueueJobs = canQueueJobs,
    };
    return previous;
}

IsolationScope::IsolationScope(JobSystem& system)
    : m_PreviousRegion(system.EnterIsolation())
{
}

IsolationScope::~IsolationScope()
{
    t_ThreadSlot.m_Isolation = m_PreviousRegion;
}

void JobSystem::SubmitIsolatedJob(const Job& job)
{
    if (job.m_Counter != nullptr)
    {
        job.m_Counter->m_PendingCount.fetch_add(1, std::memory_order_relaxed);  // before the job is visible
    }
    const u32 self = OwnQueueIndex();
    Job tagged = job;
    tagged.m_Counter = TagCounterAsIsolated(job.m_Counter);
    if (!t_ThreadSlot.m_Isolation.m_CanQueueJobs)
    {
        RunJob(self, tagged);
        return;
    }
    if (PushJobs(self, &tagged, 1) == 0)
    {
        // Still run here, not in the overflow list: only this thread may take a job of its region (TryPopIsolatedJob
        // never looks at the list), and another thread may be blocked on the lock the region protects.
        RunJob(self, tagged);
        m_ThreadStats[self].m_QueueFullInlineCount.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    WakeAfterPush();
}

bool JobSystem::TryPopIsolatedJob(u32 self, Job& job)
{
    return t_ThreadSlot.m_Isolation.m_CanQueueJobs && m_Queues[self].ChaseLevPopAbove(t_ThreadSlot.m_Isolation.m_QueueBottomAtEntry, job);
}

void JobSystem::RunIsolatedJob(u32 self, Job& job)
{
    job.m_Counter = RemoveIsolatedTag(job.m_Counter);
    if (t_ThreadSlot.m_Isolation.m_SystemId == m_SystemId)
    {
        RunJob(self, job);  // already in a region of this system: the job's waits belong to that region
        return;
    }
    const IsolationRegion previous = EnterIsolation();
    RunJob(self, job);
    t_ThreadSlot.m_Isolation = previous;
}

// Approximate (relaxed, unlocked) answer. A false positive or negative only costs one extra poll or a short sleep,
// because sleeping is bounded by WORKER_SLEEP_TIMEOUT_MILLISECONDS and the fence pairing in SubmitJob / WorkerMain.
bool JobSystem::HasQueuedJobs() const
{
    // At the worker limit the lane is not work for this worker: counting it would keep idle workers polling forever.
    if (m_BackgroundLane != nullptr && m_BackgroundLane->m_QueuedCount.load(std::memory_order_relaxed) != 0 &&
        m_BackgroundLane->m_RunningCount.load(std::memory_order_relaxed) < m_BackgroundLane->m_WorkerLimit)
    {
        return true;
    }
    if (m_OverflowLane != nullptr && m_OverflowLane->m_QueuedCount.load(std::memory_order_relaxed) != 0)
    {
        return true;
    }
    if (m_QueueType == JobQueueType::SHARED_RING_BUFFER)
    {
        return !m_SharedRing->IsEmpty();
    }
    for (u32 i = 0; i < m_ScannedQueueCount; ++i)
    {
        if (!IsQueueEmpty(i))
        {
            return true;
        }
    }
    return false;
}

// Worker loop, three stages per iteration: (1) TryRunOne, (2) poll AnyQueued up to WORKER_IDLE_POLL_COUNT times (cheap
// wake-up for bursts), (3) sleep on the condition variable.
// Sleeper scheme: m_Sleepers is raised under the sleep mutex, then a seq_cst fence, then the queues are re-checked; the
// submitter does push, seq_cst fence, read m_Sleepers (store-buffer pattern), so either the worker sees the new job
// or the submitter sees the sleeper. The 2 ms timeout is the backstop for anything that reasoning misses.
// m_WakePending fix: SubmitJob used to notify_one for every job while any worker counted as asleep, so a burst of 64
// jobs made about 64 futex wake calls on the submitter (see README "Wake-up cost: burst latency and its fix").
// Now only the submit that flips the flag false -> true notifies; the woken worker (justWoke) passes the wake-up on if
// work is still queued, and both going to sleep and leaving the wait clear the flag so a stale one never mutes submits.
void JobSystem::WorkerMain(u32 threadIndex)
{
    t_ThreadSlot.m_SystemId = m_SystemId;
    t_ThreadSlot.m_Index = threadIndex;
    t_RandomState = (m_StealSeed ^ (threadIndex * 0x85ebca6bu)) | 1u;
#if JOBS_HAS_FIBERS
    if (m_FiberThreads != nullptr)
    {
        FiberThread& fiberThread = m_FiberThreads[threadIndex];
        fiberThread.m_ThreadFiber.m_Context = fiber::AcquireThreadFiber();
        if (fiberThread.m_ThreadFiber.m_Context != nullptr)
        {
            fiberThread.m_RunningFiber = &fiberThread.m_ThreadFiber;
            RunFiberLoop(fiberThread);  // returns on this thread's own fiber once m_ShouldQuit is set
            fiberThread.m_RunningFiber = nullptr;
            fiber::ReleaseThreadFiber(fiberThread.m_ThreadFiber.m_Context);
            fiberThread.m_ThreadFiber.m_Context = nullptr;
            return;
        }
        // The thread could not become a fiber: this worker helps while it waits, like JobWaitType::HELP.
    }
#endif
    bool hasJustWoken = false;  // the next job found is the first after a sleep: pass the wake-up on if work is queued
    while (!m_ShouldQuit.load(std::memory_order_acquire))
    {
        if (hasJustWoken)
        {
            hasJustWoken = false;
            WakeAnotherWorker();
        }
        if (TryRunOneJob(threadIndex))
        {
            continue;
        }
        if (TryRunBackgroundJob())
        {
            continue;
        }
        hasJustWoken = WaitForWork(true);
    }
}

void JobSystem::WakeAnotherWorker()
{
    if (HasQueuedJobs() && m_SleeperCount.load(std::memory_order_relaxed) != 0)
    {
        WakeOneSleeper();
    }
}

// Stages (2) and (3) of the worker loop: poll HasQueuedJobs up to WORKER_IDLE_POLL_COUNT times (cheap wake-up for
// bursts), then sleep. A worker with parked fibers passes canSleep = false and yields instead: the job that finishes
// a parked fiber's counter wakes nobody, so the owner has to keep looking at its ready stack.
bool JobSystem::WaitForWork(bool canSleep)
{
    for (u32 i = 0; i < WORKER_IDLE_POLL_COUNT; ++i)
    {
        JOBS_CPU_PAUSE();
        if (HasQueuedJobs())
        {
            return false;
        }
    }
    if (!canSleep)
    {
        std::this_thread::yield();
        return false;
    }
    if (m_WakeType == JobWakeType::WAIT_ON_ADDRESS)
    {
        // No mutex and no timeout: the epoch read before the queue check closes the gap a timeout would cover.
        // The submitter pushes, fences, then reads m_Sleepers and m_WakePending; we raise m_Sleepers, clear
        // m_WakePending, read the epoch, fence, then check the queues. Either we see the job, or the submitter sees
        // us and a cleared flag and bumps the epoch, and a bump after our read makes wait() return at once. If the
        // submitter instead sees a flag another submitter set after our clear, that submitter's bump comes later
        // still: either our epoch read is older (wait returns) or it saw the bump and with it that job (release /
        // acquire), so the queue check fails and we never wait.
        m_SleeperCount.fetch_add(1, std::memory_order_relaxed);
        m_IsWakePending.store(false, std::memory_order_relaxed);
        const u32 epoch = m_WakeCounter.load(std::memory_order_acquire);
        std::atomic_thread_fence(std::memory_order_seq_cst);  // pairs with the fence in WakeAfterPush
        if (!m_ShouldQuit.load(std::memory_order_relaxed) && !HasQueuedJobs())
        {
            m_WakeCounter.wait(epoch, std::memory_order_acquire);
        }
        m_SleeperCount.fetch_sub(1, std::memory_order_relaxed);
        m_IsWakePending.store(false, std::memory_order_relaxed);
        return true;
    }
    std::unique_lock<std::mutex> lock(m_SleepState->m_Mutex);
    m_SleeperCount.fetch_add(1, std::memory_order_relaxed);
    // A flag left set by a notification nobody consumed would silence later submits; going to sleep resets it.
    m_IsWakePending.store(false, std::memory_order_relaxed);
    std::atomic_thread_fence(std::memory_order_seq_cst);  // pairs with the fence in SubmitJob
    if (!m_ShouldQuit.load(std::memory_order_relaxed) && !HasQueuedJobs())
    {
        m_SleepState->m_ConditionVariable.wait_for
        (
            lock,
            std::chrono::milliseconds(WORKER_SLEEP_TIMEOUT_MILLISECONDS)
        );
    }
    m_SleeperCount.fetch_sub(1, std::memory_order_relaxed);
    m_IsWakePending.store(false, std::memory_order_relaxed);
    return true;
}

// ---- Fiber wait (JobWaitType::SUSPEND_FIBER) ------------------------------------------------------------------------
// Every thread of the system (the creator and each worker) gets a FiberThread: its own context as a fiber, plus a pool
// of fibers that run RunFiberLoop, the same loop as a worker (resume a ready fiber, else run a job, else idle).
// Wait inside a job: take a free fiber, leave the running one to be parked, switch. The fiber that now runs registers
// the parked one on the counter (FinishFiberSwitch), and the job that finishes the counter pushes it on its owner's
// ready stack (ResumeParkedWaiter). The owner's loop resumes it and releases the fiber it ran on to the pool.
// The handshake on the counter, so that exactly one side resumes the waiter and nobody touches the counter after:
//   waiter (after the switch): claim m_SuspendedWaiter (CAS null -> fiber), then add COUNTER_WAITER_BIT to the count
//     with a CAS that refuses a count of 0 (all done: resume the fiber at once) or one that has the flag already.
//   last job (RunJob): its decrement leaves exactly the flag (previous == flag + 1): take m_SuspendedWaiter, remove the
//     flag (the count reads 0 now), then push the fiber. Only the resumed waiter touches the counter after that push.
// Fibers never move between threads: a parked fiber is resumed only from its owner's ready stack. That keeps thread-
// local storage right (the compilers may cache a TLS address across the switch) at the price of a ready fiber waiting
// for its own thread to finish the job it is running.
#if JOBS_HAS_FIBERS
void JobSystem::CreateFiberThreads()
{
    m_FiberThreads = new FiberThread[m_QueueCount];
    for (u32 i = 0; i < m_QueueCount; ++i)
    {
        FiberThread& fiberThread = m_FiberThreads[i];
        fiberThread.m_System = this;
        fiberThread.m_ThreadIndex = i;
        fiberThread.m_ThreadFiber.m_Owner = &fiberThread;
        fiberThread.m_PooledFibers = new SuspendedFiber[m_FibersPerThread];
        fiberThread.m_FreeFibers = new SuspendedFiber*[m_FibersPerThread + 1];  // + the worker's own fiber
    }
    // The creator (thread 0) becomes a fiber now; workers convert themselves in WorkerMain.
    FiberThread& creator = m_FiberThreads[0];
    creator.m_ThreadFiber.m_Context = fiber::AcquireThreadFiber();
    creator.m_RunningFiber = creator.m_ThreadFiber.m_Context != nullptr ? &creator.m_ThreadFiber : nullptr;
}

// After the workers joined: every pooled fiber is parked in its loop or free, never running.
void JobSystem::DestroyFiberThreads()
{
    for (u32 i = 0; i < m_QueueCount; ++i)
    {
        FiberThread& fiberThread = m_FiberThreads[i];
        for (u32 k = 0; k < fiberThread.m_CreatedFiberCount; ++k)
        {
            fiber::DestroyFiberContext(fiberThread.m_PooledFibers[k].m_Context);
        }
        delete[] fiberThread.m_PooledFibers;
        delete[] fiberThread.m_FreeFibers;
    }
    FiberThread& creator = m_FiberThreads[0];
    if (creator.m_ThreadFiber.m_Context != nullptr)
    {
        // Converting back is only right on the creator thread; elsewhere the creator stays a fiber (Windows only).
        if (std::this_thread::get_id() == m_CreatorThreadId)
        {
            fiber::ReleaseThreadFiber(creator.m_ThreadFiber.m_Context);
        }
    }
    delete[] m_FiberThreads;
    m_FiberThreads = nullptr;
}

JobSystem::FiberThread* JobSystem::CurrentFiberThread() const
{
    u32 index = 0;
    if (t_ThreadSlot.m_SystemId == m_SystemId)
    {
        index = t_ThreadSlot.m_Index;
    }
    else if (std::this_thread::get_id() != m_CreatorThreadId)
    {
        return nullptr;  // a foreign thread: it has no fibers here and helps instead
    }
    FiberThread& fiberThread = m_FiberThreads[index];
    return fiberThread.m_RunningFiber != nullptr ? &fiberThread : nullptr;
}

// JobWaitType::SUSPEND_FIBER. First the jobs on top of this thread's own deque: in fork-join those are the waiter's
// own children, and running them here nests the stack only as deep as the recursion itself (a deque pops LIFO, so
// it never reaches an unrelated older job while a newer one is queued). Only when the own deque is empty does the
// fiber park, instead of stealing someone else's job onto this stack. Parking every time (no own pops) cost 2.2 to
// 2.4 times the help-while-wait time in fib(27). False: helping must take over.
bool JobSystem::WaitBySuspending(FiberThread& fiberThread, Counter& counter)
{
    const u32 self = fiberThread.m_ThreadIndex;
    Job job;
    while (!IsCounterDone(counter))
    {
        if (OWN_JOBS_BEFORE_PARKING && m_QueueType != JobQueueType::SHARED_RING_BUFFER && TryPopOwnJob(self, job))
        {
            RunJob(self, job);
            continue;
        }
        return WaitOnFiber(fiberThread, counter);
    }
    return true;
}

bool JobSystem::WaitOnFiber(FiberThread& fiberThread, Counter& counter)
{
    SuspendedFiber* next = AcquireFiber(fiberThread);
    if (next == nullptr)
    {
        return false;  // every fiber of this thread is parked: help on this stack instead
    }
    // A scratch scope rewinds its arena like a stack, but parked jobs resume in any order: a job run meanwhile on this
    // thread takes the same arena, and whichever scope ends first frees what the other still uses. Until scratch is
    // taken per fiber, a job closes its scratch scopes before it waits.
    CORE_ASSERT_MESSAGE(core::OpenScratchScopeCount() == 0, "a job parks with a core::ScratchScope open (SUSPEND_FIBER)");
    fiberThread.m_FiberToPark = fiberThread.m_RunningFiber;
    fiberThread.m_CounterToPark = &counter;
    SwitchThreadToFiber(fiberThread, next);
    // Resumed on the same thread. Normally the counter is done; it is not when another fiber had already parked on it
    // (one parked waiter per counter), and then the caller helps like JobWaitType::HELP.
    return IsCounterDone(counter);
}

void JobSystem::SwitchThreadToFiber(FiberThread& fiberThread, SuspendedFiber* to)
{
    SuspendedFiber* from = fiberThread.m_RunningFiber;
    fiberThread.m_RunningFiber = to;
    fiber::SwitchFiber(from->m_Context, to->m_Context);
    FinishFiberSwitch(fiberThread);
}

void JobSystem::FinishFiberSwitch(FiberThread& fiberThread)
{
    if (fiberThread.m_FiberToRelease != nullptr)
    {
        fiberThread.m_FreeFibers[fiberThread.m_FreeFiberCount++] = fiberThread.m_FiberToRelease;
        fiberThread.m_FiberToRelease = nullptr;
    }
    if (fiberThread.m_FiberToPark == nullptr)
    {
        return;
    }
    SuspendedFiber* parked = fiberThread.m_FiberToPark;
    Counter& counter = *fiberThread.m_CounterToPark;
    fiberThread.m_FiberToPark = nullptr;
    fiberThread.m_CounterToPark = nullptr;
    ++fiberThread.m_ParkedFiberCount;
    void* noWaiter = nullptr;
    bool isRegistered = false;
    if (counter.m_SuspendedWaiter.compare_exchange_strong(noWaiter, parked, std::memory_order_relaxed))
    {
        // release: the job whose decrement leaves only the flag (acquire) sees m_SuspendedWaiter set above.
        i32 count = counter.m_PendingCount.load(std::memory_order_relaxed);
        while (count != 0 && count < COUNTER_WAITER_BIT &&
               !counter.m_PendingCount.compare_exchange_weak
               (
                   count,
                   count + COUNTER_WAITER_BIT,
                   std::memory_order_acq_rel,
                   std::memory_order_relaxed
               ))
        {
        }
        isRegistered = count != 0 && count < COUNTER_WAITER_BIT;
        if (!isRegistered)
        {
            counter.m_SuspendedWaiter.store(nullptr, std::memory_order_relaxed);
        }
    }
    if (!isRegistered)
    {
        // Done already (or another fiber waits on this counter): ready at once, resumed by this thread's loop.
        std::atomic_thread_fence(std::memory_order_acquire);  // what the jobs wrote, for the resumed waiter
        parked->m_NextReady = fiberThread.m_ReadyList;
        fiberThread.m_ReadyList = parked;
    }
}

// Called by RunJob when its decrement left only the parked-waiter flag: this job finished the waiter's counter.
void JobSystem::ResumeParkedWaiter(Counter& counter)
{
    void* const waiterPointer = counter.m_SuspendedWaiter.exchange(nullptr, std::memory_order_relaxed);
    SuspendedFiber* waiter = static_cast<SuspendedFiber*>(waiterPointer);
    // release: the waiter that reads 0 after its resume sees every job's writes (they were acquired by our RMW).
    counter.m_PendingCount.fetch_sub(COUNTER_WAITER_BIT, std::memory_order_release);
    FiberThread& owner = *waiter->m_Owner;
    SuspendedFiber* head = owner.m_ReadyStack.load(std::memory_order_relaxed);
    do
    {
        waiter->m_NextReady = head;
    } while (!owner.m_ReadyStack.compare_exchange_weak
             (
                 head,
                 waiter,
                 std::memory_order_release,
                 std::memory_order_relaxed
             ));
}

bool JobSystem::ResumeReadyFiber(FiberThread& fiberThread)
{
    if (fiberThread.m_ReadyList == nullptr)
    {
        if (fiberThread.m_ReadyStack.load(std::memory_order_relaxed) == nullptr)
        {
            return false;
        }
        fiberThread.m_ReadyList = fiberThread.m_ReadyStack.exchange(nullptr, std::memory_order_acquire);
    }
    SuspendedFiber* next = fiberThread.m_ReadyList;
    fiberThread.m_ReadyList = next->m_NextReady;
    --fiberThread.m_ParkedFiberCount;
    fiberThread.m_FiberToRelease = fiberThread.m_RunningFiber;
    SwitchThreadToFiber(fiberThread, next);
    return true;
}

JobSystem::SuspendedFiber* JobSystem::AcquireFiber(FiberThread& fiberThread)
{
    if (fiberThread.m_FreeFiberCount != 0)
    {
        return fiberThread.m_FreeFibers[--fiberThread.m_FreeFiberCount];
    }
    if (fiberThread.m_CreatedFiberCount == m_FibersPerThread)
    {
        return nullptr;
    }
    SuspendedFiber& created = fiberThread.m_PooledFibers[fiberThread.m_CreatedFiberCount];
    created.m_Context = fiber::CreateFiberContext(m_FiberStackSize, FiberMain, &fiberThread);
    if (created.m_Context == nullptr)
    {
        return nullptr;
    }
    created.m_Owner = &fiberThread;
    ++fiberThread.m_CreatedFiberCount;
    return &created;
}

void JobSystem::FiberMain(void* fiberThreadPointer)
{
    FiberThread& fiberThread = *static_cast<FiberThread*>(fiberThreadPointer);
    fiberThread.m_System->FinishFiberSwitch(fiberThread);  // the switch that started this fiber
    fiberThread.m_System->RunFiberLoop(fiberThread);
}

// Runs on a worker's own fiber (from WorkerMain) and on every pooled fiber. A pooled fiber never leaves it: it is
// switched away from inside (parked in a job's Wait, or released in ResumeReadyFiber) and later continues here.
// Only a worker's own fiber returns, at shutdown, once nothing of this thread is parked.
void JobSystem::RunFiberLoop(FiberThread& fiberThread)
{
    const u32 threadIndex = fiberThread.m_ThreadIndex;
    const bool isWorker = threadIndex != 0;
    bool hasJustWoken = false;
    u32 spinCount = 0;
    for (;;)
    {
        if (ResumeReadyFiber(fiberThread))
        {
            continue;  // this fiber was released and has now been taken from the pool again
        }
        if (isWorker && fiberThread.m_ParkedFiberCount == 0 && m_ShouldQuit.load(std::memory_order_acquire))
        {
            if (fiberThread.m_RunningFiber == &fiberThread.m_ThreadFiber)
            {
                return;
            }
            // A pooled fiber: hand the thread back to its own fiber, which is free since nothing is parked.
            for (u32 i = 0; i < fiberThread.m_FreeFiberCount; ++i)
            {
                if (fiberThread.m_FreeFibers[i] == &fiberThread.m_ThreadFiber)
                {
                    fiberThread.m_FreeFibers[i] = fiberThread.m_FreeFibers[--fiberThread.m_FreeFiberCount];
                    break;
                }
            }
            fiberThread.m_FiberToRelease = fiberThread.m_RunningFiber;
            SwitchThreadToFiber(fiberThread, &fiberThread.m_ThreadFiber);
            continue;
        }
        if (hasJustWoken)
        {
            hasJustWoken = false;
            WakeAnotherWorker();
        }
        if (TryRunOneJob(threadIndex))
        {
            spinCount = 0;
            continue;
        }
        if (isWorker && TryRunBackgroundJob())
        {
            spinCount = 0;
            continue;
        }
        if (isWorker)
        {
            hasJustWoken = WaitForWork(fiberThread.m_ParkedFiberCount == 0);
        }
        else if (++spinCount < WAIT_SPINS_BEFORE_YIELD)
        {
            JOBS_CPU_PAUSE();  // the creator's loop runs only while its caller waits: back off like Wait
        }
        else
        {
            std::this_thread::yield();
        }
    }
}
#else
void JobSystem::CreateFiberThreads()
{
}

void JobSystem::DestroyFiberThreads()
{
}

JobSystem::FiberThread* JobSystem::CurrentFiberThread() const
{
    return nullptr;
}

bool JobSystem::WaitBySuspending(FiberThread&, Counter&)
{
    return false;
}

bool JobSystem::WaitOnFiber(FiberThread&, Counter&)
{
    return false;
}

void JobSystem::ResumeParkedWaiter(Counter&)
{
}
#endif

// Non-template body of ParallelFor (keeps the code out of every instantiation). Called with a type-erased chunk
// function and a pointer to the caller's lambda. Blocks until all chunks ran, so `ctx` and the local Counter stay alive
// for every job; that is the lifetime rule the Counter comment in JobSystem.h relies on.
void JobSystem::ParallelForErased(const char* name, u32 count, u32 minimumItemsPerJob, ChunkFunction function, void* context)
{
    {
        ThreadStats& callerStats = m_ThreadStats[CurrentThreadIndex()];
        callerStats.m_ParallelForCallCount.fetch_add(1, std::memory_order_relaxed);
        callerStats.m_ParallelForItemCount.fetch_add(count, std::memory_order_relaxed);
    }
    if (count == 0)
    {
        return;
    }
    // Clamped to [1, count]: 0 means 1, and a minimumItemsPerJob above the count is one chunk of `count` items.
    minimumItemsPerJob = minimumItemsPerJob == 0 ? 1 : (minimumItemsPerJob > count ? count : minimumItemsPerJob);
    const u32 chunkCount = ComputeChunkCount(count, minimumItemsPerJob);
    if (chunkCount == 1 || m_WorkerThreads.empty())
    {
        // Not worth a job: run the chunks here, in order (this is also the inline-mode path).
        for (u32 chunk = 0; chunk < chunkCount; ++chunk)
        {
            PROFILE_ZONE("jobs::ParallelFor chunk");
            const ChunkRange range = ComputeChunkRange(chunk, minimumItemsPerJob, count);
            function(context, range.m_Begin, range.m_End, chunk);
        }
        return;
    }
    if (m_ParallelForType == ParallelForType::LAZY_BINARY_SPLITTING)
    {
        Counter counter;
        const RangeJob task{
            .m_Name = name,
            .m_ChunkFunction = function,
            .m_Context = context,
            .m_Count = count,
            .m_MinimumItemsPerJob = minimumItemsPerJob,
            .m_Counter = &counter,
        };
        RunRange(&task, 0, chunkCount);
        Wait(counter);
        return;
    }
    Counter counter;
    if (m_ParallelForType == ParallelForType::ONE_JOB_PER_CHUNK_BATCHED)
    {
        Job batch[PARALLEL_FOR_BATCH_JOB_COUNT];
        u32 filledCount = 0;
        for (u32 chunk = 0; chunk < chunkCount; ++chunk)
        {
            const ChunkRange range = ComputeChunkRange(chunk, minimumItemsPerJob, count);
            const u32 begin = range.m_Begin;
            const u32 end = range.m_End;
            batch[filledCount++] = MakeJob
            (
                name,
                &counter,
                [function, context, begin, end, chunk]()
                {
                    PROFILE_ZONE("jobs::ParallelFor chunk");
                    function(context, begin, end, chunk);
                }
            );
            if (filledCount == PARALLEL_FOR_BATCH_JOB_COUNT || chunk + 1 == chunkCount)
            {
                SubmitBatch(batch, filledCount);
                filledCount = 0;
            }
        }
        Wait(counter);
        return;
    }
    for (u32 chunk = 0; chunk < chunkCount; ++chunk)
    {
        const ChunkRange range = ComputeChunkRange(chunk, minimumItemsPerJob, count);
        const u32 begin = range.m_Begin;
        const u32 end = range.m_End;
        // `fn` and `ctx` stay valid because this function does not return before Wait() below.
        Submit
        (
            name,
            &counter,
            [function, context, begin, end, chunk]()
            {
                PROFILE_ZONE("jobs::ParallelFor chunk");
                function(context, begin, end, chunk);
            }
        );
    }
    // The submitting thread works through its own chunks (at the back of its own queue) while it waits.
    Wait(counter);
}

// ParallelForType::LAZY_BINARY_SPLITTING (lazy binary splitting). Splitting only when our own queue is empty means a half is
// offered exactly when the previous one was taken, i.e. when some thread is idle; with every thread busy, a range
// runs its chunks back to back without creating jobs. Chunk indices and bounds are the same as in EagerChunks.
void JobSystem::RunRange(const RangeJob* task, u32 first, u32 last)
{
    const u32 self = OwnQueueIndex();
    while (first < last)
    {
        if (last - first > 1 && IsQueueEmpty(self))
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
        const ChunkRange range = ComputeChunkRange(first, task->m_MinimumItemsPerJob, task->m_Count);
        task->m_ChunkFunction(task->m_Context, range.m_Begin, range.m_End, first);
        ++first;
    }
}

// Sums the per-thread blocks. Relaxed reads, so a call made while jobs run is a snapshot, not a consistent cut.
JobStats JobSystem::Stats() const
{
    JobStats total;
    for (u32 i = 0; i <= m_QueueCount; ++i)
    {
        total.m_ExecutedCount += m_ThreadStats[i].m_ExecutedCount.load(std::memory_order_relaxed);
        total.m_StealCount += m_ThreadStats[i].m_StealCount.load(std::memory_order_relaxed);
        total.m_FailedStealCount += m_ThreadStats[i].m_FailedStealCount.load(std::memory_order_relaxed);
        total.m_QueueFullInlineCount += m_ThreadStats[i].m_QueueFullInlineCount.load(std::memory_order_relaxed);
        total.m_ParallelForCallCount += m_ThreadStats[i].m_ParallelForCallCount.load(std::memory_order_relaxed);
        total.m_ParallelForItemCount += m_ThreadStats[i].m_ParallelForItemCount.load(std::memory_order_relaxed);
    }
    if (m_BlockingLane != nullptr)
    {
        total.m_BlockingExecutedCount = m_BlockingLane->m_ExecutedCount.load(std::memory_order_relaxed);
        total.m_ExecutedCount += total.m_BlockingExecutedCount;
    }
    if (m_BackgroundLane != nullptr)
    {
        total.m_BackgroundExecutedCount = m_BackgroundLane->m_ExecutedCount.load(std::memory_order_relaxed);
        total.m_ExecutedCount += total.m_BackgroundExecutedCount;
    }
    return total;
}
}  // namespace jobs
