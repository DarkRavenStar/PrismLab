// Source/Jobs/JobSystem.cpp
// Work-stealing JobSystem: per-thread deques, random-victim stealing, help-while-wait, inline mode.
// The rows are in JobSystemTypes.h and the JobSystem record in JobSystem.h; this file is the free
//   functions that read and write them (the queue-row functions first, then the scheduler steps on the system).
//   The anonymous-namespace helpers: plain free functions and constants.
// The scheme, end to end:
//   Submit (SubmitJob): inline mode runs the job now. Otherwise the counter is incremented first, then the job is
//     pushed on the BACK of the calling thread's own deque. What a full deque cannot take goes to the overflow list.
//   Pop (TryPopJob): the owner takes from the back of its deque (LIFO), then tries to steal ONE job from the FRONT of
//     another deque (FIFO), starting at a random victim, so idle thieves do not pile onto one neighbour.
//   Wait: runs any job it can pop (help-while-wait), spins a little, then yields; it never sleeps.
//   Workers (WorkerMain): run jobs, poll the queue sizes for a while, then sleep. A submit wakes a sleeper only if one
//     exists, and at most one notification is in flight (m_IsWakePending).
// The defaults are CHASE_LEV_DEQUE + WAIT_ON_ADDRESS + LAZY_BINARY_SPLITTING + HELP (measured in Docs/Benchmarks/Jobs.md); every
// variant is picked per JobSystem through JobSystemDesc:
//   CHASE_LEV_DEQUE: the per-thread deque, lock-free. The owner's push is a slot write and one release store; its pop
//     takes one seq_cst fence and a CAS only for the last job; a thief takes one fence and one CAS on `top`.
//   SPIN_LOCKED_DEQUE: the same deque behind a test-and-set lock; thieves only try-lock (the baseline design).
//   SHARED_RING_BUFFER: no per-thread deques; every thread pushes to and pops from one bounded Vyukov MPMC ring (FIFO).
//   WAIT_ON_ADDRESS: sleepers wait on m_WakeCounter with std::atomic::wait; CONDITION_VARIABLE: a mutex and a 2 ms timeout.
//   LAZY_BINARY_SPLITTING: ParallelFor runs its range on the caller and gives away the upper half whenever the caller's
//     queue is empty (a thief took the last half), so a few jobs carry all chunks instead of one job per chunk.
//   ONE_JOB_PER_CHUNK_BATCHED: ParallelFor submits its per-chunk jobs through SubmitBatch, 64 at a time.
// Where the numbers are: Docs/Modules/Jobs.md ("Measurements", "Wake-up cost") and Docs/Benchmarks/Jobs.md.

#include "Jobs/JobSystem.h"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <mutex>
#include <new>
#include <string_view>
#include <thread>
#include <utility>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <process.h>
#else
#include <pthread.h>
#endif

#include "Fiber.h"

#include "Core/Assert.h"
#include "Core/MemoryContext.h"
#include "Core/StdAllocator.h"
#include "Jobs/JobSystemTypes.h"
#include "Platform/ThreadQos.h"
#include "Profile/Profile.h"

#if defined(_MSC_VER) && (defined(_M_X64) || defined(_M_IX86))
#include <intrin.h>
#define JOBS_CPU_PAUSE() _mm_pause() // tells the CPU this is a spin loop (saves power, frees the hyper-thread sibling)
#elif defined(__x86_64__) || defined(__i386__)
#define JOBS_CPU_PAUSE() __builtin_ia32_pause()
#elif defined(__aarch64__) || defined(__arm__)
#define JOBS_CPU_PAUSE() __asm__ __volatile__("yield")
#else
#define JOBS_CPU_PAUSE() ((void)0)
#endif

namespace
{
	// `count` rows from the system's allocator, each default-initialised as new T[count] would (rows hold atomics,
	// mutexes or threads). Null for a count of 0; logs and aborts when there is no memory.
	template <typename T>
	T* AllocateRows(core::Allocator allocator, u64 count)
	{
		if (count == 0)
		{
			return nullptr;
		}

		if (count > core::MAX_ALLOCATION_BYTES / sizeof(T))
		{
			core::ReportStdAllocatorOutOfMemory(core::MAX_ALLOCATION_BYTES);
		}

		T* rows = static_cast<T*>(core::Allocate(allocator, sizeof(T) * count, alignof(T)));

		if (rows == nullptr)
		{
			core::ReportStdAllocatorOutOfMemory(sizeof(T) * count);
		}

		for (u64 i = 0; i < count; ++i)
		{
			::new (static_cast<void*>(rows + i)) T;
		}

		return rows;
	}

	// Destroys and frees what AllocateRows returned for the same count.
	template <typename T>
	void FreeRows(core::Allocator allocator, T* rows, u64 count)
	{
		if (rows == nullptr)
		{
			return;
		}

		for (u64 i = 0; i < count; ++i)
		{
			rows[i].~T();
		}

		core::Free(allocator, rows, sizeof(T) * count, alignof(T));
	}

	// One record from the system's allocator, released with core::Destroy; logs and aborts when there is no memory.
	template <typename T, typename... Arguments>
	T* CreateRecord(core::Allocator allocator, Arguments&&... arguments)
	{
		T* record = core::Create<T>(allocator, std::forward<Arguments>(arguments)...);

		if (record == nullptr)
		{
			core::ReportStdAllocatorOutOfMemory(sizeof(T));
		}

		return record;
	}

	// Room for a job thread's name ("Job worker 27"); Linux keeps 15 bytes of it, which these names fit.
	constexpr std::size_t JOB_THREAD_NAME_CAPACITY = 32;

	// Names a job thread in the debugger and, when Tracy runs, in its timeline: "Job worker 3", "Job blocking 0".
	void NameJobThread(const char* role, u32 index)
	{
		char name[JOB_THREAD_NAME_CAPACITY];
		std::snprintf(name, sizeof(name), "Job %s %u", role, index);
		// Best effort: the name only helps a debugger, and an older Windows answers NOT_SUPPORTED.
		MARK_UNUSED(platform::SetCurrentThreadName(name));
		profile::SetThreadName(name);
	}

	// How many pause instructions a waiting thread burns before it starts yielding its time slice. Never sleeps: the
	// jobs it waits for are running on other threads and may finish any microsecond.
	constexpr u32 WAIT_SPINS_BEFORE_YIELD = 64;
	// An idle worker polls the queues this many times (cheap wake-up for bursts) before it sleeps.
	constexpr u32 WORKER_IDLE_POLL_COUNT = 256;
	// The sleep timeout bounds the cost of a missed notification (see SubmitJob); it is not the normal wake-up path.
	// JobWakeType::CONDITION_VARIABLE sleeps with it; WAIT_ON_ADDRESS has no timeout unless a wake backstop is set, which
	// moves the sleep onto the same mutex and condition variable with the backstop as its timeout (see SleepsOnFutex).
	constexpr u32 WORKER_SLEEP_TIMEOUT_MILLISECONDS = 2;
	// ParallelForType::ONE_JOB_PER_CHUNK_BATCHED: chunk jobs built on the stack per SubmitBatch call (64 records = 4 KB of stack).
	constexpr u32 PARALLEL_FOR_BATCH_JOB_COUNT = 64;
	// JobQueueType::SHARED_RING_BUFFER: the one ring holds this many per-thread capacities (see the constructor).
	constexpr u32 SHARED_RING_CAPACITY_MULTIPLIER = 4;

	// The benchmark-only methods (JOBS_ENABLE_VARIANTS) as questions about a system. Without the switch their enumerators do not
	// exist, so each answers false and the branches that serve them are constant-false code the compiler drops; CreateJobSystem
	// has already replaced any other value by the production method (see ProductionMethodOrRequested).
	// True when idle workers wait on the wake epoch (futex) with no timeout: the default. A wake backstop above 0 puts them on
	// the mutex and condition variable with a timeout instead, so no job nobody waits for stays queued past it.
	inline bool SleepsOnFutex(const jobs::JobSystem& system)
	{
		return system.m_WakeType == jobs::JobWakeType::WAIT_ON_ADDRESS && system.m_WakeBackstopMilliseconds == 0;
	}

	// How long a sleeping worker waits on the condition variable. The wake backstop sets it for WAIT_ON_ADDRESS only:
	// JobWakeType::CONDITION_VARIABLE keeps its own fixed timeout whatever the backstop says.
	inline u32 SleepTimeoutMilliseconds(const jobs::JobSystem& system)
	{
		const bool hasBackstop =
			system.m_WakeType == jobs::JobWakeType::WAIT_ON_ADDRESS && system.m_WakeBackstopMilliseconds != 0;

		return hasBackstop ? system.m_WakeBackstopMilliseconds : WORKER_SLEEP_TIMEOUT_MILLISECONDS;
	}

	inline bool UsesSharedRing(const jobs::JobSystem& system)
	{
#if JOBS_ENABLE_VARIANTS
		return system.m_QueueType == jobs::JobQueueType::SHARED_RING_BUFFER;
#else
		MARK_UNUSED(system);
		return false;
#endif
	}

	inline bool UsesSpinLockedDeques(const jobs::JobSystem& system)
	{
#if JOBS_ENABLE_VARIANTS
		return system.m_QueueType == jobs::JobQueueType::SPIN_LOCKED_DEQUE;
#else
		MARK_UNUSED(system);
		return false;
#endif
	}

	inline bool WaitsBySuspendingFibers(const jobs::JobSystem& system)
	{
#if JOBS_ENABLE_VARIANTS
		return system.m_WaitType == jobs::JobWaitType::SUSPEND_FIBER;
#else
		MARK_UNUSED(system);
		return false;
#endif
	}

	inline bool SubmitsChunksInBatches(const jobs::JobSystem& system)
	{
#if JOBS_ENABLE_VARIANTS
		return system.m_ParallelForType == jobs::ParallelForType::ONE_JOB_PER_CHUNK_BATCHED;
#else
		MARK_UNUSED(system);
		return false;
#endif
	}

	// A value the build does not offer (a cast integer, a JobPolicy made with another build's names) runs as the production
	// method instead of as an undefined state; with JOBS_ENABLE_VARIANTS every named value is kept.
	template <typename Type>
	Type ProductionMethodOrRequested(Type requested, Type production)
	{
#if JOBS_ENABLE_VARIANTS
		MARK_UNUSED(production);
		return requested;
#else
		MARK_UNUSED(requested);
		return production;
#endif
	}
#if JOBS_HAS_FIBERS
	// JobWaitType::SUSPEND_FIBER: a waiting fiber first runs the jobs on top of its own deque (see WaitBySuspending).
	constexpr bool OWN_JOBS_BEFORE_PARKING = true;
#endif

	// Thread 0 is whoever created the system (and any foreign thread); workers are 1..N. Both thread_locals below are
	// thread-wide, not per system, which is why ThreadSlot remembers which system set it.
	// The three thread_locals of this file (t_ThreadSlot, t_BlockingThreadSlot, t_RandomState) are deliberate, not
	// an omission (Docs/Modules/Jobs.md, "The record and its rows"): a thread's identity is per thread, SubmitJob and Wait
	// read it on every call, and one TLS read is the cheapest way to get it.
	// Which queue belongs to the current thread: workers of *this* system and its creator (index 0) are recorded here;
	// every other thread (a foreign thread, or a worker of a different JobSystem) misses and OwnQueueIndex decides.
	// The system is named by a unique id, not its address: a later system allocated at the same address must not
	// inherit a slot that a destroyed one left on some thread.
	// The IsolationScope region is here too, not in a thread_local of its own: SubmitJob and Wait read this block anyway, and a
	// second thread_local costs one more TLS lookup per submit and wait.
	struct ThreadSlot
	{
		u64 m_SystemId = 0;
		u32 m_Index = 0;
		// Places under the background worker limit held by the jobs on this stack; a parked fiber gives them back.
		u32 m_BackgroundPlaceCount = 0;
		// set by IsolationScope and by a thread that runs a job of a region (RunIsolatedJob)
		jobs::IsolationRegion m_Isolation;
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

#if JOBS_ENABLE_VARIANTS
	// Test hook (jobs::DropNextSleepNotifications): the sleep notifications still to be dropped, and how many were. Test builds
	// only; a production build has neither the rows nor the check in WakeOneSleeper.
	std::atomic<u32> g_SleepNotificationsToDrop{ 0 };
	std::atomic<u32> g_SleepNotificationsDropped{ 0 };

	// True when this notification is one the test asked to lose. Takes one from the count to drop.
	bool ShouldDropSleepNotification()
	{
		u32 toDrop = g_SleepNotificationsToDrop.load(std::memory_order_relaxed);

		while (toDrop != 0)
		{
			if (g_SleepNotificationsToDrop.compare_exchange_weak(toDrop, toDrop - 1, std::memory_order_relaxed))
			{
				g_SleepNotificationsDropped.fetch_add(1, std::memory_order_relaxed);

				return true;
			}
		}

		return false;
	}
#endif
	// Victim-choice state, per thread (not per system): a thread that is not a worker keeps one too, seeded on first use.
	thread_local u32 t_RandomState = 0;
	// A job submitted inside a region carries one bit, in the low bit of its counter pointer: the 64-byte record has no
	// free field. The bit tells a thief to run the job in a region of its own. It exists only between the push and RunJob.
	constexpr std::uintptr_t JOB_ISOLATED_COUNTER_BIT = 1;
	static_assert(alignof(jobs::Counter) > JOB_ISOLATED_COUNTER_BIT, "the low bit of a Counter pointer must be free");

	jobs::Counter* TagCounterAsIsolated(jobs::Counter* counter)
	{
		return reinterpret_cast<jobs::Counter*>(reinterpret_cast<std::uintptr_t>(counter) | JOB_ISOLATED_COUNTER_BIT);
	}

	jobs::Counter* RemoveIsolatedTag(jobs::Counter* counter)
	{
		return reinterpret_cast<jobs::Counter*>(reinterpret_cast<std::uintptr_t>(counter) & ~JOB_ISOLATED_COUNTER_BIT);
	}

	bool IsCounterTaggedIsolated(const jobs::Counter* counter)
	{
		return (reinterpret_cast<std::uintptr_t>(counter) & JOB_ISOLATED_COUNTER_BIT) != 0;
	}

	// Increments a counter's pending job count before jobs become visible to other threads. In asserted builds, checks
	// that the pending count stays below COUNTER_RESUMING_BIT (at most 2^29 - 1 pending jobs per counter); masking out
	// the flag bits allows jobs to be added while a fiber is parked on the counter.
	void AddPendingJobs(jobs::Counter& counter, i32 count)
	{
		const i32 previous = counter.m_PendingCount.fetch_add(count, std::memory_order_relaxed);
		const i32 pendingBefore = previous & (jobs::COUNTER_RESUMING_BIT - 1);
		CORE_ASSERT(count >= 0);
		CORE_ASSERT(pendingBefore < jobs::COUNTER_RESUMING_BIT - count);
		MARK_UNUSED(pendingBefore);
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
	// (the chunk count would wrap to 0). `minimumItemsPerJob` is at least 1.
	u32 ComputeChunkCount(u32 count, u32 minimumItemsPerJob)
	{
		return count / minimumItemsPerJob + (count % minimumItemsPerJob != 0 ? 1u : 0u);
	}

	// ParallelFor: the item range of chunk `chunkIndex`, computed in 64 bits because `begin + minimumItemsPerJob` wraps in 32 bits for
	// a large minimumItemsPerJob (end would come out below begin). Both bounds fit in u32 again: begin < count and end <= count.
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
} // namespace

namespace
{
	// ---- Queue rows (JobQueue, SharedRingBuffer in JobSystemTypes.h) ------------------------------------------------------
	// The functions that read and write one row. They take the row, not the system: each is the whole protocol of its
	// queue kind, and the system functions below pick which one runs.

	// QueueLock: test-and-set spin lock (or std::mutex under JOBS_MUTEX_QUEUES, for measuring).
	void LockQueue(jobs::QueueLock& lock) CORE_ACQUIRE(lock) CORE_NO_THREAD_SAFETY_ANALYSIS
	{
#if defined(JOBS_MUTEX_QUEUES)
		lock.m_Mutex.lock();
#else
		while (lock.m_LockedFlag.exchange(1, std::memory_order_acquire) != 0)
		{
			while (lock.m_LockedFlag.load(std::memory_order_relaxed) != 0)
			{
				JOBS_CPU_PAUSE();
			}
		}
#endif
	}

	bool TryLockQueue(jobs::QueueLock& lock) CORE_TRY_ACQUIRE(true, lock) CORE_NO_THREAD_SAFETY_ANALYSIS
	{
#if defined(JOBS_MUTEX_QUEUES)
		return lock.m_Mutex.try_lock();
#else
		const bool isUnlocked = lock.m_LockedFlag.load(std::memory_order_relaxed) == 0;

		if (!isUnlocked)
		{
			return false;
		}

		const bool isAcquired = lock.m_LockedFlag.exchange(1, std::memory_order_acquire) == 0;

		return isAcquired;
#endif
	}

	void UnlockQueue(jobs::QueueLock& lock) CORE_RELEASE(lock) CORE_NO_THREAD_SAFETY_ANALYSIS
	{
#if defined(JOBS_MUTEX_QUEUES)
		lock.m_Mutex.unlock();
#else
		lock.m_LockedFlag.store(0, std::memory_order_release);
#endif
	}

