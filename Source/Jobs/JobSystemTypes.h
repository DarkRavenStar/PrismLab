// Source/Jobs/JobSystemTypes.h
// The rows a JobSystem works on. JobSystem (JobSystem.h) points at arrays of these.
//
// What is here:
//   - One queue and one statistics block per thread.
//   - The shared ring and the lanes (overflow, blocking, background).
//   - The sleep state and the fiber records.
//   - Plain records. The code that reads and writes them is the free functions in JobSystem.cpp and JobSystemSetup.cpp.
//
// Who includes it:
//   - The JobSystem*.cpp files, tests that look at a queue, and anyone who wants to read the rows in code.
//
// Debugger:
//   - It needs no include.
//   - Source/Jobs/Jobs.natvis (Visual Studio, VS Code cppvsdbg) and GDB/JobsPrinters.py (gdb) cover it.
//   - They show a JobQueue's live range as Job rows, because the Chase-Lev slots are atomic words and unreadable raw.
//
// Why it is apart from JobSystem.h:
//   - The lanes hold a std::mutex, a std::condition_variable and a std::deque.
//   - Every module that submits a job includes JobSystem.h.

#pragma once

#include <atomic>
#include <condition_variable>
#include <deque>
#include <mutex>

#include "Core/StdAllocator.h"
#include "Core/ThreadSafety.h"
#include "Jobs/JobSystem.h"

namespace jobs
{
	namespace fiber
	{
		struct FiberContext;
	}

#if defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable : 4324) // "structure was padded due to alignment specifier": the padding is intentional
#endif

	// The lock of a spin-locked queue. 1 = held.
	// Used by JobQueueType::SPIN_LOCKED_DEQUE, and by the foreign-thread queue in CHASE_LEV_DEQUE mode.
	//
	// Why a lock at all:
	//   - The critical section is one 64-byte copy and two index updates, so a test-and-set spin lock is cheap.
	//   - Thieves only try-lock (never block).
	//
	// Measuring:
	//   - JOBS_MUTEX_QUEUES swaps in std::mutex so the two can be measured against each other.
	//   - See Docs/Modules/Jobs.md, "Measurements".
	//   - It must then be defined for every file that includes this one.
	//
	// The functions are in JobSystem.cpp (LockQueue, TryLockQueue, UnlockQueue).
	struct CORE_CAPABILITY("queue lock") QueueLock
	{
#if defined(JOBS_MUTEX_QUEUES)
		std::mutex m_Mutex;
#else
		std::atomic<u32> m_LockedFlag{ 0 };
#endif
	};

	// One Chase-Lev slot: the 64-byte job as eight atomic words. A thief reads a slot BEFORE its CAS on `m_Top` decides
	// whether the job is its own, so the owner may be rewriting that slot at the same moment (the ring wrapped). With plain
	// memory that read is a data race (undefined behaviour); with relaxed atomic words it is defined, and the torn copy is
	// thrown away when the CAS fails. On x86-64 a relaxed 8-byte load or store is a plain mov.
	inline constexpr u32 JOB_WORD_COUNT = JOB_SIZE_BYTES / sizeof(u64);

	struct alignas(CACHE_LINE_BYTES) JobSlot
	{
		std::atomic<u64> m_Words[JOB_WORD_COUNT];
	};

	// One deque per thread.
	//
	// Ends:
	//   - The owner pushes and pops at the BACK (LIFO: the job it just created is probably still hot in cache).
	//   - Thieves take from the FRONT (FIFO: the oldest job is usually the biggest, e.g. a system that will fan out).
	//   - alignas keeps two queues off one cache line, otherwise a thief spinning on one lock slows another thread's push.
	//
	// Layouts: two in one row, one used per queue (IsLockedQueue in JobSystemParts.h decides).
	//
	// Spin-locked ring (first cache line):
	//   - m_Tail - m_Head is the number of queued jobs.
	//     u32 wrap-around is harmless, only the difference and the masked index are used.
	//   - It is full when that difference exceeds m_IndexMask.
	//   - m_Head, m_Tail and m_Ring are touched only while holding m_Lock.
	//
	// Chase-Lev deque:
	//   - Jobs live at indices [m_Top, m_Bottom) of m_Slots.
	//   - Each index sits on a line of its own.
	//   - Thieves CAS m_Top while the owner writes m_Bottom on every push.
	//   - One shared line would make every push pay for the thieves' traffic.
	//
	// m_IndexMask, m_Ring and m_Slots are set once by CreateJobSystem.
	struct alignas(CACHE_LINE_BYTES) JobQueue
	{
		QueueLock m_Lock;
		// approximate count, read without the lock by idle workers deciding whether to sleep
		std::atomic<u32> m_JobCount
		{
			0,
		};

