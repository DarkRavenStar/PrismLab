// Source/Jobs/JobSystemSetup.cpp
// Creates and destroys a JobSystem: its queue rows and lanes, its worker and blocking threads and its fiber threads.
// Everything here runs at start-up or shutdown; the scheduler itself is JobSystem.cpp.

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <new>
#include <thread>
#include <utility>

#include "Jobs/JobSystem.h"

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
#include "Core/StdAllocator.h"
#include "Jobs/JobSystemParts.h"
#include "Jobs/JobSystemTypes.h"
#include "Platform/ThreadQos.h"
#include "Profile/Profile.h"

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

	// JobQueueType::SHARED_RING_BUFFER: the one ring holds this many per-thread capacities (see AllocateSharedRing).
	constexpr u32 SHARED_RING_CAPACITY_MULTIPLIER = 4;

	inline bool WaitsBySuspendingFibers(const jobs::JobSystem& system)
	{
#if JOBS_ENABLE_VARIANTS
		return system.m_WaitType == jobs::JobWaitType::SUSPEND_FIBER;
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

	// Source of JobSystem::m_SystemId; 0 is never handed out, so an untouched slot matches no system.
	std::atomic<u64> g_NextSystemId{ 1 };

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
} // namespace

namespace jobs
{
	// Called by DestroyJobSystem and CreateJobSystem, defined below them.
	// The destructor's second half: stops the blocking threads after the workers have joined.
	static void StopBlockingLane(jobs::JobSystem& system);
	static void CreateFiberThreads(jobs::JobSystem& system);
	static void DestroyFiberThreads(jobs::JobSystem& system);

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
	static u32 __stdcall JobThreadEntry(void* argument)
#else
	static void* JobThreadEntry(void* argument)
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
	static void StartThreadOrAbort(JobThread& thread)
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

	static void JoinThreadOrAbort(JobThread& thread)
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

		ClaimCreatorThreadSlot(system);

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
	static void CreateLanes
	(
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
	static void StartWorkerThreads
	(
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
} // namespace jobs

namespace
{
	// The first part of DestroyJobSystem: raises m_ShouldQuit, wakes every sleeping worker and joins them all.
	void WakeAndJoinWorkers(jobs::JobSystem& system)
	{
		system.m_ShouldQuit.store(true);

		if (SleepsOnFutex(system))
		{
			// seq_cst after the quit store: a sleeper whose epoch read sees this bump also sees m_ShouldQuit (WorkerMain).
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
	// Stops the workers and frees everything.
	//
	// Queued and running jobs:
	//   - Jobs still queued are dropped, never run: callers Wait() on their counters first.
	//   - A worker that is in the middle of a job finishes it before it sees m_ShouldQuit.
	//
	// Order: workers first, blocking threads second.
	//   - A running worker job may still call SubmitBlocking (a broken contract, which asserts).
	//   - So the blocking lane must outlive every worker. Freeing it first would be a use after free.
	//   - A running blocking job that submits normal jobs and waits needs no worker: Wait runs them on its own thread.
	//
	// Not analysed:
	//   - The rings are freed after every worker has joined, so no thread can take a queue lock or a lane mutex.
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

		ReleaseCreatorThreadSlot(system);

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
	static void StopBlockingLane(jobs::JobSystem& system)
	{
		if (system.m_BlockingLane == nullptr)
		{
			return;
		}

		BlockingJobQueue& lane = *system.m_BlockingLane;
		core::StdVector<jobs::Counter*> droppedCounters
		{
			core::StdAllocator<jobs::Counter*>(system.m_Allocator
			),
		};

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

#if JOBS_HAS_FIBERS
	static void CreateFiberThreads(jobs::JobSystem& system)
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
	static void DestroyFiberThreads(jobs::JobSystem& system)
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
#else
	static void CreateFiberThreads(jobs::JobSystem&) {}

	static void DestroyFiberThreads(jobs::JobSystem&) {}
#endif
} // namespace jobs