	// Each word goes straight between the job and the slot. Staging the words in a local array and copying it with one
	// memcpy makes MSVC write the array with eight 8-byte stores and read it back with four 16-byte loads, which cannot be
	// forwarded from the store buffer and stall until the stores retire (and the array adds a /GS stack cookie and keeps
	// the function out of line).
	void StoreSlot(jobs::JobSlot& slot, const jobs::Job& job)
	{
		const u8* bytes = reinterpret_cast<const u8*>(&job);

		for (u32 i = 0; i < jobs::JOB_WORD_COUNT; ++i)
		{
			u64 word;
			std::memcpy(&word, bytes + i * sizeof(u64), sizeof(u64));
			slot.m_Words[i].store(word, std::memory_order_relaxed);
		}
	}

	void LoadSlot(const jobs::JobSlot& slot, jobs::Job& job)
	{
		u8* bytes = reinterpret_cast<u8*>(&job);

		for (u32 i = 0; i < jobs::JOB_WORD_COUNT; ++i)
		{
			const u64 word = slot.m_Words[i].load(std::memory_order_relaxed);
			std::memcpy(bytes + i * sizeof(u64), &word, sizeof(u64));
		}
	}

	// What a Chase-Lev steal attempt found.
	enum class StealResult : u8
	{
		EMPTY,
		LOST, // another thief (or the owner popping the last job) won the CAS: a contention signal, like a busy lock
		STOLEN,
	};

	// Chase-Lev deque (Chase-Lev 2005 in the C11 form of Le et al. 2013). The owner's push is a slot write and one release
	// store; its pop takes one seq_cst fence and a CAS only for the last job; a thief takes one fence and one CAS on m_Top.
	// Owner only. Writes up to `count` jobs and publishes them with one release store; returns how many fit.
	u32 ChaseLevPush(jobs::JobQueue& queue, const jobs::Job* batch, u32 count)
	{
		const i64 bottom = queue.m_Bottom.load(std::memory_order_relaxed);
		// m_Top only grows, so the owner's last reading of it is a safe lower bound: it can only make the deque look fuller
		// than it is. Re-reading m_Top (a line every thief writes) on every push cost a cache miss per job.
		i64 freeSlotCount = static_cast<i64>(queue.m_IndexMask) + 1 - (bottom - queue.m_OwnerTop);

		if (freeSlotCount < static_cast<i64>(count))
		{
			// acquire: a slot freed by a steal may be rewritten only after the thief has finished reading it.
			queue.m_OwnerTop = queue.m_Top.load(std::memory_order_acquire);
			freeSlotCount = static_cast<i64>(queue.m_IndexMask) + 1 - (bottom - queue.m_OwnerTop);
		}

		const u32 pushedCount = freeSlotCount < static_cast<i64>(count) ? static_cast<u32>(freeSlotCount) : count;

		for (u32 i = 0; i < pushedCount; ++i)
		{
			StoreSlot(queue.m_Slots[static_cast<u64>(bottom + i) & queue.m_IndexMask], batch[i]);
		}

		if (pushedCount != 0)
		{
			// release: a thief that reads the new bottom (acquire) also sees the slot words written above.
			queue.m_Bottom.store(bottom + pushedCount, std::memory_order_release);
		}

		return pushedCount;
	}

	// Owner only. Takes the newest job (LIFO). Only the last job can be contested, and only it costs a CAS.
	bool ChaseLevPop(jobs::JobQueue& queue, jobs::Job& job)
	{
		// Cheap exit without the fence: m_Bottom is exact for its owner and a stale m_Top only looks fuller.
		if (queue.m_Bottom.load(std::memory_order_relaxed) <= queue.m_Top.load(std::memory_order_relaxed))
		{
			return false;
		}

		const i64 bottom = queue.m_Bottom.load(std::memory_order_relaxed) - 1;
		queue.m_Bottom.store(bottom, std::memory_order_relaxed);
		// The fence orders "claim bottom" before "read top" (store-load): either a thief sees the smaller bottom or we see
		// its larger top. This fence is the price of being lock-free; x86 has no cheaper store-load barrier.
		std::atomic_thread_fence(std::memory_order_seq_cst);
		i64 top = queue.m_Top.load(std::memory_order_relaxed);

		if (top > bottom)
		{
			// was empty: undo the claim
			queue.m_Bottom.store(bottom + 1, std::memory_order_relaxed);

			return false;
		}

		LoadSlot(queue.m_Slots[static_cast<u64>(bottom) & queue.m_IndexMask], job);

		if (top != bottom)
		{
			return true; // more than one job was left: no thief can reach this one
		}

		// The last job: race the thieves for it with the same CAS they use, then leave the deque empty either way.
		const bool hasWonRace =
			queue.m_Top.compare_exchange_strong(top, top + 1, std::memory_order_seq_cst, std::memory_order_relaxed);

		queue.m_Bottom.store(bottom + 1, std::memory_order_relaxed);

		return hasWonRace;
	}

	// Owner only. ChaseLevPop that leaves everything below `watermark` (the bottom when a region began) in the deque.
	// m_Bottom is exact for its owner, so one relaxed load decides.
	bool ChaseLevPopAbove(jobs::JobQueue& queue, i64 watermark, jobs::Job& job)
	{
		if (queue.m_Bottom.load(std::memory_order_relaxed) <= watermark)
		{
			return false;
		}

		return ChaseLevPop(queue, job);
	}

	// Any thread but the owner. Takes the oldest job (FIFO).
	StealResult ChaseLevSteal(jobs::JobQueue& queue, jobs::Job& job)
	{
		// Cheap exit without the fence when the deque looks empty (the common case for an idle thief scanning).
		if (queue.m_Bottom.load(std::memory_order_relaxed) <= queue.m_Top.load(std::memory_order_relaxed))
		{
			return StealResult::EMPTY;
		}

		i64 top = queue.m_Top.load(std::memory_order_acquire);
		// Pairs with the fence in ChaseLevPop: read top before bottom, as seen by the owner.
		std::atomic_thread_fence(std::memory_order_seq_cst);
		const i64 bottom = queue.m_Bottom.load(std::memory_order_acquire);

		if (top >= bottom)
		{
			return StealResult::EMPTY;
		}

		// Read first, claim second; a failed CAS means the copy may be torn and is discarded (see JobSlot).
		LoadSlot(queue.m_Slots[static_cast<u64>(top) & queue.m_IndexMask], job);

		if (!queue.m_Top.compare_exchange_strong(top, top + 1, std::memory_order_seq_cst, std::memory_order_relaxed))
		{
			return StealResult::LOST;
		}

		return StealResult::STOLEN;
	}

	// JobQueueType::SHARED_RING_BUFFER: Dmitry Vyukov's bounded MPMC queue (see RingCell for the sequence numbers).
	bool PushToSharedRing(jobs::SharedRingBuffer& ring, const jobs::Job& job)
	{
		u64 position = ring.m_EnqueuePosition.load(std::memory_order_relaxed);

		for (;;)
		{
			jobs::RingCell& cell = ring.m_Cells[position & ring.m_IndexMask];
			const u64 sequence = cell.m_Sequence.load(std::memory_order_acquire);
			const i64 difference = static_cast<i64>(sequence - position);

			if (difference < 0)
			{
				return false; // the cell still holds a job from one lap ago: the ring is full
			}

			if (difference > 0)
			{
				position = ring.m_EnqueuePosition.load(std::memory_order_relaxed);

				continue;
			}

			// compare_exchange_weak reloads `position` on failure: another producer took this position, try the next.
			const bool isPositionTaken =
				ring.m_EnqueuePosition.compare_exchange_weak(position, position + 1, std::memory_order_relaxed);

			if (!isPositionTaken)
			{
				continue;
			}

			// the cell is ours alone until the release below hands it to a consumer
			cell.m_Job = job;
			cell.m_Sequence.store(position + 1, std::memory_order_release);

			return true;
		}
	}

	// Pushes `batch` in order and stops at the first job the ring refuses; returns how many it took.
	u32 PushBatchToSharedRing(jobs::SharedRingBuffer& ring, const jobs::Job* batch, u32 count)
	{
		u32 pushed = 0;

		while (pushed < count)
		{
			const bool isPushed = PushToSharedRing(ring, batch[pushed]);

			if (!isPushed)
			{
				break;
			}

			++pushed;
		}

		return pushed;
	}

	bool PopFromSharedRing(jobs::SharedRingBuffer& ring, jobs::Job& job)
	{
		u64 position = ring.m_DequeuePosition.load(std::memory_order_relaxed);

		for (;;)
		{
			jobs::RingCell& cell = ring.m_Cells[position & ring.m_IndexMask];
			const u64 sequence = cell.m_Sequence.load(std::memory_order_acquire);
			const i64 difference = static_cast<i64>(sequence - (position + 1));

			if (difference < 0)
			{
				// not filled yet: empty (or a producer is between its CAS and its release)
				return false;
			}

			if (difference > 0)
			{
				position = ring.m_DequeuePosition.load(std::memory_order_relaxed);

				continue;
			}

			const bool isPositionTaken =
				ring.m_DequeuePosition.compare_exchange_weak(position, position + 1, std::memory_order_relaxed);

			if (!isPositionTaken)
			{
				continue;
			}

			job = cell.m_Job;
			// Free the cell for the producer one lap later.
			cell.m_Sequence.store(position + ring.m_IndexMask + 1, std::memory_order_release);

			return true;
		}
	}

	bool IsSharedRingEmpty(const jobs::SharedRingBuffer& ring)
	{
		const u64 enqueuePosition = ring.m_EnqueuePosition.load(std::memory_order_relaxed);
		const u64 dequeuePosition = ring.m_DequeuePosition.load(std::memory_order_relaxed);

		return enqueuePosition == dequeuePosition;
	}

} // namespace

namespace jobs
{
	// Records written by one thread and read by another each own whole cache lines: two threads on one line cost 2.8 to 10
	// times a padded line (Docs/Benchmarks/Jobs.md, "Per-thread records").
	static_assert(alignof(jobs::JobQueue) == CACHE_LINE_BYTES && sizeof(jobs::JobQueue) % CACHE_LINE_BYTES == 0);
	static_assert(alignof(JobThreadStats) == CACHE_LINE_BYTES &&
		sizeof(JobThreadStats) % CACHE_LINE_BYTES == 0);
	static_assert(alignof(FiberThread) == CACHE_LINE_BYTES && sizeof(FiberThread) % CACHE_LINE_BYTES == 0);

	// ---- The scheduler steps ----------------------------------------------------------------------------------------------
	// Free functions on the JobSystem record. The public ones are declared in JobSystem.h; these are the internal steps,
	// declared here because they call each other in both directions.

	// True when queue `index` uses the spin-locked ring code (every queue in SPIN_LOCKED_DEQUE mode, else the foreign queue).
	inline bool IsLockedQueue(const jobs::JobSystem& system, u32 index)
	{
		const bool isSpinLocked = UsesSpinLockedDeques(system);

		return isSpinLocked || index == system.m_QueueCount;
	}

	// The destructor's second half: stops the blocking threads after the workers have joined.
	void StopBlockingLane(jobs::JobSystem& system);
	// A full ring: queues the jobs that did not fit in the overflow list (any thread takes them, see TryPopJob).
	void PushOverflowJobs(jobs::JobSystem& system, u32 ownQueueIndex, const jobs::Job* batch, u32 count);
	// The oldest job of the overflow list, if any.
	bool TryPopOverflowJob(jobs::JobSystem& system, jobs::Job& job);
	// Pushes up to `count` jobs on queue `ownQueueIndex` in one publish; returns how many fit (the caller queues the rest
	// in the overflow list).
	u32 PushJobs(jobs::JobSystem& system, u32 ownQueueIndex, const jobs::Job* batch, u32 count);
	// Wakes a sleeper if one exists (after the fence that pairs with the sleeping side, see WakeAfterPush).
	void WakeAfterPush(jobs::JobSystem& system);
	// Notifies one sleeper unless a notification is already in flight (m_IsWakePending).
	void WakeOneSleeper(jobs::JobSystem& system);
	// The queue the calling thread pushes to: its worker index, 0 for the creating thread, and in CHASE_LEV_DEQUE mode the
	// extra locked queue m_QueueCount for any other thread (a Chase-Lev deque allows only one owner).
	u32 OwnQueueIndex(const jobs::JobSystem& system);
	// Approximate, unlocked: is queue `index` empty? (index m_QueueCount is the foreign-thread queue in CHASE_LEV_DEQUE mode)
	bool IsQueueEmpty(const jobs::JobSystem& system, u32 index);
	// Runs the job, then decrements its counter with release semantics (what the job wrote becomes visible to Wait).
	void RunJob(jobs::JobSystem& system, u32 self, jobs::Job& job);
	// Calls the job's function, inside a profile zone named after the job while Source/Profile captures.
	void CallJobFunction(const jobs::JobSystem& system, jobs::Job& job);
	// The end of every job: one less pending in its counter (release), resuming a parked fiber waiter if this was the last
	// job (see COUNTER_WAITER_BIT).
	void CompleteJobCounter(jobs::Counter* counter);
	// The oldest background job, if any.
	bool TryPopBackgroundJob(jobs::JobSystem& system, jobs::Job& job);
	// Counts one acquisition of the background lane's mutex (call it under the lock).
	void CountBackgroundLock(BackgroundJobQueue& lane);
	void RunBackgroundJob(jobs::JobSystem& system, jobs::Job& job);
	// A worker with nothing else to run takes one, within the worker limit; false when none was run.
	bool TryRunBackgroundJob(jobs::JobSystem& system);
	// The loop of one blocking thread: take the oldest blocking job, run it, until the system is destroyed.
	// `scratchSlot` is what CurrentScratchSlot returns on this thread.
	void BlockingThreadMain(jobs::JobSystem& system, u32 scratchSlot);
	// Own queue from the back first (LIFO), then the overflow list, then one job from the front of another thread's queue
	// (FIFO steal).
	bool TryPopJob(jobs::JobSystem& system, u32 self, jobs::Job& job);
	bool TryPopOwnJob(jobs::JobSystem& system, u32 self, jobs::Job& job);
	bool TryRunOneJob(jobs::JobSystem& system, u32 self);
	// IsolationScope: Submit inside a region (the job is tagged, or runs here when this thread has no deque of its own).
	void SubmitIsolatedJob(jobs::JobSystem& system, const jobs::Job& job);
	// IsolationScope: the newest job this thread submitted inside its current region; never another thread's.
	bool TryPopIsolatedJob(jobs::JobSystem& system, u32 self, jobs::Job& job);
	// RunJob for a job submitted inside a region: runs it in a region, so its own waits stay isolated too.
	void RunIsolatedJob(jobs::JobSystem& system, u32 self, jobs::Job& job);
	// The worker loop: run, poll, then sleep (see the sleeper scheme above WorkerMain).
	void WorkerMain(jobs::JobSystem& system, u32 threadIndex);
	// Lock-free approximate check of every queue size; idle workers use it to decide whether to sleep.
	bool HasQueuedJobs(const jobs::JobSystem& system);
	// The idle part of the worker loop: poll the queues, then sleep unless `canSleep` is false. Returns true when the
	// worker slept (the caller then passes the wake-up on).
	bool WaitForWork(jobs::JobSystem& system, bool canSleep);
	// After a sleep: wake the next sleeper if work is still queued (the chained wake-up, see WakeOneSleeper).
	void WakeAnotherWorker(jobs::JobSystem& system);
	void CreateFiberThreads(jobs::JobSystem& system);
	void DestroyFiberThreads(jobs::JobSystem& system);
#if JOBS_HAS_FIBERS && defined(PRISMLAB_ADDRESS_SANITIZER_BUILD)
	void RetirePooledFibers(jobs::JobSystem& system, FiberThread& fiberThread);
#endif
	// JobWaitType::SUSPEND_FIBER. The calling thread's fiber state: the creator's or a worker's, null for other threads.
	FiberThread* CurrentFiberThread(const jobs::JobSystem& system);
	// Runs own-deque jobs, then parks; false when the caller must help instead (see WaitBySuspending).
	bool WaitBySuspending(jobs::JobSystem& system, FiberThread& fiberThread, jobs::Counter& counter);
	// Parks the running fiber until `counter` is done; false when no fiber was free (the caller helps instead).
	bool WaitOnFiber(jobs::JobSystem& system, FiberThread& fiberThread, jobs::Counter& counter);
	// The scheduler loop every pooled fiber and every worker's own fiber runs (see "Fiber wait" below).
	void RunFiberLoop(jobs::JobSystem& system, FiberThread& fiberThread);
	// Switches this thread to `to`, then finishes what the fiber that switched back to us left to do.
	void SwitchThreadToFiber(jobs::JobSystem& system, FiberThread& fiberThread, SuspendedFiber* to);
	void FinishFiberSwitch(jobs::JobSystem& system, FiberThread& fiberThread);
	// Resumes the oldest ready parked fiber of this thread, releasing the running one to the pool; false if none.
	bool ResumeReadyFiber(jobs::JobSystem& system, FiberThread& fiberThread);
	// For a loop that helps instead of parking (RunOneQueuedJob, Wait's help loop): puts the running fiber behind this
	// thread's ready fibers, switches to the first of them and returns once the running fiber was resumed. False when
	// nothing is ready or switching is not allowed here (no fiber, an IsolationScope region, a ScratchScope open).
	bool YieldToReadyFiber(jobs::JobSystem& system);
	// A fiber from the pool, created on demand up to m_FibersPerThread; null when all exist and none is free.
	SuspendedFiber* AcquireFiber(jobs::JobSystem& system, FiberThread& fiberThread);
	void FiberMain(void* fiberThread);
	// Called by CompleteJobCounter when its decrement left only the parked-waiter flag and it added the resuming flag:
	// takes the waiter, removes both flags and pushes the waiter on its owner's ready stack.
	void ResumeParkedWaiter(jobs::Counter& counter);
	// ParallelForType::LAZY_BINARY_SPLITTING: runs chunks [first, last) of `task`, giving away upper halves while idle
	// threads could take them.
	void RunRange(const RangeJob* task, u32 first, u32 last);