		u32 m_Head CORE_GUARDED_BY(m_Lock) = 0; // grows on steal; slot = index & m_IndexMask

		u32 m_Tail CORE_GUARDED_BY(m_Lock) = 0; // grows on push
		u32 m_IndexMask = 0;
		Job* m_Ring CORE_GUARDED_BY(m_Lock) = nullptr; // spin-locked layout only

		// Signed so that the owner's tentative m_Bottom - 1 may drop below m_Top while it races a thief for the last job.
		alignas(CACHE_LINE_BYTES) std::atomic<i64> m_Top{ 0 };
		alignas(CACHE_LINE_BYTES) std::atomic<i64> m_Bottom{ 0 };
		// the owner's last reading of m_Top (see ChaseLevPush); same line as m_Bottom
		i64 m_OwnerTop = 0;
		JobSlot* m_Slots = nullptr; // Chase-Lev layout only
	};

	// JobQueueType::SHARED_RING_BUFFER: one cell of Dmitry Vyukov's bounded MPMC queue. The sequence number says whose turn
	// it is: `position` means free for the producer that reserves that position, `position + 1` means filled for its
	// consumer. A cell is 128 bytes (sequence + 64-byte job, padded to two lines) so neighbouring cells written by
	// different threads do not share a line.
	struct alignas(CACHE_LINE_BYTES) RingCell
	{
		std::atomic<u64> m_Sequence{ 0 };
		Job m_Job;
	};

	// JobQueueType::SHARED_RING_BUFFER: no per-thread deques; every thread pushes to and pops from this one ring (FIFO).
	// Producers and consumers each CAS one shared position counter, so all threads meet on two cache lines.
	struct SharedRingBuffer
	{
		alignas(CACHE_LINE_BYTES) std::atomic<u64> m_EnqueuePosition{ 0 };
		alignas(CACHE_LINE_BYTES) std::atomic<u64> m_DequeuePosition{ 0 };
		alignas(CACHE_LINE_BYTES) u64 m_IndexMask = 0;
		RingCell* m_Cells = nullptr; // m_IndexMask + 1 cells
	};

	// ParallelForType::LAZY_BINARY_SPLITTING: what every range job of one ParallelFor shares. It lives on the caller's
	// stack, which stays alive because ParallelForErased waits for the counter before returning.
	struct RangeJob
	{
		JobSystem* m_System = nullptr;
		const char* m_Name = nullptr;
		ChunkFunction m_ChunkFunction = nullptr;
		void* m_Context = nullptr;
		u32 m_Count = 0;
		u32 m_MinimumItemsPerJob = 1;
		Counter* m_Counter = nullptr;
		std::atomic<bool>* m_IsOutOfMemory = nullptr; // set by a chunk that ended with std::bad_alloc
	};

	// One block per thread, each thread writing only its own, so the relaxed increments never bounce a cache line.
	// GetJobStats sums them. The counters are atomic only so that GetJobStats may read them from another thread.
	struct alignas(CACHE_LINE_BYTES) JobThreadStats
	{
		std::atomic<u64> m_ExecutedCount{ 0 };
		std::atomic<u64> m_StealCount{ 0 };
		std::atomic<u64> m_FailedStealCount{ 0 };
		std::atomic<u64> m_OverflowQueuedCount{ 0 };
		std::atomic<u64> m_ParallelForCallCount{ 0 };
		std::atomic<u64> m_ParallelForItemCount{ 0 };
	};

	// JobWaitType::SUSPEND_FIBER: one fiber of one thread (a pooled fiber, or the thread's own context). It is parked while
	// its job waits on a counter, and is then resumed only by its owner thread (fibers never change threads).
	struct SuspendedFiber
	{
		fiber::FiberContext* m_Context = nullptr;
		FiberThread* m_Owner = nullptr;
		SuspendedFiber* m_NextReady = nullptr; // link in the owner's ready stack / list
	};