	struct JobThread
	{
#if defined(_WIN32)
		HANDLE m_Thread = nullptr;
#else
		pthread_t m_Thread{};
#endif
		JobSystem* m_System = nullptr;
		u32 m_Index = 0;
		u32 m_NameIndex = 0;
		WorkerStartCallback m_Callback = nullptr;
		void* m_UserData = nullptr;
		bool m_IsBlocking = false;
	};

#if defined(_WIN32)
	u32 __stdcall JobThreadEntry(void* argument)
#else
	void* JobThreadEntry(void* argument)
#endif
	{
		JobThread& thread = *static_cast<JobThread*>(argument);
		NameJobThread(thread.m_IsBlocking ? "blocking" : "worker", thread.m_NameIndex);

		if (thread.m_Callback != nullptr)
		{
			thread.m_Callback(thread.m_UserData, thread.m_Index);
		}

		if (thread.m_IsBlocking)
		{
			BlockingThreadMain(*thread.m_System, thread.m_Index);
		}
		else
		{
			WorkerMain(*thread.m_System, thread.m_Index);
		}
#if defined(_WIN32)
		return 0;
#else
		return nullptr;
#endif
	}

	// Abort rather than unwind while previously started threads still use the system.
	void StartThreadOrAbort(JobThread& thread)
	{
#if defined(_WIN32)
		thread.m_Thread = reinterpret_cast<HANDLE>
		(
			_beginthreadex(nullptr, JOB_THREAD_STACK_BYTES, JobThreadEntry, &thread, STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr)
		);

		const bool isStarted = thread.m_Thread != nullptr;
#else
		pthread_attr_t attributes;
		const bool isInitialized = pthread_attr_init(&attributes) == 0;

		if (!isInitialized)
		{
			std::abort();
		}

		const bool isStackSizeSet = pthread_attr_setstacksize(&attributes, JOB_THREAD_STACK_BYTES) == 0;

		if (!isStackSizeSet)
		{
			std::abort();
		}

		const bool isStarted = pthread_create(&thread.m_Thread, &attributes, JobThreadEntry, &thread) == 0;
		pthread_attr_destroy(&attributes);
#endif
		if (!isStarted)
		{
			std::abort();
		}
	}

	void JoinThreadOrAbort(JobThread& thread)
	{
#if defined(_WIN32)
		const bool isJoined = WaitForSingleObject(thread.m_Thread, INFINITE) == WAIT_OBJECT_0;
		const bool isClosed = CloseHandle(thread.m_Thread) != 0;

		if (!isClosed)
		{
			std::abort();
		}
#else
		const bool isJoined = pthread_join(thread.m_Thread, nullptr) == 0;
#endif
		if (!isJoined)
		{
			std::abort();
		}
	}

	jobs::JobSystem::JobSystem(const JobSystemDesc& desc)
	{
		CreateJobSystem(*this, desc);
	}

	jobs::JobSystem::JobSystem(u32 workerThreadCount)
	{
		CreateJobSystem(*this, JobSystemDesc{ .m_WorkerThreadCount = workerThreadCount });
	}

	jobs::JobSystem::~JobSystem()
	{
		DestroyJobSystem(*this);
	}

	// The scalar settings of a new system, and the creator's thread slot. The first part of CreateJobSystem.
	static void ConfigureJobSystem(jobs::JobSystem& system, const JobSystemDesc& desc)
	{
		system.m_Allocator = desc.m_Allocator;
		system.m_QueueCount = desc.m_WorkerThreadCount + 1;
		system.m_StealSeed = desc.m_StealSeed ? desc.m_StealSeed : 1;
		system.m_QueueType = ProductionMethodOrRequested(desc.m_QueueType, jobs::JobQueueType::CHASE_LEV_DEQUE);

		system.m_WakeType = ProductionMethodOrRequested(desc.m_WakeType, jobs::JobWakeType::WAIT_ON_ADDRESS);
		system.m_WakeBackstopMilliseconds = std::min(desc.m_WakeBackstopMilliseconds, jobs::MAXIMUM_WAKE_BACKSTOP_MILLISECONDS);

		system.m_ParallelForType =
			ProductionMethodOrRequested(desc.m_ParallelForType, jobs::ParallelForType::LAZY_BINARY_SPLITTING);

		// No fiber backend: help (Fiber.h).
		system.m_WaitType =
			JOBS_HAS_FIBERS ? ProductionMethodOrRequested(desc.m_WaitType, jobs::JobWaitType::HELP) : jobs::JobWaitType::HELP;
		system.m_FiberStackSize = desc.m_FiberStackSize;
		system.m_FibersPerThread = desc.m_FibersPerThread != 0 ? desc.m_FibersPerThread : 1;
		system.m_SystemId = g_NextSystemId.fetch_add(1, std::memory_order_relaxed);
		system.m_CreatorThreadId = std::this_thread::get_id();

		// Remember the creator in its thread slot, so OwnQueueIndex finds queue 0 without asking the OS for the thread id
		// on every submit and wait. Only an empty slot is taken: a worker of another system that creates this one keeps
		// its own identity there (it then goes through the thread-id comparison, which is correct, only slower).
		if (t_ThreadSlot.m_SystemId == 0)
		{
			t_ThreadSlot.m_SystemId = system.m_SystemId;
			t_ThreadSlot.m_Index = 0;
		}

		system.m_ScannedQueueCount = system.m_QueueCount + (system.m_QueueType == jobs::JobQueueType::CHASE_LEV_DEQUE ? 1 : 0);
	}

	// One ring for everybody (UsesSharedRing): the cells all start free.
	static void AllocateSharedRing(jobs::JobSystem& system, const core::Allocator& allocator, u32 capacity)
	{
		// One ring for everybody, SHARED_RING_CAPACITY_MULTIPLIER per-thread rings' worth: a single producer gets more room than its
		// own deque would give it, without 128 bytes x capacity x threads (16 MB at 28 threads) per system.
		const u32 cellCount = RoundUpToPowerOfTwo(capacity * SHARED_RING_CAPACITY_MULTIPLIER);
		system.m_SharedRing = CreateRecord<jobs::SharedRingBuffer>(allocator);
		system.m_SharedRing->m_Cells = AllocateRows<jobs::RingCell>(allocator, cellCount);
		system.m_SharedRing->m_IndexMask = cellCount - 1;

		for (u32 i = 0; i < cellCount; ++i)
		{
			// cell i is free for position i
			system.m_SharedRing->m_Cells[i].m_Sequence.store(i, std::memory_order_relaxed);
		}
	}

	// The per-queue rings, or the per-queue slots of a lock-free queue.
	// Not analysed: this runs inside CreateJobSystem before any worker thread exists, so the rings are set with no lock held.
	static void AllocateQueueStorage(jobs::JobSystem& system, const core::Allocator& allocator, u32 capacity)
		CORE_NO_THREAD_SAFETY_ANALYSIS
	{
		for (u32 i = 0; i < system.m_ScannedQueueCount; ++i)
		{
			if (IsLockedQueue(system, i))
			{
				system.m_Queues[i].m_Ring = AllocateRows<jobs::Job>(allocator, capacity);
			}
			else
			{
				system.m_Queues[i].m_Slots = AllocateRows<jobs::JobSlot>(allocator, capacity);
			}

			system.m_Queues[i].m_IndexMask = capacity - 1;
		}
	}

	// The queue rows and the sleep state, then the storage the queue type needs.
	static void AllocateQueues(jobs::JobSystem& system, const JobSystemDesc& desc, const core::Allocator& allocator)
	{
		system.m_Queues = AllocateRows<jobs::JobQueue>(allocator, system.m_QueueCount + 1);
		system.m_ThreadStats = AllocateRows<JobThreadStats>(allocator, system.m_QueueCount + 1);
		// This catches an allocator that ignores the alignment of the rows.
		CORE_ASSERT(reinterpret_cast<std::uintptr_t>(system.m_Queues) % CACHE_LINE_BYTES == 0);
		CORE_ASSERT(reinterpret_cast<std::uintptr_t>(system.m_ThreadStats) % CACHE_LINE_BYTES == 0);
		system.m_SleepState = CreateRecord<SleepState>(allocator);
		const u32 capacity = RoundUpToPowerOfTwo(std::min(desc.m_QueueCapacity, MAXIMUM_QUEUE_CAPACITY));

		if (UsesSharedRing(system))
		{
			AllocateSharedRing(system, allocator, capacity);
		}
		else
		{
			AllocateQueueStorage(system, allocator, capacity);
		}
	}

	// The overflow, blocking and background lanes. Only a system with worker threads has them.
	// Not analysed: this runs inside CreateJobSystem before any worker or blocking thread exists, so the lanes' rings are set
	// with no lock held.
	static void CreateLanes(
		jobs::JobSystem& system,
		const JobSystemDesc& desc,
		const core::Allocator& allocator,
		u32 blockingThreadCount
	) CORE_NO_THREAD_SAFETY_ANALYSIS
	{
		system.m_ShouldRecordJobZones = desc.m_ShouldRecordJobZones;

		if (desc.m_WorkerThreadCount != 0)
		{
			system.m_OverflowLane = CreateRecord<OverflowLane>(allocator, allocator);
		}

		const u32 blockingQueueCapacity = std::min(desc.m_BlockingQueueCapacity, MAXIMUM_LANE_QUEUE_CAPACITY);

		const u32 backgroundQueueCapacity = std::min(desc.m_BackgroundQueueCapacity, MAXIMUM_LANE_QUEUE_CAPACITY);

		if (desc.m_WorkerThreadCount != 0 && blockingThreadCount != 0)
		{
			system.m_BlockingLane = CreateRecord<BlockingJobQueue>(allocator);
			system.m_BlockingLane->m_Capacity = blockingQueueCapacity != 0 ? blockingQueueCapacity : 1;
			system.m_BlockingLane->m_Ring = AllocateRows<jobs::Job>(allocator, system.m_BlockingLane->m_Capacity);
		}

		if (desc.m_WorkerThreadCount != 0 && backgroundQueueCapacity != 0)
		{
			const u32 workerCount = desc.m_WorkerThreadCount;
			const u32 maxWorkers = workerCount > 1 ? workerCount - 1 : 1;
			const u32 shareWorkers = workerCount * DEFAULT_BACKGROUND_WORKER_PERCENT / 100;
			// maxWorkers is at least 1
			const u32 defaultLimit = std::clamp(shareWorkers, 1u, maxWorkers);

			system.m_BackgroundLane = CreateRecord<BackgroundJobQueue>(allocator);
			system.m_BackgroundLane->m_Capacity = backgroundQueueCapacity;
			system.m_BackgroundLane->m_Ring = AllocateRows<jobs::Job>(allocator, system.m_BackgroundLane->m_Capacity);

			system.m_BackgroundLane->m_WorkerLimit =
				desc.m_BackgroundWorkerLimit != 0 ? desc.m_BackgroundWorkerLimit : defaultLimit;
		}
	}

	// Both tables and counts exist before any thread reads them.
	static void StartWorkerThreads(
		jobs::JobSystem& system,
		const JobSystemDesc& desc,
		const core::Allocator& allocator,
		u32 blockingThreadCount
	)
	{
		system.m_WorkerThreads = AllocateRows<JobThread>(allocator, desc.m_WorkerThreadCount);
		system.m_WorkerThreadCount = desc.m_WorkerThreadCount;
		const u32 startedBlockingThreadCount = system.m_BlockingLane != nullptr ? blockingThreadCount : 0;
		system.m_BlockingThreads = AllocateRows<JobThread>(allocator, startedBlockingThreadCount);
		system.m_BlockingThreadCount = startedBlockingThreadCount;

		for (u32 i = 0; i < system.m_WorkerThreadCount; ++i)
		{
			JobThread& thread = system.m_WorkerThreads[i];
			thread.m_System = &system;
			thread.m_Index = i + 1;
			thread.m_NameIndex = thread.m_Index;
			thread.m_Callback = desc.m_WorkerStartCallback;
			thread.m_UserData = desc.m_WorkerStartUserData;
			StartThreadOrAbort(thread);
		}
	}

	static void StartBlockingThreads(jobs::JobSystem& system, const JobSystemDesc& desc)
	{
		for (u32 i = 0; i < system.m_BlockingThreadCount; ++i)
		{
			JobThread& thread = system.m_BlockingThreads[i];
			thread.m_System = &system;
			// Scratch slots follow the creator and the workers.
			thread.m_Index = system.m_QueueCount + i;
			thread.m_NameIndex = i;
			thread.m_Callback = desc.m_BlockingThreadStartCallback;
			thread.m_UserData = desc.m_BlockingThreadStartUserData;
			thread.m_IsBlocking = true;
			StartThreadOrAbort(thread);
		}
	}

	// The creating thread becomes thread 0 and keeps queue 0.
	void CreateJobSystem(jobs::JobSystem& system, const JobSystemDesc& desc)
	{
		CORE_ASSERT_MESSAGE(system.m_QueueCount == 0, "CreateJobSystem on a system that is running: DestroyJobSystem it first");

		ConfigureJobSystem(system, desc);
		const core::Allocator allocator = system.m_Allocator;
		AllocateQueues(system, desc, allocator);

		const bool isFiberWait = WaitsBySuspendingFibers(system);

		if (isFiberWait && desc.m_WorkerThreadCount != 0)
		{
			CreateFiberThreads(system);
		}

		// A desc built by hand can ask for more than the policy parser accepts: lower it instead of aborting on the
		// allocation.
		const u32 blockingThreadCount = std::min(desc.m_BlockingThreadCount, MAXIMUM_BLOCKING_THREAD_COUNT);

		CreateLanes(system, desc, allocator, blockingThreadCount);
		StartWorkerThreads(system, desc, allocator, blockingThreadCount);
		StartBlockingThreads(system, desc);
	}

#if JOBS_ENABLE_VARIANTS
	void DropNextSleepNotifications(u32 count)
	{
		g_SleepNotificationsDropped.store(0, std::memory_order_relaxed);
		g_SleepNotificationsToDrop.store(count, std::memory_order_relaxed);
	}

	u32 DroppedSleepNotificationCount()
	{
		return g_SleepNotificationsDropped.load(std::memory_order_relaxed);
	}
#endif
} // namespace jobs

namespace
{
	// The first part of DestroyJobSystem: raises m_ShouldQuit, wakes every sleeping worker and joins them all.
	void WakeAndJoinWorkers(jobs::JobSystem& system)
	{
		system.m_ShouldQuit.store(true);

		if (SleepsOnFutex(system))
		{
			// seq_cst after the quit store: a sleeper whose epoch read sees this bump also sees m_Quit (WorkerMain).
			system.m_WakeCounter.fetch_add(1);
			system.m_WakeCounter.notify_all();
		}
		else
		{
			// Taking the sleep mutex orders the quit store before any worker re-checks its predicate, so none can miss the
			// notify below and sleep through shutdown (the timeout would catch it anyway, this just makes it prompt).
			{
				core::MutexLock lock(system.m_SleepState->m_Mutex);
			}
			system.m_SleepState->m_ConditionVariable.notify_all();
		}

		for (u32 i = 0; i < system.m_WorkerThreadCount; ++i)
		{
			jobs::JoinThreadOrAbort(system.m_WorkerThreads[i]);
		}
	}
} // namespace

namespace jobs
{

	// Stops the workers and frees everything. Jobs still queued are dropped, never run: callers Wait() on their counters
	// first. A worker that is in the middle of a job finishes it before it sees m_Quit.
	// Order: workers first, blocking threads second. A running worker job may still call SubmitBlocking (a broken contract,
	// which asserts), so the blocking lane must outlive every worker; freeing it first would be a use after free. A running
	// blocking job that submits normal jobs and waits needs no worker: Wait runs them on its own thread.
	// Not analysed: the rings are freed after every worker has joined, so no thread can take a queue lock or a lane mutex.
	void DestroyJobSystem(jobs::JobSystem& system) CORE_NO_THREAD_SAFETY_ANALYSIS
	{
		if (system.m_QueueCount == 0)
		{
			return; // never created, or destroyed already
		}

		WakeAndJoinWorkers(system);
		StopBlockingLane(system);

		if (system.m_FiberThreads)
		{
			DestroyFiberThreads(system);
		}

		const core::Allocator allocator = system.m_Allocator;
		// after every thread joined; queued jobs are dropped like the ones in the rings
		core::Destroy(allocator, system.m_OverflowLane);
		system.m_OverflowLane = nullptr;

		if (system.m_BackgroundLane != nullptr)
		{
			// after the workers joined; queued jobs are dropped like normal ones
			FreeRows(allocator, system.m_BackgroundLane->m_Ring, system.m_BackgroundLane->m_Capacity);

			core::Destroy(allocator, system.m_BackgroundLane);
		}

		if (t_ThreadSlot.m_SystemId == system.m_SystemId)
		{
			// destroyed on its creator thread: free the slot for the next system
			t_ThreadSlot.m_SystemId = 0;
		}

		for (u32 i = 0; i <= system.m_QueueCount; ++i)
		{
			const u64 capacity = static_cast<u64>(system.m_Queues[i].m_IndexMask) + 1;
			FreeRows(allocator, system.m_Queues[i].m_Ring, capacity);
			FreeRows(allocator, system.m_Queues[i].m_Slots, capacity);
		}

		if (system.m_SharedRing)
		{
			FreeRows(allocator, system.m_SharedRing->m_Cells, system.m_SharedRing->m_IndexMask + 1);
			core::Destroy(allocator, system.m_SharedRing);
		}

		FreeRows(allocator, system.m_Queues, system.m_QueueCount + 1);
		FreeRows(allocator, system.m_ThreadStats, system.m_QueueCount + 1);
		core::Destroy(allocator, system.m_SleepState);
		FreeRows(allocator, system.m_WorkerThreads, system.m_WorkerThreadCount);
		FreeRows(allocator, system.m_BlockingThreads, system.m_BlockingThreadCount);
		// Back to the empty record a default-constructed JobSystem is, so CreateJobSystem may run on it again.
		system.m_WorkerThreads = nullptr;
		system.m_BlockingThreads = nullptr;
		system.m_WorkerThreadCount = 0;
		system.m_BlockingThreadCount = 0;
		system.m_Allocator = core::Allocator{};
		system.m_Queues = nullptr;
		system.m_ThreadStats = nullptr;
		system.m_SharedRing = nullptr;
		system.m_SleepState = nullptr;
		system.m_BackgroundLane = nullptr;
		system.m_QueueCount = 0;
		system.m_ScannedQueueCount = 0;
		system.m_SystemId = 0;
		system.m_ShouldQuit.store(false, std::memory_order_relaxed);
		system.m_SleeperCount.store(0, std::memory_order_relaxed);
		system.m_IsWakePending.store(false, std::memory_order_relaxed);
	}

	// Called by DestroyJobSystem once the workers have joined. Queued blocking jobs are dropped, but their counters still
	// count down: a running blocking job may wait on one of them, and its thread could then never be joined.
	void StopBlockingLane(jobs::JobSystem& system)
	{
		if (system.m_BlockingLane == nullptr)
		{
			return;
		}

		BlockingJobQueue& lane = *system.m_BlockingLane;
		core::StdVector<jobs::Counter*> droppedCounters{ core::StdAllocator<jobs::Counter*>(system.m_Allocator
			) };

		{
			core::MutexLock lock(lane.m_Mutex);
			lane.m_ShouldQuit = true;

			for (u32 i = 0; i < lane.m_QueuedCount; ++i)
			{
				droppedCounters.push_back(lane.m_Ring[(lane.m_Head + i) % lane.m_Capacity].m_Counter);
			}

			lane.m_QueuedCount = 0;
		}
		lane.m_HasWork.notify_all();

		for (jobs::Counter* counter : droppedCounters)
		{
			CompleteJobCounter(counter);
		}

		for (u32 i = 0; i < system.m_BlockingThreadCount; ++i)
		{
			JoinThreadOrAbort(system.m_BlockingThreads[i]);
		}

		{
			// The blocking threads have joined, so this lock is free; it only tells the analysis what the ring is guarded by.
			core::MutexLock lock(lane.m_Mutex);
			FreeRows(system.m_Allocator, lane.m_Ring, lane.m_Capacity);
		}

		core::Destroy(system.m_Allocator, system.m_BlockingLane);
		// a late SubmitBlocking (a broken contract) then runs on its caller
		system.m_BlockingLane = nullptr;
	}

	// Queue index of the calling thread: its own index if it is a worker of this system, else 0 (shares the main queue).
	u32 CurrentThreadIndex(const jobs::JobSystem& system)
	{
		return t_ThreadSlot.m_SystemId == system.m_SystemId ? t_ThreadSlot.m_Index : 0;
	}

	// The creator and the workers keep their queue index; blocking threads were numbered when they started; a creator
	// whose thread slot belongs to another system is still found by its thread id. Everyone else has no slot.
	u32 CurrentScratchSlot(const jobs::JobSystem& system)
	{
		if (t_ThreadSlot.m_SystemId == system.m_SystemId)
		{
			return t_ThreadSlot.m_Index;
		}

		if (t_BlockingThreadSlot.m_SystemId == system.m_SystemId)
		{
			return t_BlockingThreadSlot.m_ScratchSlot;
		}

		if (std::this_thread::get_id() == system.m_CreatorThreadId)
		{
			return 0;
		}

		return core::NO_SCRATCH_SLOT;
	}

	// Called by the Submit template. Any thread may call it, including a job running on a worker (nested submit).
	// The submitter always pushes onto its OWN queue, so the common push never contends with other threads' pushes.
	void SubmitJob(jobs::JobSystem& system, const jobs::Job& job)
	{
		if (system.m_WorkerThreadCount == 0)
		{
			// Inline mode: run here, in submission order. The counter was never incremented, so it still reads "done".
			jobs::Job copy = job;
			CallJobFunction(system, copy);
			system.m_ThreadStats[0].m_ExecutedCount.fetch_add(1, std::memory_order_relaxed);

			return;
		}

		// One thread-local lookup for both questions: this is the hottest function in the system.
		const ThreadSlot& slot = t_ThreadSlot;

		if (slot.m_Isolation.m_SystemId == system.m_SystemId) [[unlikely]]
		{
			SubmitIsolatedJob(system, job);

			return;
		}
		// Increment BEFORE the job is visible to other threads: a fast thief could otherwise finish it and drive the
		// counter to zero while the submitter still believes work is outstanding.
		if (job.m_Counter)
		{
			AddPendingJobs(*job.m_Counter, 1);
		}

		const u32 ownQueueIndex = slot.m_SystemId == system.m_SystemId ? slot.m_Index : OwnQueueIndex(system);

		bool wasPushed;

		if (IsLockedQueue(system, ownQueueIndex))
		{
			// The single-job form of PushJobs' locked path, written out: this is the hottest call in the system (fib
			// submits every job here), and the batch loop measurably slowed it.
			jobs::JobQueue& queue = system.m_Queues[ownQueueIndex];
			LockQueue(queue.m_Lock);
			wasPushed = queue.m_Tail - queue.m_Head <= queue.m_IndexMask;

			if (wasPushed)
			{
				queue.m_Ring[queue.m_Tail & queue.m_IndexMask] = job;
				++queue.m_Tail;
				queue.m_JobCount.store(queue.m_Tail - queue.m_Head, std::memory_order_relaxed);
			}

			UnlockQueue(queue.m_Lock);
		}
		else
		{
			wasPushed = PushJobs(system, ownQueueIndex, &job, 1) != 0;
		}

		if (!wasPushed)
		{
			// Not run here: the caller may submit, right after this, a job that this one waits for (see OverflowLane).
			PushOverflowJobs(system, ownQueueIndex, &job, 1);
		}

		WakeAfterPush(system);
	}

	// Called by user code (and by ParallelFor in EagerBatches mode). The same steps as SubmitJob, each paid once per batch.
	void SubmitBatch(jobs::JobSystem& system, const jobs::Job* batch, u32 count)
	{
		if (system.m_WorkerThreadCount == 0)
		{
			for (u32 i = 0; i < count; ++i)
			{
				jobs::Job copy = batch[i];
				CallJobFunction(system, copy);
			}

			system.m_ThreadStats[0].m_ExecutedCount.fetch_add(count, std::memory_order_relaxed);

			return;
		}

		if (t_ThreadSlot.m_Isolation.m_SystemId == system.m_SystemId)
		{
			for (u32 i = 0; i < count; ++i)
			{
				SubmitIsolatedJob(system, batch[i]);
			}

			return;
		}

		// Count every job before any becomes visible (see SubmitJob), one atomic add per run of jobs sharing a counter.
		for (u32 i = 0; i < count;)
		{
			jobs::Counter* counter = batch[i].m_Counter;
			u32 end = i + 1;

			while (end < count && batch[end].m_Counter == counter)
			{
				++end;
			}

			if (counter)
			{
				AddPendingJobs(*counter, static_cast<i32>(end - i));
			}

			i = end;
		}

		const u32 self = OwnQueueIndex(system);
		const u32 pushedCount = PushJobs(system, self, batch, count);

		if (pushedCount != count)
		{
			// Ring full: the rest goes to the overflow list, so the whole batch is queued before any of it runs. A job of
			// the batch may wait for a later one (see OverflowLane).
			PushOverflowJobs(system, self, batch + pushedCount, count - pushedCount);
		}

		WakeAfterPush(system);
	}

	void PushOverflowJobs(jobs::JobSystem& system, u32 ownQueueIndex, const jobs::Job* batch, u32 count)
	{
		OverflowLane& lane = *system.m_OverflowLane;
		{
			core::MutexLock lock(lane.m_Mutex);
			lane.m_Jobs.insert(lane.m_Jobs.end(), batch, batch + count);
			// Before the caller's WakeAfterPush fence: a sleeper that checks after it sees the count (HasQueuedJobs).
			lane.m_QueuedCount.store(static_cast<u32>(lane.m_Jobs.size()), std::memory_order_relaxed);
		}
		system.m_ThreadStats[ownQueueIndex].m_OverflowQueuedCount.fetch_add(count, std::memory_order_relaxed);
	}