	// JobWaitType::SUSPEND_FIBER: the fiber state of one thread (the creator's or a worker's). Everything but the ready
	// stack is touched only by its own thread. A fiber cannot park or release itself while it still runs, so it leaves that
	// to the fiber that runs next (m_FiberToRelease, m_FiberToPark), which does it in FinishFiberSwitch.
	struct alignas(CACHE_LINE_BYTES) FiberThread
	{
		JobSystem* m_System = nullptr;
		u32 m_ThreadIndex = 0;
		// the thread's own context: the creator's caller, or the worker loop
		SuspendedFiber m_ThreadFiber;
		// null until the thread is a fiber (then fiber waits are possible)
		SuspendedFiber* m_RunningFiber = nullptr;
		SuspendedFiber* m_PooledFibers = nullptr; // m_FibersPerThread records, created on demand
		u32 m_CreatedFiberCount = 0;
		// stack of fibers ready to run the loop (a worker's own fiber can be one)
		SuspendedFiber** m_FreeFibers = nullptr;
		u32 m_FreeFiberCount = 0;
		// parked and not yet resumed; a worker with any never sleeps (nobody would wake it)
		u32 m_ParkedFiberCount = 0;
		SuspendedFiber* m_FiberToRelease = nullptr;
		SuspendedFiber* m_FiberToPark = nullptr;
		Counter* m_CounterToPark = nullptr;
		// owner only: ready fibers taken from m_ReadyStack, resumed one by one
		SuspendedFiber* m_ReadyList = nullptr;
#if defined(PRISMLAB_ADDRESS_SANITIZER_BUILD)
		// set during shutdown while pooled fibers are resumed one by one so each can leave through ExitFiber
		bool m_IsRetiringFibers = false;
#endif
		// Parked fibers whose counter is done, pushed by the job that finished the counter (any thread).
		alignas(CACHE_LINE_BYTES) std::atomic<SuspendedFiber*> m_ReadyStack{ nullptr };
	};

#if defined(_MSC_VER)
#pragma warning(pop)
#endif

	// SubmitBlocking's queue: a FIFO ring behind a mutex, served by JobSystem::m_BlockingThreads. A blocking job runs for
	// milliseconds to seconds, so the cost of the lock does not matter, and the threads sleep in the condition variable (no
	// polling) while nothing blocking is queued.
	struct BlockingJobQueue
	{
		core::Mutex m_Mutex;
		std::condition_variable m_HasWork;
		Job* m_Ring CORE_GUARDED_BY(m_Mutex) = nullptr;
		u32 m_Capacity = 0;
		u32 m_Head CORE_GUARDED_BY(m_Mutex) = 0;

		u32 m_QueuedCount CORE_GUARDED_BY(m_Mutex) = 0;
		bool m_ShouldQuit CORE_GUARDED_BY(m_Mutex) = false;
		std::atomic<u64> m_ExecutedCount{ 0 };
	};

	// SubmitBackground's queue: a FIFO ring behind a mutex, taken only by workers that have nothing else to run and by a
	// Wait on a counter with background jobs. A job here runs for at least hundreds of microseconds, so the lock is never
	// the cost, and the deques stay as they are: a worker looks at this lane only once its ordinary pop has failed.
	struct BackgroundJobQueue
	{
		core::Mutex m_Mutex;
		Job* m_Ring CORE_GUARDED_BY(m_Mutex) = nullptr;
		u32 m_Capacity = 0;
		u32 m_Head CORE_GUARDED_BY(m_Mutex) = 0;
		u32 m_WorkerLimit = 1;
		// written under m_Mutex; idle workers read it without the lock
		std::atomic<u32> m_QueuedCount
		{
			0,
		};
		std::atomic<u32> m_RunningCount{ 0 }; // workers inside TryRunBackgroundJob
		std::atomic<u64> m_ExecutedCount{ 0 };
		// Times m_Mutex was taken (submit and pop); written under m_Mutex, read by GetJobStats. A test uses it to show that a
		// Wait on an empty lane does not lock.
		std::atomic<u64> m_LockCount{ 0 };
	};

	// A push that finds its ring full puts the jobs that did not fit here.
	//
	// Why:
	//   - No job runs before the rest of its batch is queued.
	//   - Running one on the submitter would hang if it waited for a later job of the same batch, which is not queued yet.
	//
	// Use:
	//   - It is unbounded and behind a mutex.
	//   - It is used only when a ring of DEFAULT_QUEUE_CAPACITY is full, so the lock is never on the common path.
	//   - Every thread takes from it (TryPopJob) right after its own deque, before stealing.
	struct OverflowLane
	{
		explicit OverflowLane(core::Allocator allocator)
			: m_Jobs(core::StdAllocator<Job>(allocator)) {}

		core::Mutex m_Mutex;
		std::deque<Job, core::StdAllocator<Job>> m_Jobs CORE_GUARDED_BY(m_Mutex); // FIFO
		// written under m_Mutex; read without the lock to skip an empty list
		std::atomic<u32> m_QueuedCount
		{
			0,
		};
	};

	// Idle workers wait here (JobWakeType::CONDITION_VARIABLE). Shared by all workers; only touched when a worker goes to
	// sleep or is woken, never on the hot submit / pop path (which only reads m_SleeperCount and m_IsWakePending).
	struct SleepState
	{
		core::Mutex m_Mutex;
		std::condition_variable m_ConditionVariable;
	};
} // namespace jobs