	bool TryPopOverflowJob(jobs::JobSystem& system, jobs::Job& job)
	{
		if (system.m_OverflowLane == nullptr)
		{
			return false;
		}

		const u32 queuedCount = system.m_OverflowLane->m_QueuedCount.load(std::memory_order_relaxed);

		if (queuedCount == 0)
		{
			return false;
		}

		OverflowLane& lane = *system.m_OverflowLane;
		core::MutexLock lock(lane.m_Mutex);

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
	u32 PushJobs(jobs::JobSystem& system, u32 ownQueueIndex, const jobs::Job* batch, u32 count)
	{
		if (UsesSharedRing(system))
		{
			return PushBatchToSharedRing(*system.m_SharedRing, batch, count);
		}

		jobs::JobQueue& queue = system.m_Queues[ownQueueIndex];

		if (!IsLockedQueue(system, ownQueueIndex))
		{
			return ChaseLevPush(queue, batch, count);
		}

		LockQueue(queue.m_Lock);
		const u32 space = queue.m_IndexMask + 1 - (queue.m_Tail - queue.m_Head);
		const u32 pushed = space < count ? space : count;

		for (u32 i = 0; i < pushed; ++i)
		{
			queue.m_Ring[(queue.m_Tail + i) & queue.m_IndexMask] = batch[i];
		}

		queue.m_Tail += pushed;
		queue.m_JobCount.store(queue.m_Tail - queue.m_Head, std::memory_order_relaxed);
		UnlockQueue(queue.m_Lock);

		return pushed;
	}

	// Wake a sleeper only if one exists, so submit stays cheap when everyone is busy. The fence pairs with the one in
	// WaitForWork (store-buffer pattern): either the sleeper sees our job, or we see the sleeper (and, in Futex mode, the
	// cleared m_IsWakePending). Sleep is timeout-bounded only on the condition-variable path or with a wake backstop;
	// the default futex path relies on the handshake alone.
	void WakeAfterPush(jobs::JobSystem& system)
	{
		std::atomic_thread_fence(std::memory_order_seq_cst);

		if (system.m_SleeperCount.load(std::memory_order_relaxed) != 0)
		{
			WakeOneSleeper(system);
		}
	}

	// At most one notification is in flight: a burst of submits costs one futex wake, not one per job (under WSL2 a wake of
	// a sleeping thread costs tens of microseconds on the caller, see Docs/Modules/Jobs.md "Measurements"). The woken worker
	// clears the flag and wakes the next sleeper itself if work is left, so wake-ups fan out across the workers instead
	// of all running through the submitter.
	void WakeOneSleeper(jobs::JobSystem& system)
	{
		const bool isWakePending = system.m_IsWakePending.load(std::memory_order_relaxed);

		if (isWakePending)
		{
			return;
		}

		const bool wasWakePending = system.m_IsWakePending.exchange(true, std::memory_order_acq_rel);

		if (wasWakePending)
		{
			return;
		}

		if (SleepsOnFutex(system))
		{
			// release: a sleeper whose epoch read sees this bump also sees the job pushed before it.
			system.m_WakeCounter.fetch_add(1, std::memory_order_release);
			system.m_WakeCounter.notify_one();
		}
		else
		{
#if JOBS_ENABLE_VARIANTS
			// Test hook: the notification is lost after the flag was set, as a missed wake would be. Only the condition variable
			// path has a timeout to recover it, so only this branch can drop one.
			if (ShouldDropSleepNotification())
			{
				return;
			}
#endif

			system.m_SleepState->m_ConditionVariable.notify_one();
		}
	}

	// See the declaration in JobSystem.h. get_id is only read for threads that are not workers, and only in ChaseLev mode.
	u32 OwnQueueIndex(const jobs::JobSystem& system)
	{
		if (t_ThreadSlot.m_SystemId == system.m_SystemId)
		{
			return t_ThreadSlot.m_Index;
		}

		if (system.m_QueueType != jobs::JobQueueType::CHASE_LEV_DEQUE)
		{
			return 0;
		}

		return std::this_thread::get_id() == system.m_CreatorThreadId ? 0 : system.m_QueueCount;
	}

	bool IsQueueEmpty(const jobs::JobSystem& system, u32 index)
	{
		if (UsesSharedRing(system))
		{
			return IsSharedRingEmpty(*system.m_SharedRing);
		}

		const jobs::JobQueue& queue = system.m_Queues[index];

		if (IsLockedQueue(system, index))
		{
			return queue.m_JobCount.load(std::memory_order_relaxed) == 0;
		}

		const i64 bottom = queue.m_Bottom.load(std::memory_order_relaxed);
		const i64 top = queue.m_Top.load(std::memory_order_relaxed);

		return bottom <= top;
	}

	// Executes one job and retires it. Called by TryRunOne (workers, HelpOne), and Wait (help).
	void RunJob(jobs::JobSystem& system, u32 self, jobs::Job& job)
	{
		if (IsCounterTaggedIsolated(job.m_Counter)) [[unlikely]]
		{
			RunIsolatedJob(system, self, job);

			return;
		}
		CallJobFunction(system, job);
		system.m_ThreadStats[self].m_ExecutedCount.fetch_add(1, std::memory_order_relaxed);
		CompleteJobCounter(job.m_Counter);
	}

	// Every job is a zone named after the job: in Tracy while it runs, and in the zone statistics while they collect.
	// With nothing recording the check costs two loads. The statistics store the name pointer, not a copy: job names are
	// string literals (Submit's contract).
	// With fiber waits (SUSPEND_FIBER) a job can park in the middle of its zone while the thread runs other jobs, so zones
	// on one thread stop nesting; Tracy requires nesting per thread, so then only the statistics time the job (they record
	// a finished span and need no nesting).
	void CallJobFunction(const jobs::JobSystem& system, jobs::Job& job)
	{
		const bool isCollecting = profile::IsCollectingZoneStatistics();

		bool isRecordingJobZone = system.m_ShouldRecordJobZones;

		if (isRecordingJobZone && !isCollecting)
		{
			isRecordingJobZone = profile::IsProfilerRunning();
		}

		if (isRecordingJobZone)
		{
			const char* name = job.m_Name != nullptr ? job.m_Name : "job";
			const u64 startMicroseconds = isCollecting ? profile::CurrentTimeMicroseconds() : 0;
			{
				const profile::TracyZone tracyZone(name, system.m_FiberThreads == nullptr);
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

	void CompleteJobCounter(jobs::Counter* counter)
	{
		if (counter == nullptr)
		{
			return;
		}

		// release: everything the job wrote happens-before a waiter that sees the counter at zero (IsCounterDone acquires).
		// acquire as well, for the fiber wait: the job that finds only the parked-waiter flag left must see the waiter.
		// The decrement and the claim of the waiter are one step. With two, a job added to the counter and finished in
		// between would find the flag alone a second time and resume a waiter that is already taken. Every system counts
		// down this way, whatever its own wait type: a fiber of another system may be parked on the counter.
		i32 previousCount = counter->m_PendingCount.load(std::memory_order_relaxed);
		bool isLastBeforeWaiter = false;
		i32 nextCount = 0;

		do
		{
			isLastBeforeWaiter = previousCount == COUNTER_WAITER_BIT + 1;
			nextCount = previousCount - 1 + (isLastBeforeWaiter ? COUNTER_RESUMING_BIT : 0);
		} while (!counter->m_PendingCount
					  .compare_exchange_weak(previousCount, nextCount, std::memory_order_acq_rel, std::memory_order_relaxed));

		if (isLastBeforeWaiter)
		{
			ResumeParkedWaiter(*counter);
		}
	}

	// ---- Blocking lane (SubmitBlocking) --------------------------------------------------------------------------------
	// Long blocking work (a shader compiler child process, file IO) must not sit on a worker: the work-stealing pool has
	// one worker per core, and a blocked worker is a core short jobs cannot use. Blocking jobs therefore go to a FIFO
	// served by a few threads of their own (m_BlockingThreadCount). They count in the same Counter as normal jobs, so
	// Wait and IsCounterDone need nothing new. A blocking job may Submit normal jobs; it is a foreign thread for the
	// deques (OwnQueueIndex), and a Wait on it helps like any non-worker thread.
	void SubmitBlockingJob(jobs::JobSystem& system, const jobs::Job& job)
	{
		// m_ShouldQuit is set when destruction starts. Submitting then breaks the contract (wait on your counters first);
		// the job runs here instead of in a lane that is about to stop.
		const bool isShuttingDown = system.m_ShouldQuit.load(std::memory_order_relaxed);
		CORE_ASSERT_MESSAGE
		(
			!isShuttingDown,
			"SubmitBlocking while the JobSystem is being destroyed: Wait on your counters first"
		);

		if (system.m_BlockingLane == nullptr || isShuttingDown)
		{
			// Inline mode or no blocking threads: run here, like an inline-mode Submit (the counter is never touched).
			jobs::Job copy = job;
			CallJobFunction(system, copy);
			system.m_ThreadStats[0].m_ExecutedCount.fetch_add(1, std::memory_order_relaxed);

			return;
		}

		if (job.m_Counter)
		{
			// before the job is visible
			AddPendingJobs(*job.m_Counter, 1);
		}

		BlockingJobQueue& lane = *system.m_BlockingLane;
		bool isLaneStopping = false;
		{
			core::MutexLock lock(lane.m_Mutex);
			// Destruction may have started since the check above. Under the lock the lane's own flag is exact: a job pushed
			// after StopBlockingLane emptied the ring would never run, and a Wait on it would never end.
			isLaneStopping = lane.m_ShouldQuit;

			if (!isLaneStopping && lane.m_QueuedCount != lane.m_Capacity)
			{
				lane.m_Ring[(lane.m_Head + lane.m_QueuedCount) % lane.m_Capacity] = job;
				++lane.m_QueuedCount;
				lane.m_HasWork.notify_one(); // under the lock: the woken thread cannot miss the job

				return;
			}
		}
		CORE_ASSERT_MESSAGE
		(
			!isLaneStopping,
			"SubmitBlocking while the JobSystem is being destroyed: Wait on your counters first"
		);

		// Full (plenty of blocking work is queued already; running this one here is correct and bounds memory) or stopping.
		jobs::Job copy = job;
		CallJobFunction(system, copy);
		lane.m_ExecutedCount.fetch_add(1, std::memory_order_relaxed);
		CompleteJobCounter(copy.m_Counter);
	}

	// ---- Background lane (SubmitBackground) ------------------------------------------------------------------------------
	// The waiter of a frame-critical job must not be handed a long job. Marking the long job does what marking the short
	// job cannot: a Wait whose job is already running on another thread would still help with anything queued. So
	// help-while-wait sees only the ordinary deques, and the ordinary path pays nothing per job: the lane is read when a
	// worker is about to idle, and by HasQueuedJobs on that same idle path.
	void SubmitBackgroundJob(jobs::JobSystem& system, const jobs::Job& job)
	{
		if (TrySubmitBackgroundJob(system, job))
		{
			return;
		}

		// Refused: run it here, like an inline-mode Submit (the counter is never touched). Inline mode, no lane or inside a
		// region (which must not depend on another thread) count as this thread's work; a full lane counts as the lane's,
		// where plenty of background work is queued already and running here bounds memory.
		const bool isLaneUnusable =
			system.m_BackgroundLane == nullptr || t_ThreadSlot.m_Isolation.m_SystemId == system.m_SystemId;
		jobs::Job copy = job;
		CallJobFunction(system, copy);
		std::atomic<u64>& executedCount =
			isLaneUnusable ? system.m_ThreadStats[0].m_ExecutedCount
			: system.m_BackgroundLane->m_ExecutedCount;
		executedCount.fetch_add(1, std::memory_order_relaxed);
	}

	bool TrySubmitBackgroundJob(jobs::JobSystem& system, const jobs::Job& job)
	{
		if (system.m_BackgroundLane == nullptr ||
			t_ThreadSlot.m_Isolation.m_SystemId == system.m_SystemId)
		{
			return false;
		}

		BackgroundJobQueue& lane = *system.m_BackgroundLane;
		bool wasQueued = false;
		{
			core::MutexLock lock(lane.m_Mutex);
			CountBackgroundLock(lane);
			const u32 queuedCount = lane.m_QueuedCount.load(std::memory_order_relaxed);

			if (queuedCount != lane.m_Capacity)
			{
				if (job.m_Counter)
				{
					// before the job is visible
					AddPendingJobs(*job.m_Counter, 1);

					job.m_Counter->m_BackgroundPendingCount.fetch_add(1, std::memory_order_relaxed);
				}

				lane.m_Ring[(lane.m_Head + queuedCount) % lane.m_Capacity] = job;
				lane.m_QueuedCount.store(queuedCount + 1, std::memory_order_relaxed);
				wasQueued = true;
			}
		}
		if (wasQueued)
		{
			WakeAfterPush(system);

			return true;
		}

		return false;
	}

	// A plain load and store, not a locked add: the mutex already orders the writers.
	void CountBackgroundLock(BackgroundJobQueue& lane)
	{
		lane.m_LockCount.store(lane.m_LockCount.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
	}

	bool TryPopBackgroundJob(jobs::JobSystem& system, jobs::Job& job)
	{
		BackgroundJobQueue& lane = *system.m_BackgroundLane;

		// A Wait whose counter still has a background job running (not queued) comes here on every spin: without this check
		// each spin took the mutex only to find the lane empty. Only a filter: a job pushed after it is seen on the next turn.
		if (lane.m_QueuedCount.load(std::memory_order_relaxed) == 0)
		{
			return false;
		}

		core::MutexLock lock(lane.m_Mutex);
		CountBackgroundLock(lane);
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

	void RunBackgroundJob(jobs::JobSystem& system, jobs::Job& job)
	{
		CallJobFunction(system, job);
		system.m_BackgroundLane->m_ExecutedCount.fetch_add(1, std::memory_order_relaxed);

		if (job.m_Counter)
		{
			// Before the counter can reach zero: the caller may destroy it as soon as it reads done.
			job.m_Counter->m_BackgroundPendingCount.fetch_sub(1, std::memory_order_relaxed);
		}

		CompleteJobCounter(job.m_Counter);
	}

	bool TryRunBackgroundJob(jobs::JobSystem& system)
	{
		if (system.m_BackgroundLane == nullptr)
		{
			return false;
		}

		BackgroundJobQueue& lane = *system.m_BackgroundLane;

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

		jobs::Job job;
		const bool wasPopped = TryPopBackgroundJob(system, job);

		if (wasPopped)
		{
			++t_ThreadSlot.m_BackgroundPlaceCount;
			RunBackgroundJob(system, job);
			--t_ThreadSlot.m_BackgroundPlaceCount;
		}

		lane.m_RunningCount.fetch_sub(1, std::memory_order_relaxed);

		return wasPopped;
	}

	void BlockingThreadMain(jobs::JobSystem& system, u32 scratchSlot)
	{
		t_BlockingThreadSlot.m_SystemId = system.m_SystemId;
		t_BlockingThreadSlot.m_ScratchSlot = scratchSlot;
		BlockingJobQueue& lane = *system.m_BlockingLane;

		for (;;)
		{
			jobs::Job job;
			{
				core::MutexLock lock(lane.m_Mutex);
				lane.m_HasWork.wait
				(
					lock.Native(),
					// runs inside wait, with lane.m_Mutex held by the lock above
					[&lane]() CORE_REQUIRES(lane.m_Mutex)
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
			CallJobFunction(system, job);
			lane.m_ExecutedCount.fetch_add(1, std::memory_order_relaxed);
			CompleteJobCounter(job.m_Counter);
		}
	}

	// Called by TryRunOne and Wait. Returns false when the own ring is empty and every victim was empty or busy.
	// The unlocked m_Size peeks are only hints to skip empty queues cheaply; the real check repeats under the lock.
	// The newest job of the calling thread's own deque (LIFO); never called in SharedRingBuffer mode, which has no own queue.
	bool TryPopOwnJob(jobs::JobSystem& system, u32 self, jobs::Job& job)
	{
		jobs::JobQueue& ownQueue = system.m_Queues[self];

		if (!IsLockedQueue(system, self))
		{
			return ChaseLevPop(ownQueue, job);
		}

		if (ownQueue.m_JobCount.load(std::memory_order_relaxed) == 0)
		{
			return false;
		}

		LockQueue(ownQueue.m_Lock);

		if (ownQueue.m_Tail != ownQueue.m_Head)
		{
			--ownQueue.m_Tail;
			job = ownQueue.m_Ring[ownQueue.m_Tail & ownQueue.m_IndexMask];
			ownQueue.m_JobCount.store(ownQueue.m_Tail - ownQueue.m_Head, std::memory_order_relaxed);
			UnlockQueue(ownQueue.m_Lock);

			return true;
		}

		UnlockQueue(ownQueue.m_Lock);

		return false;
	}

	bool TryPopSharedRingOrOverflow(jobs::JobSystem& system, jobs::Job& job)
	{
		const bool isPoppedFromRing = PopFromSharedRing(*system.m_SharedRing, job);

		if (isPoppedFromRing)
		{
			return true;
		}

		const bool isPoppedFromOverflow = TryPopOverflowJob(system, job);

		return isPoppedFromOverflow;
	}

	bool TryPopOwnOrOverflow(jobs::JobSystem& system, u32 self, jobs::Job& job)
	{
		const bool isPoppedFromOwn = TryPopOwnJob(system, self, job);

		if (isPoppedFromOwn)
		{
			return true;
		}

		const bool isPoppedFromOverflow = TryPopOverflowJob(system, job);

		return isPoppedFromOverflow;
	}

	// One steal attempt on the queue `victimIndex` (never a blocking wait on it); true when `job` was taken.
	bool TryStealFromQueue(jobs::JobSystem& system, u32 self, u32 victimIndex, jobs::Job& job)
	{
		jobs::JobQueue& victim = system.m_Queues[victimIndex];

		if (!IsLockedQueue(system, victimIndex))
		{
			const StealResult result = ChaseLevSteal(victim, job);

			if (result == StealResult::STOLEN)
			{
				system.m_ThreadStats[self].m_StealCount.fetch_add(1, std::memory_order_relaxed);

				return true;
			}

			if (result == StealResult::LOST)
			{
				system.m_ThreadStats[self].m_FailedStealCount.fetch_add(1, std::memory_order_relaxed);
			}

			return false;
		}

		if (victim.m_JobCount.load(std::memory_order_relaxed) == 0)
		{
			return false;
		}

		if (!TryLockQueue(victim.m_Lock))
		{
			system.m_ThreadStats[self].m_FailedStealCount.fetch_add(1, std::memory_order_relaxed);

			return false;
		}

		if (victim.m_Tail == victim.m_Head)
		{
			UnlockQueue(victim.m_Lock);

			return false;
		}

		job = victim.m_Ring[victim.m_Head & victim.m_IndexMask];
		++victim.m_Head;
		victim.m_JobCount.store(victim.m_Tail - victim.m_Head, std::memory_order_relaxed);
		UnlockQueue(victim.m_Lock);
		system.m_ThreadStats[self].m_StealCount.fetch_add(1, std::memory_order_relaxed);

		return true;
	}

	bool TryPopJob(jobs::JobSystem& system, u32 self, jobs::Job& job)
	{
		if (UsesSharedRing(system))
		{
			// one queue for all: nothing to steal
			return TryPopSharedRingOrOverflow(system, job);
		}

		if (TryPopOwnOrOverflow(system, self, job))
		{
			return true;
		}

		// Steal from the front of the others. The start victim is random per thread: with a fixed order (self+1, self+2..)
		// every idle thread hits the same neighbour first and they all pile onto one lock. try-lock: never wait on a busy
		// victim, move to the next; a thief that waits is not doing work either.
		if (system.m_ScannedQueueCount <= 1)
		{
			return false;
		}

		if (t_RandomState == 0)
		{
			t_RandomState = (system.m_StealSeed * 2654435761u + self) | 1u;
		}

		// multiply-shift range reduction: a 32-bit divide per steal attempt costs more than the whole victim check
		const u32 startVictimIndex =
			static_cast<u32>((static_cast<u64>(NextXorShift32(t_RandomState)) * system.m_ScannedQueueCount) >> 32);

		for (u32 k = 0; k < system.m_ScannedQueueCount; ++k)
		{
			// startVictimIndex and k are both below the count, so one subtract wraps
			const u32 wrappedIndex = startVictimIndex + k;
			const u32 victimIndex =
				wrappedIndex >= system.m_ScannedQueueCount ? wrappedIndex - system.m_ScannedQueueCount : wrappedIndex;

			if (victimIndex == self)
			{
				continue;
			}

			if (TryStealFromQueue(system, self, victimIndex, job))
			{
				return true;
			}
		}

		return false;
	}

	// Pop and run in one step (the worker loop and HelpOne use this; Wait splits it to place its trace zone).
	bool TryRunOneJob(jobs::JobSystem& system, u32 self)
	{
		jobs::Job job;

		if (!TryPopJob(system, self, job))
		{
			return false;
		}

		RunJob(system, self, job);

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
	bool RunOneQueuedJob(jobs::JobSystem& system)
	{
		const u32 self = OwnQueueIndex(system);

		if (t_ThreadSlot.m_Isolation.m_SystemId == system.m_SystemId)
		{
			jobs::Job job;

			if (TryPopIsolatedJob(system, self, job))
			{
				RunJob(system, self, job);

				return true;
			}
		}
		else if (TryRunOneJob(system, self))
		{
			return true;
		}

		// No job was taken; a ready fiber may be holding the work this caller is waiting for.
		YieldToReadyFiber(system);

		return false;
	}

	// A wait that parks the calling fiber instead of helping. True when it parked and has been resumed; false when this
	// wait must help instead (no fibers, an isolation region, or nothing to park on).
	bool TryWaitBySuspending(jobs::JobSystem& system, jobs::Counter& counter, bool isIsolated)
	{
		// A region does not park: the thread would go on to run unrelated jobs on another fiber, and a parked lock holder
		// resumes only on this thread (IsolationScope), so one of those jobs waiting for that lock would deadlock it.
		// A wait on pending background jobs does not park either: only a helping wait runs them itself.
		bool canSuspendFiber = system.m_FiberThreads != nullptr && !isIsolated;

		if (canSuspendFiber)
		{
			canSuspendFiber = !IsCounterDone(counter);
		}

		if (canSuspendFiber)
		{
			canSuspendFiber = counter.m_BackgroundPendingCount.load(std::memory_order_relaxed) == 0;
		}

		FiberThread* fiberThread = canSuspendFiber ? CurrentFiberThread(system) : nullptr;

		if (fiberThread == nullptr)
		{
			return false;
		}

		return WaitBySuspending(system, *fiberThread, counter);
	}

	// Help-while-wait. Why it never sleeps: the awaited jobs run on other threads and may finish any microsecond, and
	// running any queued job (even an unrelated one) keeps this thread useful. That also makes nesting safe: a job that
	// calls ParallelFor and waits keeps executing queued jobs, so the pool cannot deadlock with every thread waiting.
	// Back-off when there is nothing to run: WAIT_SPINS_BEFORE_YIELD pause instructions, then a yield per iteration.
	void Wait(jobs::JobSystem& system, jobs::Counter& counter)
	{
		const ThreadSlot& slot = t_ThreadSlot;
		const bool isIsolated = slot.m_Isolation.m_SystemId == system.m_SystemId;

		const bool isSuspended = TryWaitBySuspending(system, counter, isIsolated);

		if (isSuspended)
		{
			return;
		}

		const u32 self = slot.m_SystemId == system.m_SystemId ? slot.m_Index : OwnQueueIndex(system);

		u32 spinCount = 0;
		// time with nothing to run shows up as "wait (idle)" in the trace
		u64 idleStartMicroseconds = 0;
		jobs::Job job;

		while (!IsCounterDone(counter))
		{
			// Pop and run are split so the idle span closes *before* the job starts; otherwise the trace would show the
			// stolen job nested inside "wait (idle)".
			if (isIsolated ? TryPopIsolatedJob(system, self, job) : TryPopJob(system, self, job))
			{
				idleStartMicroseconds = RecordIdleSpan(idleStartMicroseconds);
				// help: any job, possibly unrelated to `counter`, shows nested in the trace
				RunJob(system, self, job);

				spinCount = 0;
				continue;
			}

			// Only a wait that asked for background work runs it. No limit here: this thread is waiting for that work.
			const bool hasBackgroundJobs = counter.m_BackgroundPendingCount.load(std::memory_order_relaxed) != 0;

			const bool canPopBackgroundJob = !isIsolated && system.m_BackgroundLane != nullptr && hasBackgroundJobs;
			bool isBackgroundJobPopped = false;

			if (canPopBackgroundJob)
			{
				isBackgroundJobPopped = TryPopBackgroundJob(system, job);
			}

			if (isBackgroundJobPopped)
			{
				idleStartMicroseconds = RecordIdleSpan(idleStartMicroseconds);
				RunBackgroundJob(system, job);
				spinCount = 0;
				continue;
			}

			bool isFiberYielded = false;

			if (!hasBackgroundJobs)
			{
				isFiberYielded = YieldToReadyFiber(system);
			}

			if (isFiberYielded)
			{
				idleStartMicroseconds = RecordIdleSpan(idleStartMicroseconds);
				spinCount = 0;
				continue;
			}

			bool isIdleSpanStarting = idleStartMicroseconds == 0;

			if (isIdleSpanStarting)
			{
				isIdleSpanStarting = profile::IsCollectingZoneStatistics();
			}

			if (isIdleSpanStarting)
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
	jobs::IsolationRegion EnterIsolation(jobs::JobSystem& system)
	{
		const jobs::IsolationRegion previous = t_ThreadSlot.m_Isolation;
		const u32 self = OwnQueueIndex(system);
		const bool isLockedQueue = IsLockedQueue(system, self);
		const bool canQueueJobs =
			system.m_WorkerThreadCount != 0 &&
			system.m_QueueType == jobs::JobQueueType::CHASE_LEV_DEQUE && !isLockedQueue;

		t_ThreadSlot.m_Isolation = jobs::IsolationRegion
		{
			.m_SystemId = system.m_SystemId,
			.m_QueueBottomAtEntry = canQueueJobs ? system.m_Queues[self].m_Bottom.load(std::memory_order_relaxed) : 0,
			.m_CanQueueJobs = canQueueJobs,
		};

		return previous;
	}

	void LeaveIsolation(const jobs::IsolationRegion& previousRegion)
	{
		t_ThreadSlot.m_Isolation = previousRegion;
	}

	void SubmitIsolatedJob(jobs::JobSystem& system, const jobs::Job& job)
	{
		if (job.m_Counter != nullptr)
		{
			// before the job is visible
			AddPendingJobs(*job.m_Counter, 1);
		}

		const u32 self = OwnQueueIndex(system);
		jobs::Job tagged = job;
		tagged.m_Counter = TagCounterAsIsolated(job.m_Counter);

		if (!t_ThreadSlot.m_Isolation.m_CanQueueJobs)
		{
			RunJob(system, self, tagged);

			return;
		}

		if (PushJobs(system, self, &tagged, 1) == 0)
		{
			// Still run here, not in the overflow list: only this thread may take a job of its region (TryPopIsolatedJob
			// never looks at the list), and another thread may be blocked on the lock the region protects.
			RunJob(system, self, tagged);
			system.m_ThreadStats[self].m_OverflowQueuedCount.fetch_add(1, std::memory_order_relaxed);

			return;
		}

		WakeAfterPush(system);
	}

	bool TryPopIsolatedJob(jobs::JobSystem& system, u32 self, jobs::Job& job)
	{
		if (!t_ThreadSlot.m_Isolation.m_CanQueueJobs)
		{
			return false;
		}

		return ChaseLevPopAbove(system.m_Queues[self], t_ThreadSlot.m_Isolation.m_QueueBottomAtEntry, job);
	}

	void RunIsolatedJob(jobs::JobSystem& system, u32 self, jobs::Job& job)
	{
		job.m_Counter = RemoveIsolatedTag(job.m_Counter);

		if (t_ThreadSlot.m_Isolation.m_SystemId == system.m_SystemId)
		{
			// already in a region of this system: the job's waits belong to that region
			RunJob(system, self, job);

			return;
		}

		const jobs::IsolationRegion previous = EnterIsolation(system);
		RunJob(system, self, job);
		t_ThreadSlot.m_Isolation = previous;
	}

	// Approximate (relaxed, unlocked) answer. A false positive or negative only costs one extra poll or a sleep; sleep
	// is timeout-bounded only on the condition-variable path or with a wake backstop (the default futex path relies on
	// the handshake alone).
	bool HasQueuedJobs(const jobs::JobSystem& system)
	{
		// At the worker limit the lane is not work for this worker: counting it would keep idle workers polling forever.
		bool hasRunnableBackground = false;

		if (system.m_BackgroundLane != nullptr)
		{
			const bool hasQueuedBackground = system.m_BackgroundLane->m_QueuedCount.load(std::memory_order_relaxed) != 0;

			if (hasQueuedBackground)
			{
				const u32 runningCount = system.m_BackgroundLane->m_RunningCount.load(std::memory_order_relaxed);

				hasRunnableBackground = runningCount < system.m_BackgroundLane->m_WorkerLimit;
			}
		}

		if (hasRunnableBackground)
		{
			return true;
		}

		u32 overflowQueuedCount = 0;

		if (system.m_OverflowLane != nullptr)
		{
			overflowQueuedCount = system.m_OverflowLane->m_QueuedCount.load(std::memory_order_relaxed);
		}

		if (overflowQueuedCount != 0)
		{
			return true;
		}

		if (UsesSharedRing(system))
		{
			return !IsSharedRingEmpty(*system.m_SharedRing);
		}

		for (u32 i = 0; i < system.m_ScannedQueueCount; ++i)
		{
			if (!IsQueueEmpty(system, i))
			{
				return true;
			}
		}

		return false;
	}

	// Worker loop, three stages per iteration: (1) TryRunOne, (2) poll AnyQueued up to WORKER_IDLE_POLL_COUNT times (cheap
	// wake-up for bursts), (3) sleep (wait-on-address or the condition variable, JobWakeType).
	// Condition variable sleeper scheme: m_SleeperCount is raised under the sleep mutex, then a seq_cst fence, then the
	// queues are re-checked; the submitter does push, seq_cst fence, read m_SleeperCount (store-buffer pattern), so either
	// the worker sees the new job or the submitter sees the sleeper. Sleep is timeout-bounded only on the condition-variable
	// path or with a wake backstop; the default futex path relies on the handshake alone.
	// m_IsWakePending: notifying for every job while any worker counts as asleep would make a burst of 64 jobs cost
	// about 64 futex wake calls on the submitter (see Docs/Modules/Jobs.md "Wake-up cost: burst latency").
	// Only the submit that flips the flag false -> true notifies; the woken worker (hasJustWoken) passes the wake-up on if work
	// is still queued, and both going to sleep and leaving the wait clear the flag so a stale one never mutes submits.
	void WorkerMain(jobs::JobSystem& system, u32 threadIndex)
	{
		t_ThreadSlot.m_SystemId = system.m_SystemId;
		t_ThreadSlot.m_Index = threadIndex;
		t_RandomState = (system.m_StealSeed ^ (threadIndex * 0x85ebca6bu)) | 1u;
#if JOBS_HAS_FIBERS
		if (system.m_FiberThreads != nullptr)
		{
			FiberThread& fiberThread = system.m_FiberThreads[threadIndex];
			fiberThread.m_ThreadFiber.m_Context = fiber::AcquireThreadFiber(system.m_Allocator);

			if (fiberThread.m_ThreadFiber.m_Context != nullptr)
			{
				fiberThread.m_RunningFiber = &fiberThread.m_ThreadFiber;
				// returns on this thread's own fiber once m_ShouldQuit is set
				RunFiberLoop(system, fiberThread);
#if defined(PRISMLAB_ADDRESS_SANITIZER_BUILD)
				RetirePooledFibers(system, fiberThread);
#endif

				fiberThread.m_RunningFiber = nullptr;
				fiber::ReleaseThreadFiber(fiberThread.m_ThreadFiber.m_Context);
				fiberThread.m_ThreadFiber.m_Context = nullptr;

				return;
			}

			// The thread could not become a fiber: this worker helps while it waits, like JobWaitType::HELP.
		}
#endif
		// the next job found is the first after a sleep: pass the wake-up on if work is queued
		bool hasJustWoken = false;

		while (!system.m_ShouldQuit.load(std::memory_order_acquire))
		{
			if (hasJustWoken)
			{
				hasJustWoken = false;
				WakeAnotherWorker(system);
			}

			if (TryRunOneJob(system, threadIndex))
			{
				continue;
			}

			if (TryRunBackgroundJob(system))
			{
				continue;
			}

			hasJustWoken = WaitForWork(system, true);
		}
	}

	void WakeAnotherWorker(jobs::JobSystem& system)
	{
		const bool hasQueuedJobs = HasQueuedJobs(system);

		if (!hasQueuedJobs)
		{
			return;
		}

		const bool hasSleepers = system.m_SleeperCount.load(std::memory_order_relaxed) != 0;

		if (hasSleepers)
		{
			WakeOneSleeper(system);
		}
	}

	// Stages (2) and (3) of the worker loop: poll HasQueuedJobs up to WORKER_IDLE_POLL_COUNT times (cheap wake-up for
	// bursts), then sleep. A worker with parked fibers passes canSleep = false and yields instead: the job that finishes
	// a parked fiber's counter wakes nobody, so the owner has to keep looking at its ready stack.
	bool WaitForWork(jobs::JobSystem& system, bool canSleep)
	{
		for (u32 i = 0; i < WORKER_IDLE_POLL_COUNT; ++i)
		{
			JOBS_CPU_PAUSE();

			if (HasQueuedJobs(system))
			{
				return false;
			}
		}

		if (!canSleep)
		{
			std::this_thread::yield();

			return false;
		}

		if (SleepsOnFutex(system))
		{
			// No mutex and no timeout: the epoch read before the queue check closes the gap a timeout would cover.
			// The submitter pushes, fences, then reads m_SleeperCount and m_IsWakePending; we raise m_SleeperCount, read the
			// epoch, clear m_IsWakePending, fence, then check the queues. Either we see the job, or the submitter sees us and
			// a cleared flag and bumps the epoch, and a bump after our read makes wait() return at once. The clear comes
			// after the epoch read on purpose: a submitter delayed between its push and its wake-up can set the flag and bump
			// the epoch after we took its job; cleared before the read, the flag would stay set while our read already
			// holds that bump, and every later submit would see a flag nobody consumes while we wait on an epoch that never
			// moves (modelled in Tests/WakeModelTests.cpp). Cleared after the read, a bump we read means the flag was set
			// before our clear, so the clear removes it; a bump we do not read makes wait() return at once.
			// Not covered: 2^32 wakes between the queue check and wait() would wrap the epoch (the usual futex ABA limit, theoretical).
			system.m_SleeperCount.fetch_add(1, std::memory_order_relaxed);
			const u32 epoch = system.m_WakeCounter.load(std::memory_order_acquire);
			system.m_IsWakePending.store(false, std::memory_order_relaxed);
			// pairs with the fence in WakeAfterPush
			std::atomic_thread_fence(std::memory_order_seq_cst);

			const bool shouldQuit = system.m_ShouldQuit.load(std::memory_order_relaxed);
			bool shouldWait = !shouldQuit;

			if (shouldWait)
			{
				shouldWait = !HasQueuedJobs(system);
			}

			if (shouldWait)
			{
				system.m_WakeCounter.wait(epoch, std::memory_order_acquire);
			}

			system.m_SleeperCount.fetch_sub(1, std::memory_order_relaxed);
			system.m_IsWakePending.store(false, std::memory_order_relaxed);

			return true;
		}

		core::MutexLock lock(system.m_SleepState->m_Mutex);
		system.m_SleeperCount.fetch_add(1, std::memory_order_relaxed);
		// A flag left set by a notification nobody consumed would silence later submits; going to sleep resets it.
		system.m_IsWakePending.store(false, std::memory_order_relaxed);
		// pairs with the fence in WakeAfterPush
		std::atomic_thread_fence(std::memory_order_seq_cst);

		const bool shouldQuit = system.m_ShouldQuit.load(std::memory_order_relaxed);
		bool shouldWait = !shouldQuit;

		if (shouldWait)
		{
			shouldWait = !HasQueuedJobs(system);
		}

		if (shouldWait)
		{
			system.m_SleepState->m_ConditionVariable.wait_for
			(
				lock.Native(),
				std::chrono::milliseconds(SleepTimeoutMilliseconds(system))
			);
		}

		system.m_SleeperCount.fetch_sub(1, std::memory_order_relaxed);
		system.m_IsWakePending.store(false, std::memory_order_relaxed);

		return true;
	}

// ---- Fiber wait (JobWaitType::SUSPEND_FIBER) ------------------------------------------------------------------------
// Every thread of the system (the creator and each worker) gets a FiberThread: its own context as a fiber, plus a pool
// of fibers that run RunFiberLoop, the same loop as a worker (resume a ready fiber, else run a job, else idle).
// Wait inside a job: take a free fiber, leave the running one to be parked, switch. The fiber that now runs registers
// the parked one on the counter (FinishFiberSwitch), and the job that finishes the counter pushes it on its owner's
// ready stack (ResumeParkedWaiter). The owner's loop resumes it and releases the fiber it ran on to the pool.
// The handshake on the counter, so that exactly one side resumes the waiter:
//   waiter (after the switch): claim m_SuspendedWaiter (CAS null -> fiber), then add COUNTER_WAITER_BIT to the count
//     with a CAS that refuses a count of 0 (all done: resume the fiber at once) or one that has the flag already.
//   last job (CompleteJobCounter): its decrement leaves exactly the flag (previous == flag + 1) and adds
//     COUNTER_RESUMING_BIT in the same CAS: take m_SuspendedWaiter, remove both flags (the count reads 0 now unless new
//     jobs were added), then push the fiber. A job added and finished meanwhile finds both flags and only counts down.
// Fibers never move between threads: a parked fiber is resumed only from its owner's ready stack. That keeps thread-
// local storage right (the compilers may cache a TLS address across the switch) at the price of a ready fiber waiting
// for its own thread to finish the job it is running.
#if JOBS_HAS_FIBERS
	void CreateFiberThreads(jobs::JobSystem& system)
	{
		system.m_FiberThreads = AllocateRows<FiberThread>(system.m_Allocator, system.m_QueueCount);

		for (u32 i = 0; i < system.m_QueueCount; ++i)
		{
			FiberThread& fiberThread = system.m_FiberThreads[i];
			fiberThread.m_System = &system;
			fiberThread.m_ThreadIndex = i;
			fiberThread.m_ThreadFiber.m_Owner = &fiberThread;
			fiberThread.m_PooledFibers = AllocateRows<SuspendedFiber>(system.m_Allocator, system.m_FibersPerThread);

			// + 1: the worker's own fiber
			const u64 freeCapacity = static_cast<u64>(system.m_FibersPerThread) + 1;
			fiberThread.m_FreeFibers = AllocateRows<SuspendedFiber*>(system.m_Allocator, freeCapacity);
		}

		// The creator (thread 0) becomes a fiber now; workers convert themselves in WorkerMain.
		FiberThread& creator = system.m_FiberThreads[0];
		creator.m_ThreadFiber.m_Context = fiber::AcquireThreadFiber(system.m_Allocator);
		creator.m_RunningFiber = creator.m_ThreadFiber.m_Context != nullptr ? &creator.m_ThreadFiber : nullptr;
	}

#if defined(PRISMLAB_ADDRESS_SANITIZER_BUILD)
	// Lets every free pooled fiber of this thread run to the end of FiberMain and leave through ExitFiber, so
	// AddressSanitizer frees its fake stack instead of retaining it across repeated job-system lifecycles.
	void RetirePooledFibers(jobs::JobSystem& system, FiberThread& fiberThread)
	{
		if (fiberThread.m_RunningFiber != &fiberThread.m_ThreadFiber)
		{
			return;
		}

		fiberThread.m_IsRetiringFibers = true;

		while (fiberThread.m_FreeFiberCount != 0)
		{
			SuspendedFiber* const pooled = fiberThread.m_FreeFibers[--fiberThread.m_FreeFiberCount];

			if (pooled == &fiberThread.m_ThreadFiber)
			{
				continue;
			}

			SwitchThreadToFiber(system, fiberThread, pooled);
		}

		fiberThread.m_IsRetiringFibers = false;
	}
#endif

	// After the workers joined: every pooled fiber is parked in its loop or free, never running.
	void DestroyFiberThreads(jobs::JobSystem& system)
	{
#if defined(PRISMLAB_ADDRESS_SANITIZER_BUILD)
		FiberThread& creatorForRetire = system.m_FiberThreads[0];
		const bool isCreatorThread = std::this_thread::get_id() == system.m_CreatorThreadId;

		if (creatorForRetire.m_ThreadFiber.m_Context != nullptr && isCreatorThread)
		{
			RetirePooledFibers(system, creatorForRetire);
		}
#endif
		for (u32 i = 0; i < system.m_QueueCount; ++i)
		{
			FiberThread& fiberThread = system.m_FiberThreads[i];

			for (u32 k = 0; k < fiberThread.m_CreatedFiberCount; ++k)
			{
				fiber::DestroyFiberContext(fiberThread.m_PooledFibers[k].m_Context);
			}

			FreeRows(system.m_Allocator, fiberThread.m_PooledFibers, system.m_FibersPerThread);
			const u64 freeCapacity = static_cast<u64>(system.m_FibersPerThread) + 1;
			FreeRows(system.m_Allocator, fiberThread.m_FreeFibers, freeCapacity);
		}

		FiberThread& creator = system.m_FiberThreads[0];

		if (creator.m_ThreadFiber.m_Context != nullptr)
		{
			// Converting back is only right on the creator thread; elsewhere the creator stays a fiber (Windows only)
			// and only its record is given back.
			if (std::this_thread::get_id() == system.m_CreatorThreadId)
			{
				fiber::ReleaseThreadFiber(creator.m_ThreadFiber.m_Context);
			}
			else
			{
				fiber::FreeThreadFiberRecord(creator.m_ThreadFiber.m_Context);
			}
		}

		FreeRows(system.m_Allocator, system.m_FiberThreads, system.m_QueueCount);
		system.m_FiberThreads = nullptr;
	}

	FiberThread* CurrentFiberThread(const jobs::JobSystem& system)
	{
		u32 index = 0;

		if (t_ThreadSlot.m_SystemId == system.m_SystemId)
		{
			index = t_ThreadSlot.m_Index;
		}
		else if (std::this_thread::get_id() != system.m_CreatorThreadId)
		{
			return nullptr; // a foreign thread: it has no fibers here and helps instead
		}

		FiberThread& fiberThread = system.m_FiberThreads[index];

		return fiberThread.m_RunningFiber != nullptr ? &fiberThread : nullptr;
	}

	// JobWaitType::SUSPEND_FIBER. First the jobs on top of this thread's own deque: in fork-join those are the waiter's
	// own children, and running them here nests the stack only as deep as the recursion itself (a deque pops LIFO, so
	// it never reaches an unrelated older job while a newer one is queued). Only when the own deque is empty does the
	// fiber park, instead of stealing someone else's job onto this stack. Parking every time (no own pops) cost 2.2 to
	// 2.4 times the help-while-wait time in fib(27). False: helping must take over.
	bool WaitBySuspending(jobs::JobSystem& system, FiberThread& fiberThread, jobs::Counter& counter)
	{
		const u32 self = fiberThread.m_ThreadIndex;
		jobs::Job job;

		while (!IsCounterDone(counter))
		{
			bool shouldTryOwnJob = OWN_JOBS_BEFORE_PARKING;

			if (shouldTryOwnJob)
			{
				shouldTryOwnJob = !UsesSharedRing(system);
			}

			bool hasPoppedOwnJob = false;

			if (shouldTryOwnJob)
			{
				hasPoppedOwnJob = TryPopOwnJob(system, self, job);
			}

			if (hasPoppedOwnJob)
			{
				RunJob(system, self, job);
				continue;
			}

			return WaitOnFiber(system, fiberThread, counter);
		}

		return true;
	}

	u32 GiveBackBackgroundPlaces(jobs::JobSystem& system)
	{
		const u32 placeCount = t_ThreadSlot.m_BackgroundPlaceCount;

		if (placeCount != 0)
		{
			system.m_BackgroundLane->m_RunningCount.fetch_sub(placeCount, std::memory_order_relaxed);

			t_ThreadSlot.m_BackgroundPlaceCount = 0;
		}

		return placeCount;
	}

	void TakeBackBackgroundPlaces(jobs::JobSystem& system, u32 placeCount)
	{
		if (placeCount != 0)
		{
			system.m_BackgroundLane->m_RunningCount.fetch_add(placeCount, std::memory_order_relaxed);

			t_ThreadSlot.m_BackgroundPlaceCount = placeCount;
		}
	}

	bool WaitOnFiber(jobs::JobSystem& system, FiberThread& fiberThread, jobs::Counter& counter)
	{
		// A scratch scope rewinds its arena like a stack, but parked jobs resume in any order: a job run meanwhile on this
		// thread takes the same arena, and whichever scope ends first frees what the other still uses. A job that waits
		// with a scope open therefore never parks; it helps on its own stack, where the other jobs' scopes nest in its own.
		if (core::OpenScratchScopeCount() != 0)
		{
			CORE_ASSERT_MESSAGE(false, "a job waits with a core::ScratchScope open (SUSPEND_FIBER)");

			return false;
		}

		SuspendedFiber* next = AcquireFiber(system, fiberThread);

		if (next == nullptr)
		{
			return false; // every fiber of this thread is parked: help on this stack instead
		}

		fiberThread.m_FiberToPark = fiberThread.m_RunningFiber;
		fiberThread.m_CounterToPark = &counter;
		// A parked background job gives its places under the worker limit back: with every place held by parked fibers,
		// nobody could take a background job that the counter gets meanwhile. It takes them again when it resumes, so
		// the lane can pass its limit for the rest of that job. Fibers stay on their thread, so the count is its own.
		const u32 heldPlaceCount = GiveBackBackgroundPlaces(system);
		SwitchThreadToFiber(system, fiberThread, next);
		TakeBackBackgroundPlaces(system, heldPlaceCount);

		// Resumed on the same thread. Normally the counter is done; it is not when another fiber had already parked on it
		// (one parked waiter per counter), and then the caller helps like JobWaitType::HELP.
		return IsCounterDone(counter);
	}

	void SwitchThreadToFiber(jobs::JobSystem& system, FiberThread& fiberThread, SuspendedFiber* to)
	{
		SuspendedFiber* from = fiberThread.m_RunningFiber;
		fiberThread.m_RunningFiber = to;
		fiber::SwitchFiber(from->m_Context, to->m_Context);
		FinishFiberSwitch(system, fiberThread);
	}

	// Sets the waiter flag on `counter` while jobs are still pending; false when the count reached 0 first or another
	// waiter's flag is set.
	static bool TrySetCounterWaiterFlag(jobs::Counter& counter)
	{
		// release: the job whose decrement leaves only the flag (acquire) sees m_SuspendedWaiter set by the caller.
		i32 count = counter.m_PendingCount.load(std::memory_order_relaxed);

		for (;;)
		{
			const bool isWaitable = count != 0 && count < COUNTER_WAITER_BIT;

			if (!isWaitable)
			{
				return false;
			}

			const bool isFlagSet = counter.m_PendingCount.compare_exchange_weak
			(
				count,
				count + COUNTER_WAITER_BIT,
				std::memory_order_acq_rel,
				std::memory_order_relaxed
			);

			if (isFlagSet)
			{
				return true;
			}
		}
	}

	void FinishFiberSwitch(jobs::JobSystem& system, FiberThread& fiberThread)
	{
		// the same signature as every fiber step; this one only touches the thread's own record
		MARK_UNUSED(system);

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
		jobs::Counter& counter = *fiberThread.m_CounterToPark;
		fiberThread.m_FiberToPark = nullptr;
		fiberThread.m_CounterToPark = nullptr;
		++fiberThread.m_ParkedFiberCount;
		void* noWaiter = nullptr;
		bool isRegistered = false;

		if (counter.m_SuspendedWaiter.compare_exchange_strong(noWaiter, parked, std::memory_order_relaxed))
		{
			isRegistered = TrySetCounterWaiterFlag(counter);

			if (!isRegistered)
			{
				counter.m_SuspendedWaiter.store(nullptr, std::memory_order_relaxed);
			}
		}

		if (!isRegistered)
		{
			// Done already (or another fiber waits on this counter): ready at once, resumed by this thread's loop.
			// what the jobs wrote, for the resumed waiter
			std::atomic_thread_fence(std::memory_order_acquire);

			parked->m_NextReady = fiberThread.m_ReadyList;
			fiberThread.m_ReadyList = parked;
		}
	}

	// Called by CompleteJobCounter when its decrement left only the parked-waiter flag: this job finished the waiter's
	// counter.
	void ResumeParkedWaiter(jobs::Counter& counter)
	{
		void* const waiterPointer = counter.m_SuspendedWaiter.exchange(nullptr, std::memory_order_relaxed);

		SuspendedFiber* waiter = static_cast<SuspendedFiber*>(waiterPointer);
		// release: the waiter that reads 0 after its resume sees every job's writes (they were acquired by our RMW).
		counter.m_PendingCount.fetch_sub(COUNTER_WAITER_BIT + COUNTER_RESUMING_BIT, std::memory_order_release);

		CORE_ASSERT(waiter != nullptr);
		FiberThread& owner = *waiter->m_Owner;
		SuspendedFiber* head = owner.m_ReadyStack.load(std::memory_order_relaxed);

		do
		{
			waiter->m_NextReady = head;
		} while (!owner.m_ReadyStack.compare_exchange_weak(head, waiter, std::memory_order_release, std::memory_order_relaxed));
	}

	bool ResumeReadyFiber(jobs::JobSystem& system, FiberThread& fiberThread)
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
		SwitchThreadToFiber(system, fiberThread, next);

		return true;
	}

	bool YieldToReadyFiber(jobs::JobSystem& system)
	{
		if (system.m_FiberThreads == nullptr || t_ThreadSlot.m_Isolation.m_SystemId == system.m_SystemId)
		{
			return false;
		}

		const u32 scratchScopeCount = core::OpenScratchScopeCount();

		if (scratchScopeCount != 0)
		{
			return false;
		}

		FiberThread* const fiberThread = CurrentFiberThread(system);

		if (fiberThread == nullptr)
		{
			return false;
		}

		SuspendedFiber* readyStack = nullptr;

		// Peek first: an exchange writes the cache line even when the stack is empty, which it usually is.
		// Only this thread empties the stack, so a stack seen holding a fiber still holds one at the exchange.
		// The exchange acquires what the pushing thread wrote, and the peek itself reads nothing through the pointer.
		// A stale empty reading only leaves the fiber for a later yield.
		if (fiberThread->m_ReadyStack.load(std::memory_order_relaxed) != nullptr)
		{
			readyStack = fiberThread->m_ReadyStack.exchange(nullptr, std::memory_order_acquire);
		}

		if (readyStack != nullptr)
		{
			SuspendedFiber** readyTail = &fiberThread->m_ReadyList;

			while (*readyTail != nullptr)
			{
				readyTail = &(*readyTail)->m_NextReady;
			}

			*readyTail = readyStack;
		}

		if (fiberThread->m_ReadyList == nullptr)
		{
			return false;
		}

		SuspendedFiber* const next = fiberThread->m_ReadyList;
		fiberThread->m_ReadyList = next->m_NextReady;
		// The running fiber is not released to the pool: it continues in this function. m_ParkedFiberCount stays, as one
		// fiber leaves the ready list and one joins it.
		SuspendedFiber* const running = fiberThread->m_RunningFiber;
		running->m_NextReady = nullptr;
		SuspendedFiber** tail = &fiberThread->m_ReadyList;

		while (*tail != nullptr)
		{
			tail = &(*tail)->m_NextReady;
		}

		*tail = running;
		const u32 heldPlaceCount = GiveBackBackgroundPlaces(system);
		SwitchThreadToFiber(system, *fiberThread, next);
		TakeBackBackgroundPlaces(system, heldPlaceCount);

		return true;
	}

	SuspendedFiber* AcquireFiber(jobs::JobSystem& system, FiberThread& fiberThread)
	{
		if (fiberThread.m_FreeFiberCount != 0)
		{
			return fiberThread.m_FreeFibers[--fiberThread.m_FreeFiberCount];
		}

		if (fiberThread.m_CreatedFiberCount == system.m_FibersPerThread)
		{
			return nullptr;
		}

		SuspendedFiber& created = fiberThread.m_PooledFibers[fiberThread.m_CreatedFiberCount];
		created.m_Context = fiber::CreateFiberContext(system.m_Allocator, system.m_FiberStackSize, FiberMain, &fiberThread);

		if (created.m_Context == nullptr)
		{
			return nullptr;
		}

		created.m_Owner = &fiberThread;
		++fiberThread.m_CreatedFiberCount;

		return &created;
	}

	void FiberMain(void* fiberThreadPointer)
	{
		FiberThread& fiberThread = *static_cast<FiberThread*>(fiberThreadPointer);
		FinishFiberSwitch(*fiberThread.m_System, fiberThread); // the switch that started this fiber
		RunFiberLoop(*fiberThread.m_System, fiberThread);
#if defined(PRISMLAB_ADDRESS_SANITIZER_BUILD)
		SuspendedFiber* const retiring = fiberThread.m_RunningFiber;
		fiberThread.m_RunningFiber = &fiberThread.m_ThreadFiber;
		fiber::ExitFiber(retiring->m_Context, fiberThread.m_ThreadFiber.m_Context);
#endif
	}

	// Takes the thread's own fiber out of its free list (swap with the last entry) if it is in there.
	void RemoveThreadFiberFromFreeList(FiberThread& fiberThread)
	{
		for (u32 i = 0; i < fiberThread.m_FreeFiberCount; ++i)
		{
			if (fiberThread.m_FreeFibers[i] == &fiberThread.m_ThreadFiber)
			{
				fiberThread.m_FreeFibers[i] = fiberThread.m_FreeFibers[--fiberThread.m_FreeFiberCount];
				break;
			}
		}
	}

	// Runs on a worker's own fiber (from WorkerMain) and on every pooled fiber. A pooled fiber never leaves it: it is
	// switched away from inside (parked in a job's Wait, or released in ResumeReadyFiber) and later continues here.
	// Only a worker's own fiber returns, at shutdown, once nothing of this thread is parked.
	void RunFiberLoop(jobs::JobSystem& system, FiberThread& fiberThread)
	{
		const u32 threadIndex = fiberThread.m_ThreadIndex;
		const bool isWorker = threadIndex != 0;
		bool hasJustWoken = false;
		u32 spinCount = 0;

		for (;;)
		{
#if defined(PRISMLAB_ADDRESS_SANITIZER_BUILD)
			if (fiberThread.m_IsRetiringFibers)
			{
				return;
			}
#endif
			if (ResumeReadyFiber(system, fiberThread))
			{
				continue; // this fiber was released and has now been taken from the pool again
			}

			bool isQuitting = isWorker && fiberThread.m_ParkedFiberCount == 0;

			if (isQuitting)
			{
				isQuitting = system.m_ShouldQuit.load(std::memory_order_acquire);
			}

			const bool isOnThreadFiber = fiberThread.m_RunningFiber == &fiberThread.m_ThreadFiber;

			if (isQuitting && isOnThreadFiber)
			{
				return;
			}

			if (isQuitting)
			{
				// A pooled fiber: hand the thread back to its own fiber, which is free since nothing is parked.
				RemoveThreadFiberFromFreeList(fiberThread);
				fiberThread.m_FiberToRelease = fiberThread.m_RunningFiber;
				SwitchThreadToFiber(system, fiberThread, &fiberThread.m_ThreadFiber);
				continue;
			}

			if (hasJustWoken)
			{
				hasJustWoken = false;
				WakeAnotherWorker(system);
			}

			if (TryRunOneJob(system, threadIndex))
			{
				spinCount = 0;
				continue;
			}

			bool isBackgroundJobRun = false;

			if (isWorker)
			{
				isBackgroundJobRun = TryRunBackgroundJob(system);
			}

			if (isBackgroundJobRun)
			{
				spinCount = 0;
				continue;
			}

			if (isWorker)
			{
				hasJustWoken = WaitForWork(system, fiberThread.m_ParkedFiberCount == 0);
			}
			else if (++spinCount < WAIT_SPINS_BEFORE_YIELD)
			{
				// the creator's loop runs only while its caller waits: back off like Wait
				JOBS_CPU_PAUSE();
			}
			else
			{
				std::this_thread::yield();
			}
		}
	}
#else
	void CreateFiberThreads(jobs::JobSystem&) {}

	void DestroyFiberThreads(jobs::JobSystem&) {}

	FiberThread* CurrentFiberThread(const jobs::JobSystem&)
	{
		return nullptr;
	}

	bool WaitBySuspending(jobs::JobSystem&, FiberThread&, jobs::Counter&)
	{
		return false;
	}

	bool WaitOnFiber(jobs::JobSystem&, FiberThread&, jobs::Counter&)
	{
		return false;
	}

	bool YieldToReadyFiber(jobs::JobSystem&)
	{
		return false;
	}

	void ResumeParkedWaiter(jobs::Counter&) {}
#endif

	// Runs one chunk of a ParallelFor. An exception must not leave a job (it would end the process, or unwind the caller while
	// other chunks still use its stack), so running out of memory is noted for ReportOutOfMemory.
	static void RunChunk(ChunkFunction function, void* context, u32 begin, u32 end, u32 chunk, std::atomic<bool>& isOutOfMemory)
	{
		PROFILE_ZONE("jobs::ParallelFor chunk");
#if defined(__cpp_exceptions)
		try
		{
			function(context, begin, end, chunk);
		}
		catch (const std::bad_alloc&)
		{
			isOutOfMemory.store(true, std::memory_order_relaxed);
		}
#else
		MARK_UNUSED(isOutOfMemory);
		function(context, begin, end, chunk);
#endif
	}

	// After the wait for all chunks (which makes their writes visible): hands a chunk's std::bad_alloc to the caller.
	static void ReportOutOfMemory(const std::atomic<bool>& isOutOfMemory)
	{
#if defined(__cpp_exceptions)
		if (isOutOfMemory.load(std::memory_order_relaxed)) [[unlikely]]
		{
			throw std::bad_alloc();
		}
#else
		MARK_UNUSED(isOutOfMemory);
#endif
	}

	// Eager submission, SubmitBatch at a time: builds the jobs in a stack array instead of one Submit each.
	static void SubmitBatchedChunks(
		jobs::JobSystem& system,
		const char* name,
		ChunkFunction function,
		void* context,
		u32 count,
		u32 minimumItemsPerJob,
		u32 chunkCount,
		jobs::Counter& counter,
		std::atomic<bool>& isOutOfMemory
	)
	{
		jobs::Job batch[PARALLEL_FOR_BATCH_JOB_COUNT];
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
				[function, context, begin, end, chunk, &isOutOfMemory]()
				{
					RunChunk(function, context, begin, end, chunk, isOutOfMemory);
				}
			);

			if (filledCount == PARALLEL_FOR_BATCH_JOB_COUNT || chunk + 1 == chunkCount)
			{
				SubmitBatch(system, batch, filledCount);
				filledCount = 0;
			}
		}

		Wait(system, counter);
	}

	// Non-template body of ParallelFor (keeps the code out of every instantiation). Called with a type-erased chunk
	// function and a pointer to the caller's lambda. Blocks until all chunks ran, so `ctx` and the local Counter stay alive
	// for every job; that is the lifetime rule the Counter comment in JobSystem.h relies on.
	void ParallelForErased(
		jobs::JobSystem* systemPointer,
		const char* name,
		u32 count,
		u32 minimumItemsPerJob,
		ChunkFunction function,
		void* context
	)
	{
		if (systemPointer != nullptr)
		{
			JobThreadStats& callerStats = systemPointer->m_ThreadStats[CurrentThreadIndex(*systemPointer)];
			callerStats.m_ParallelForCallCount.fetch_add(1, std::memory_order_relaxed);
			callerStats.m_ParallelForItemCount.fetch_add(count, std::memory_order_relaxed);
		}

		if (count == 0)
		{
			return;
		}

		// Clamped to [1, count]: 0 means 1, and a minimumItemsPerJob above the count is one chunk of `count` items.
		minimumItemsPerJob = std::clamp(minimumItemsPerJob, 1u, count);
		const u32 chunkCount = ComputeChunkCount(count, minimumItemsPerJob);

		if (chunkCount == 1 || systemPointer == nullptr || systemPointer->m_WorkerThreadCount == 0)
		{
			// Not worth a job: run the chunks here, in order (this is also the inline-mode and the no-system path).
			for (u32 chunk = 0; chunk < chunkCount; ++chunk)
			{
				PROFILE_ZONE("jobs::ParallelFor chunk");
				const ChunkRange range = ComputeChunkRange(chunk, minimumItemsPerJob, count);
				function(context, range.m_Begin, range.m_End, chunk);
			}

			return;
		}

		jobs::JobSystem& system = *systemPointer;
		std::atomic<bool> isOutOfMemory{ false };

		if (system.m_ParallelForType == jobs::ParallelForType::LAZY_BINARY_SPLITTING)
		{
			jobs::Counter counter;
			const RangeJob task
			{
				.m_System = &system,
				.m_Name = name,
				.m_ChunkFunction = function,
				.m_Context = context,
				.m_Count = count,
				.m_MinimumItemsPerJob = minimumItemsPerJob,
				.m_Counter = &counter,
				.m_IsOutOfMemory = &isOutOfMemory,
			};

			RunRange(&task, 0, chunkCount);
			Wait(system, counter);
			ReportOutOfMemory(isOutOfMemory);

			return;
		}

		jobs::Counter counter;

		if (SubmitsChunksInBatches(system))
		{
			SubmitBatchedChunks(system, name, function, context, count, minimumItemsPerJob, chunkCount, counter, isOutOfMemory);
			ReportOutOfMemory(isOutOfMemory);

			return;
		}

		for (u32 chunk = 0; chunk < chunkCount; ++chunk)
		{
			const ChunkRange range = ComputeChunkRange(chunk, minimumItemsPerJob, count);
			const u32 begin = range.m_Begin;
			const u32 end = range.m_End;
			// `function` and `context` stay valid because this function does not return before Wait() below.
			Submit
			(
				system,
				name,
				&counter,
				[function, context, begin, end, chunk, &isOutOfMemory]()
				{
					RunChunk(function, context, begin, end, chunk, isOutOfMemory);
				}
			);
		}

		// The submitting thread works through its own chunks (at the back of its own queue) while it waits.
		Wait(system, counter);
		ReportOutOfMemory(isOutOfMemory);
	}

	// ParallelForType::LAZY_BINARY_SPLITTING (lazy binary splitting). Splitting only when our own queue is empty means a half is
	// offered exactly when the previous one was taken, i.e. when some thread is idle; with every thread busy, a range
	// runs its chunks back to back without creating jobs. Chunk indices and bounds are the same as in EagerChunks.
	static void RunRangeChunks(const RangeJob* task, u32 first, u32 last)
	{
		jobs::JobSystem& system = *task->m_System;
		const u32 self = OwnQueueIndex(system);

		while (first < last)
		{
			bool isSplitDue = last - first > 1;

			if (isSplitDue)
			{
				isSplitDue = IsQueueEmpty(system, self);
			}

			if (isSplitDue)
			{
				const u32 middle = first + (last - first) / 2;
				Submit
				(
					system,
					task->m_Name,
					task->m_Counter,
					[task, middle, last]()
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

	// Running out of memory is caught once per range and not once per chunk, which would cost some nanoseconds for each. The
	// chunks left in the range do not run then; the caller of ParallelFor gets the exception anyway.
	void RunRange(const RangeJob* task, u32 first, u32 last)
	{
#if defined(__cpp_exceptions)
		try
		{
			RunRangeChunks(task, first, last);
		}
		catch (const std::bad_alloc&)
		{
			task->m_IsOutOfMemory->store(true, std::memory_order_relaxed);
		}
#else
		RunRangeChunks(task, first, last);
#endif
	}

	// Sums the per-thread blocks. Relaxed reads, so a call made while jobs run is a snapshot, not a consistent cut.
	JobStats GetJobStats(const jobs::JobSystem& system)
	{
		JobStats total;

		for (u32 i = 0; i <= system.m_QueueCount; ++i)
		{
			total.m_ExecutedCount += system.m_ThreadStats[i].m_ExecutedCount.load(std::memory_order_relaxed);

			total.m_StealCount += system.m_ThreadStats[i].m_StealCount.load(std::memory_order_relaxed);

			total.m_FailedStealCount += system.m_ThreadStats[i].m_FailedStealCount.load(std::memory_order_relaxed);

			total.m_OverflowQueuedCount += system.m_ThreadStats[i].m_OverflowQueuedCount.load(std::memory_order_relaxed);

			total.m_ParallelForCallCount += system.m_ThreadStats[i].m_ParallelForCallCount.load(std::memory_order_relaxed);

			total.m_ParallelForItemCount += system.m_ThreadStats[i].m_ParallelForItemCount.load(std::memory_order_relaxed);
		}

		if (system.m_BlockingLane != nullptr)
		{
			total.m_BlockingExecutedCount = system.m_BlockingLane->m_ExecutedCount.load(std::memory_order_relaxed);

			total.m_ExecutedCount += total.m_BlockingExecutedCount;
		}

		if (system.m_BackgroundLane != nullptr)
		{
			total.m_BackgroundExecutedCount = system.m_BackgroundLane->m_ExecutedCount.load(std::memory_order_relaxed);
			total.m_BackgroundLockCount = system.m_BackgroundLane->m_LockCount.load(std::memory_order_relaxed);

			total.m_ExecutedCount += total.m_BackgroundExecutedCount;
		}

		return total;
	}

	// ---- Default policy and names -------------------------------------------------------------------------------------------
	// The default policy is a function-local static: it is read from a JobSystemDesc default member initialiser, which can run
	// during another translation unit's static initialisation, and a function-local static is built on first use.
} // namespace jobs

namespace
{
	// The environment variable the first DefaultJobPolicy() read applies, so any test or tool can run under another method with
	// no rebuild (`PRISMLAB_JOB_POLICY=pfor=lazy,blocking=0 engine_jobs_tests`).
	constexpr const char* JOB_POLICY_ENVIRONMENT_VARIABLE = "PRISMLAB_JOB_POLICY";

	// One row of a name table: the text ParseJobPolicy reads and DescribeJobPolicy writes, and the enumerator's number.
	// Rows of a method that JOBS_ENABLE_VARIANTS leaves out are absent, so a name this build lacks is "unknown" and unparsable.
	struct PolicyName
	{
		std::string_view m_Name;
		u8 m_Value;
	};

	constexpr PolicyName QUEUE_NAMES[] =
	{
#if JOBS_ENABLE_VARIANTS
		{ .m_Name = "spin", .m_Value = static_cast<u8>(jobs::JobQueueType::SPIN_LOCKED_DEQUE) },
		{ .m_Name = "shared_ring",
			.m_Value = static_cast<u8>(jobs::JobQueueType::SHARED_RING_BUFFER) },
#endif
		{ .m_Name = "chase_lev", .m_Value = static_cast<u8>(jobs::JobQueueType::CHASE_LEV_DEQUE) },
	};

	constexpr PolicyName WAKE_NAMES[] =
	{
#if JOBS_ENABLE_VARIANTS
		{ .m_Name = "condvar", .m_Value = static_cast<u8>(jobs::JobWakeType::CONDITION_VARIABLE) },
#endif
		{ .m_Name = "futex", .m_Value = static_cast<u8>(jobs::JobWakeType::WAIT_ON_ADDRESS) },
	};

	constexpr PolicyName PARALLEL_FOR_NAMES[] =
	{
#if JOBS_ENABLE_VARIANTS
		{ .m_Name = "per_chunk",
			.m_Value = static_cast<u8>(jobs::ParallelForType::ONE_JOB_PER_CHUNK) },
		{ .m_Name = "batched",
			.m_Value = static_cast<u8>(jobs::ParallelForType::ONE_JOB_PER_CHUNK_BATCHED) },
#endif
		{ .m_Name = "lazy",
			.m_Value = static_cast<u8>(jobs::ParallelForType::LAZY_BINARY_SPLITTING) },
	};

	constexpr PolicyName WAIT_NAMES[] =
	{
		{ .m_Name = "help", .m_Value = static_cast<u8>(jobs::JobWaitType::HELP) },
#if JOBS_ENABLE_VARIANTS
		{ .m_Name = "fiber", .m_Value = static_cast<u8>(jobs::JobWaitType::SUSPEND_FIBER) },
#endif
	};

	template <std::size_t RowCount>
	const char* NameOf(const PolicyName (&names)[RowCount], u8 value)
	{
		for (const PolicyName& row : names)
		{
			if (row.m_Value == value)
			{
				return row.m_Name.data(); // every name is a string literal, so it is terminated
			}
		}

		return "unknown";
	}

	template <std::size_t RowCount>
	bool ValueOf(const PolicyName (&names)[RowCount], std::string_view name, u8& value)
	{
		for (const PolicyName& row : names)
		{
			if (row.m_Name == name)
			{
				value = row.m_Value;

				return true;
			}
		}

		return false;
	}

	// A plain decimal number of at most 9 digits (no sign, no space): what `blocking` and `background` take.
	bool ParseCount(std::string_view text, u32& count)
	{
		// 999,999,999 fits in u32; longer is a typo, not a thread count
		constexpr std::size_t MAXIMUM_DIGIT_COUNT = 9;

		const std::size_t textSize = text.size();

		if (textSize == 0 || textSize > MAXIMUM_DIGIT_COUNT)
		{
			return false;
		}

		u32 value = 0;

		for (const char digit : text)
		{
			if (digit < '0' || digit > '9')
			{
				return false;
			}

			value = value * 10 + static_cast<u32>(digit - '0');
		}

		count = value;

		return true;
	}

	// Applies one `key=value` item to `result`; false when the key, the value or the number is not accepted.
	bool ApplyPolicyItem(jobs::JobPolicy& result, std::string_view key, std::string_view value)
	{
		u8 method = 0;
		u32 count = 0;

		if (key == "queue")
		{
			const bool isNameKnown = ValueOf(QUEUE_NAMES, value, method);

			if (isNameKnown)
			{
				result.m_QueueType = static_cast<jobs::JobQueueType>(method);
			}

			return isNameKnown;
		}

		if (key == "wake")
		{
			const bool isNameKnown = ValueOf(WAKE_NAMES, value, method);

			if (isNameKnown)
			{
				result.m_WakeType = static_cast<jobs::JobWakeType>(method);
			}

			return isNameKnown;
		}

		if (key == "pfor")
		{
			const bool isNameKnown = ValueOf(PARALLEL_FOR_NAMES, value, method);

			if (isNameKnown)
			{
				result.m_ParallelForType = static_cast<jobs::ParallelForType>(method);
			}

			return isNameKnown;
		}

		if (key == "wait")
		{
			const bool isNameKnown = ValueOf(WAIT_NAMES, value, method);

			if (isNameKnown)
			{
				result.m_WaitType = static_cast<jobs::JobWaitType>(method);
			}

			return isNameKnown;
		}

		const bool isCountParsed = ParseCount(value, count);

		if (!isCountParsed)
		{
			return false;
		}

		if (key == "blocking" && count <= jobs::MAXIMUM_BLOCKING_THREAD_COUNT)
		{
			result.m_BlockingThreadCount = count;

			return true;
		}

		if (key == "background" && count <= jobs::MAXIMUM_LANE_QUEUE_CAPACITY)
		{
			result.m_BackgroundQueueCapacity = count;

			return true;
		}

		if (key == "backstop" && count <= jobs::MAXIMUM_WAKE_BACKSTOP_MILLISECONDS)
		{
			result.m_WakeBackstopMilliseconds = count;

			return true;
		}

		// unknown key, unknown or unavailable value, empty value
		return false;
	}

	jobs::JobPolicy& MutableDefaultJobPolicy()
	{
		static jobs::JobPolicy policy = []
		{
			jobs::JobPolicy initial;
			const char* text = std::getenv(JOB_POLICY_ENVIRONMENT_VARIABLE);

			bool isPolicyValid = true;

			if (text != nullptr)
			{
				isPolicyValid = ParseJobPolicy(text, initial, initial);
			}

			if (!isPolicyValid)
			{
				std::fprintf
				(
					stderr,
					"%s=\"%s\" is not a job policy; using the defaults\n",
					JOB_POLICY_ENVIRONMENT_VARIABLE,
					text
				);
			}

			return initial;
		}();

		return policy;
	}
} // namespace

namespace jobs
{

	const jobs::JobPolicy& DefaultJobPolicy()
	{
		return MutableDefaultJobPolicy();
	}

	void SetDefaultJobPolicy(const jobs::JobPolicy& policy)
	{
		MutableDefaultJobPolicy() = policy;
	}

	const char* JobQueueTypeName(jobs::JobQueueType type)
	{
		return NameOf(QUEUE_NAMES, static_cast<u8>(type));
	}

	const char* JobWakeTypeName(jobs::JobWakeType type)
	{
		return NameOf(WAKE_NAMES, static_cast<u8>(type));
	}

	const char* ParallelForTypeName(jobs::ParallelForType type)
	{
		return NameOf(PARALLEL_FOR_NAMES, static_cast<u8>(type));
	}

	const char* JobWaitTypeName(jobs::JobWaitType type)
	{
		return NameOf(WAIT_NAMES, static_cast<u8>(type));
	}

	const char* DescribeJobPolicy(const jobs::JobPolicy& policy, char* buffer, u32 capacity)
	{
		if (capacity == 0)
		{
			return buffer;
		}

		std::snprintf
		(
			buffer,
			capacity,
			"queue=%s,wake=%s,pfor=%s,wait=%s,blocking=%u,background=%u",
			JobQueueTypeName(policy.m_QueueType),
			JobWakeTypeName(policy.m_WakeType),
			ParallelForTypeName(policy.m_ParallelForType),
			JobWaitTypeName(policy.m_WaitType),
			policy.m_BlockingThreadCount,
			policy.m_BackgroundQueueCapacity
		);

		// the backstop is named only when it is on, so the default text does not name it
		const u32 length = static_cast<u32>(std::strlen(buffer));

		if (policy.m_WakeBackstopMilliseconds != 0 && length < capacity)
		{
			std::snprintf(buffer + length, capacity - length, ",backstop=%u", policy.m_WakeBackstopMilliseconds);
		}

		return buffer;
	}

	bool ParseJobPolicy(const char* text, const jobs::JobPolicy& base, jobs::JobPolicy& policy)
	{
		jobs::JobPolicy result = base;
		const std::string_view all = text != nullptr ? std::string_view(text) : std::string_view();
		std::size_t position = 0;

		while (position < all.size())
		{
			std::size_t end = all.find(',', position);
			end = end == std::string_view::npos ? all.size() : end;
			const std::string_view item = all.substr(position, end - position);
			position = end + 1;
			const std::size_t equals = item.find('=');

			if (equals == std::string_view::npos)
			{
				return false;
			}

			const std::string_view key = item.substr(0, equals);
			const std::string_view value = item.substr(equals + 1);

			if (!ApplyPolicyItem(result, key, value))
			{
				// unknown key, unknown or unavailable value, empty value; `policy` stays as it was
				return false;
			}
		}

		policy = result;

		return true;
	}
} // namespace jobs
