// Source/Jobs/JobSystem.h
// Guide: Docs/Learn/03-JobSystem.md
// JobSystem: per-thread work-stealing deques, caller-owned counters, help-while-wait, inline mode (0 workers).
//
// Records:
//   - Job, Counter, JobStats, JobSystemDesc and JobSystem are plain records.
//   - The rows JobSystem points at (queues, per-thread counters, lanes) are in Jobs/JobSystemTypes.h.
//   - The behaviour is free functions (CreateJobSystem, Submit, Wait, ParallelFor, ...).
//   - The Submit / ParallelFor templates erase a lambda into one function pointer + payload.
//
// Rules they keep:
//   - A Counter must outlive its jobs.
//   - Queued jobs are dropped by DestroyJobSystem.
//   - Thread 0 is the creating thread.
//
// Model in short:
//   - Thread 0 = the thread that created the system, workers are 1..N, every thread has one ring deque.
//   - The owner pushes and pops at the back (LIFO).
//   - Thieves take from the front (FIFO), starting at a random victim.
//
// Variants picked by JobSystemDesc:
//   - JobQueueType: the deque is lock-free Chase-Lev (the default) or spin-locked, or all threads share one bounded ring.
//   - JobWakeType: idle workers sleep on a futex (the default) or a condition variable.
//   - ParallelForType: ParallelFor splits ranges in halves on demand (the default).
//     Or it submits every chunk up front, or in batches.
//   - The measurements for each are in Docs/Benchmarks/Jobs.md.
//
// Waiting:
//   - Wait() runs any job while it waits (help-while-wait), so nested parallelism cannot starve the pool.
//   - 0 workers = inline mode: Submit runs the job on the spot.
//   - See Docs/Modules/Jobs.md for the measurements.
//
// Who calls it:
//   - The application owns one (editor main) and passes it down.
//   - The render systems (RenderSystems.h), the material and asset systems and the graph evaluation use it.
//   - They take it through their context structs.

#pragma once

#include <atomic>
#include <new>
#include <thread>
#include <type_traits>
#include <vector>

#include "Core/Allocator.h"
#include "Core/BasicTypes.h"

// JOBS_ENABLE_VARIANTS selects which enumerators exist.
//
// Values:
//   - 1 adds the benchmark-only enumerators below, so JobsBench and the variant tests can name them.
//   - They are SPIN_LOCKED_DEQUE, SHARED_RING_BUFFER, CONDITION_VARIABLE, ONE_JOB_PER_CHUNK, ONE_JOB_PER_CHUNK_BATCHED
//     and SUSPEND_FIBER.
//   - 0, the default and production configuration, leaves only the measured best of each choice.
//
// Build:
//   - Only the VALUES depend on it: JobSystemDesc, JobPolicy and JobSystem have the same fields and layout either way.
//   - That keeps one definition on every target (ODR).
//   - CMake sets it for every user of engine::jobs at once (ENGINE_JOBS_ENABLE_VARIANTS).
//     The library and its callers must agree.
#ifndef JOBS_ENABLE_VARIANTS
#define JOBS_ENABLE_VARIANTS 0
#endif

namespace jobs
{
	// A job is one fixed record: 3 pointers + 40 bytes of captured state. The queues are plain arrays of these rows, so
	// pushing, popping and stealing are 64-byte copies and one job is exactly one cache line. There is no heap allocation
	// per job: std::function + shared_ptr would cost a heap allocation plus atomic refcount traffic (a few hundred ns) each.
	// A lambda that needs more than JOB_CAPTURED_DATA_BYTES captures a pointer to a struct the caller keeps alive
	// (ParallelFor does that for you).
	inline constexpr u32 JOB_SIZE_BYTES = 64;
	inline constexpr u32 JOB_CAPTURED_DATA_BYTES = 40;
	// Used by JobSystem.cpp to align each queue and each stats block, so two threads never share a cache line (false sharing).
	inline constexpr u32 CACHE_LINE_BYTES = 64;
	// Per-thread ring size (power of two). The jobs of a push that finds its ring full go to an unbounded overflow list
	// that every thread takes from; nothing runs on the submitter before the whole batch is queued.
	inline constexpr u32 DEFAULT_QUEUE_CAPACITY = 4096;

	// Every job thread reserves this much: shader compiles are the deepest work on them.
	//
	// Peak stack of one compile:
	//   - Measured as Bench/JobsFrameBench.cpp measures a frame (a thread's own stack).
	//   - On Windows, Debug and Release alike.
	//   - DXC to DXIL: 1.09 MiB for a chain of 10,000 nodes (0.13 MiB for 1,000).
	//   - DXC to SPIR-V 0.12 MiB, glslang 0.06 MiB.
	//   - glslang is 0.16 MiB under AddressSanitizer on Linux, where there is no DXC.
	//   - Lowering and emitting: 0.01 MiB.
	//
	// Limits:
	//   - Only address space is reserved, and it holds the redzones of the sanitizer builds too.
	//   - material::MAX_SHADER_INSTRUCTIONS keeps a compile under half of it.
	inline constexpr u32 JOB_THREAD_STACK_BYTES = 8u * 1024u * 1024u;

	// Number of unfinished jobs in a group.
	//
	// Lifetime:
	//   - The caller owns it (stack, member, pool): no shared_ptr, no allocation.
	//   - It must outlive every job submitted with it, which Wait() guarantees.
	//   - When several threads or jobs wait on one counter, it must outlive every one of those Wait calls.
	//   - It reads zero exactly when all are done.
	//
	// How it works:
	//   - DOD: two counts and a waiter pointer, no ownership logic.
	//   - SubmitJob adds one per job, RunJob subtracts it on return.
	//   - Inline mode never increments it, so it always reads "done" there.
	//
	// JobWaitType::SUSPEND_FIBER only:
	//   - A fiber parked in Wait() adds COUNTER_WAITER_BIT to m_PendingCount and leaves itself in m_SuspendedWaiter.
	//   - The job that brings the count back to that flag alone resumes it (JobSystem.cpp).
	struct Counter
	{
		std::atomic<i32> m_PendingCount{ 0 };
		// How many of the pending jobs are background jobs (SubmitBackground): while it is not 0, a Wait on this counter
		// may run jobs of the background lane. Beside m_PendingCount on purpose: it fills the padding before the pointer, so the record stays 16 bytes.
		std::atomic<i32> m_BackgroundPendingCount{ 0 };
		// JobSystem.cpp's SuspendedFiber record, set while the flag is in
		std::atomic<void*> m_SuspendedWaiter
		{
			nullptr,
		};
	};

	static_assert(sizeof(void*) != 8 || sizeof(Counter) == 16, "a counter stays two words: many are made per frame");
	// Counter::m_PendingCount holds the pending job count in its low 29 bits (at most COUNTER_RESUMING_BIT - 1,
	// i.e. 2^29 - 1 pending jobs per counter) and two flag bits above it so the count never mixes with the flags.
	inline constexpr i32 COUNTER_WAITER_BIT = 1 << 30;
	// JobWaitType::SUSPEND_FIBER only: set beside COUNTER_WAITER_BIT while one job resumes the parked waiter. Jobs added
	// to the counter and finished in that moment then count down to the two flags and leave the waiter alone.
	inline constexpr i32 COUNTER_RESUMING_BIT = 1 << 29;
	static_assert(COUNTER_WAITER_BIT == 2 * COUNTER_RESUMING_BIT, "waiter bit must sit directly above resuming bit");

	inline bool IsCounterDone(const Counter& counter)
	{
		// acquire pairs with the release in job completion: everything the jobs wrote is visible after this returns true.
		return counter.m_PendingCount.load(std::memory_order_acquire) == 0;
	}

	// The choices below differ only in cost, never in results. The measured best of each is always there; the others exist
	// only when JOBS_ENABLE_VARIANTS is 1 (JobsBench, the variant tests, Docs/Benchmarks/Jobs.md), so a production build
	// has one configuration to test and to reason about.

	// Where queued jobs live.
	// The explicit numbers keep every enumerator's value the same whether JOBS_ENABLE_VARIANTS is on or off.
	enum class JobQueueType : u8
	{
#if JOBS_ENABLE_VARIANTS
		SPIN_LOCKED_DEQUE =
			0, // one ring deque per thread behind a test-and-set lock; thieves only try-lock (the baseline design)
#endif
		CHASE_LEV_DEQUE = 1, // one lock-free work-stealing deque per thread (Chase-Lev 2005 in the C11 form of Le et al. 2013)
#if JOBS_ENABLE_VARIANTS
		// One bounded lock-free MPMC ring shared by all threads (Vyukov), FIFO, nothing to steal. Not the default.
		//
		// Not for recursive fork-join (jobs that submit and Wait, like fib):
		//   - Wait() helps by taking the OLDEST queued job.
		//     In a recursion that is a high-level node that submits and waits again.
		//   - So the help-while-wait stack grows with the number of queued jobs instead of the recursion depth, and overflows.
		//   - fib(18) overflows on one worker.
		//   - The deque kinds pop their own newest job first, which keeps that stack as deep as the recursion.
		SHARED_RING_BUFFER = 2,
#endif
	};

	// How an idle worker sleeps and is woken.
	enum class JobWakeType : u8
	{
#if JOBS_ENABLE_VARIANTS
		CONDITION_VARIABLE = 0, // mutex + condition variable with a 2 ms timeout as a backstop (the baseline design)
#endif
		WAIT_ON_ADDRESS = 1, // std::atomic wait / notify on a wake epoch (WaitOnAddress on Windows, futex on Linux), no mutex
	};

	// How ParallelFor hands out its chunks.
	enum class ParallelForType : u8
	{
#if JOBS_ENABLE_VARIANTS
		ONE_JOB_PER_CHUNK = 0, // the caller submits one job per chunk, then waits (the baseline design)
#endif
		LAZY_BINARY_SPLITTING =
			1, // lazy binary splitting: a range gives away its upper half whenever its thread's queue is empty
#if JOBS_ENABLE_VARIANTS
		ONE_JOB_PER_CHUNK_BATCHED = 2, // one job per chunk like ONE_JOB_PER_CHUNK, submitted 64 at a time through SubmitBatch
#endif
	};

	// What Wait() does while the counter is not done.
	enum class JobWaitType : u8
	{
		// Run other queued jobs on the same stack (the baseline design). Cheap, but a wait inside a job nests the next
		// job on top of it, so the stack grows with the nesting of waits.
		HELP = 0,
#if JOBS_ENABLE_VARIANTS
		// A wait inside a job parks that job's fiber and the thread continues on another fiber from a per-thread pool;
		// the parked fiber resumes, on the same thread, once its counter is done. Stacks stay as deep as one job.
		// Windows fibers, or our own switch on x86-64 / AArch64 Linux, Android and OpenHarmony/HarmonyOS (Fiber.h); without a
		// backend (JOBS_HAS_FIBERS 0), and on threads that are neither the creator nor a worker, it falls back to HELP.
		// Not the default; measurements in Docs/Benchmarks/Jobs.md ("Fiber wait").
		SUSPEND_FIBER = 1,
#endif
	};

	// JobWaitType::SUSPEND_FIBER: stack of each pooled fiber (reserved address space; pages are committed on use).
	inline constexpr u32 DEFAULT_FIBER_STACK_SIZE = 256 * 1024;
	// JobWaitType::SUSPEND_FIBER: fibers a thread may create; when all are parked a wait falls back to helping.
	inline constexpr u32 DEFAULT_FIBERS_PER_THREAD = 128;

	// SubmitBlocking: threads that run long blocking jobs (a compiler child process, file IO) outside the work-stealing
	// pool, so they never hold a worker while short jobs wait. Two by default: enough to overlap one blocking job with
	// another without making the machine oversubscribed when both block on CPU-heavy children.
	inline constexpr u32 DEFAULT_BLOCKING_THREAD_COUNT = 2;
	// SubmitBlocking: jobs queued for the blocking threads; a submit that finds the queue full runs the job on the caller.
	inline constexpr u32 DEFAULT_BLOCKING_QUEUE_CAPACITY = 256;

	// SubmitBackground: the share of the workers that may run background jobs at once, a cap on low-priority
	// work, so frame-critical jobs always find a thread.
	inline constexpr u32 DEFAULT_BACKGROUND_WORKER_PERCENT = 75;
	// SubmitBackground: jobs queued for the background lane; a submit that finds the lane full runs the job on the caller.
	inline constexpr u32 DEFAULT_BACKGROUND_QUEUE_CAPACITY = 1024;

	// The largest values the policy and CreateJobSystem accept for the blocking thread count and the two lane
	// capacities. A job system allocates a ring of 64-byte jobs per lane and starts one thread per blocking thread, and
	// a failed allocation aborts: a value such as PRISMLAB_JOB_POLICY=background=999999999 would ask for 64 GB. ParseJobPolicy
	// rejects a larger value; CreateJobSystem lowers one that arrives through a JobSystemDesc.
	inline constexpr u32 MAXIMUM_BLOCKING_THREAD_COUNT = 64;
	inline constexpr u32 MAXIMUM_LANE_QUEUE_CAPACITY = 1u << 20;
	// The largest wake backstop (JobPolicy::m_WakeBackstopMilliseconds) the policy and CreateJobSystem accept: one second.
	inline constexpr u32 MAXIMUM_WAKE_BACKSTOP_MILLISECONDS = 1000;
	// The largest per-thread queue CreateJobSystem makes (a power of two); a larger JobSystemDesc::m_QueueCapacity is
	// lowered to it. Above 2^31 the round-up to a power of two would never end.
	inline constexpr u32 MAXIMUM_QUEUE_CAPACITY = 1u << 20;

	// The run-time choices that change cost and never change results, as one plain record.
	//
	// Defaults:
	//   - A JobSystemDesc takes its four method fields from the process-wide default policy (DefaultJobPolicy).
	//   - That policy starts as the measured best mixture.
	//   - The mixture: Chase-Lev deques, futex wake, lazy binary splitting, help-while-wait.
	//   - It also has 2 blocking threads and a 1024-job background lane.
	//
	// Changing it:
	//   - Once at start-up, with SetDefaultJobPolicy or the environment variable PRISMLAB_JOB_POLICY.
	//   - The variable is a comma-separated list such as "pfor=lazy,blocking=0" (see ParseJobPolicy).
	//   - Without JOBS_ENABLE_VARIANTS the only accepted method values are the defaults.
	//   - The variable can then change only `blocking`, `background` and `backstop`.
	struct JobPolicy
	{
		JobQueueType m_QueueType = JobQueueType::CHASE_LEV_DEQUE;
		JobWakeType m_WakeType = JobWakeType::WAIT_ON_ADDRESS;
		ParallelForType m_ParallelForType = ParallelForType::LAZY_BINARY_SPLITTING;
		JobWaitType m_WaitType = JobWaitType::HELP;
		// 0 = SubmitBlocking runs the job on the caller
		u32 m_BlockingThreadCount = DEFAULT_BLOCKING_THREAD_COUNT;
		// 0 = SubmitBackground runs the job on the caller
		u32 m_BackgroundQueueCapacity = DEFAULT_BACKGROUND_QUEUE_CAPACITY;
		// 0 = idle workers wait on the wake epoch with no timeout (WAIT_ON_ADDRESS as measured). Above 0 they sleep on a mutex
		// and a condition variable instead and wake by themselves after this many milliseconds, which bounds how long a
		// job nobody waits for can sit queued if a wake-up is ever missed; the wake-up itself then costs a mutex and a
		// condition variable notification, not a futex. Off by default; PRISMLAB_JOB_POLICY=backstop=<ms> turns it on.
		u32 m_WakeBackstopMilliseconds = 0;
	};

	// The process-wide default policy, read when a JobSystemDesc is made. Set it before creating job systems and from one
	// thread: it is a plain record, not an atomic. The first read applies PRISMLAB_JOB_POLICY when that variable is set.
	const JobPolicy& DefaultJobPolicy();

	// Set before creating job systems and without concurrent policy reads or writes.
	void SetDefaultJobPolicy(const JobPolicy& policy);

	// Parses "key=value,key=value" over `base`. Keys: queue, wake, pfor, wait, blocking, background, backstop. A method value
	// is the lower-case name the Name functions below return; the last three are plain numbers. Returns false and leaves
	// `policy` unchanged when a key or value is unknown, empty or not available in this build, or when a number is above its
	// limit (MAXIMUM_BLOCKING_THREAD_COUNT, MAXIMUM_LANE_QUEUE_CAPACITY, MAXIMUM_WAKE_BACKSTOP_MILLISECONDS).
	bool ParseJobPolicy(const char* text, const JobPolicy& base, JobPolicy& policy);

	// Short lower-case names (the ones ParseJobPolicy reads and test names use); "unknown" for a value this build lacks.
	const char* JobQueueTypeName(JobQueueType type);

	const char* JobWakeTypeName(JobWakeType type);

	const char* ParallelForTypeName(ParallelForType type);

	const char* JobWaitTypeName(JobWaitType type);
	// Writes "queue=chase_lev,wake=futex,pfor=lazy,wait=help,blocking=2,background=1024" (the inverse of ParseJobPolicy; a
	// wake backstop above 0 adds ",backstop=<ms>" at the end) into `buffer` (at most `capacity` bytes, always terminated
	// when capacity is above 0) and returns buffer. A plain char buffer keeps <string> out of this header, which every file
	// that submits a job includes; JOB_POLICY_TEXT_CAPACITY is always enough.
	inline constexpr u32 JOB_POLICY_TEXT_CAPACITY = 128;
	const char* DescribeJobPolicy(const JobPolicy& policy, char* buffer, u32 capacity);

	// Called once on each worker thread, on that thread, before it takes its first job (priority, core placement, trace names).
	// `userData` is JobSystemDesc::m_WorkerStartUserData; `workerIndex` is 1..N (thread 0 is the creating thread).
	// Source/Platform provides platform::ApplyJobWorkerRoleCallback for this slot.
	using WorkerStartCallback = void (*)(void* userData, u32 workerIndex);

	// Construction parameters, usually a designated initialiser: JobSystem system({ .m_WorkerThreadCount = 8 }).
	struct JobSystemDesc
	{
		u32 m_WorkerThreadCount = 0; // 0 = inline mode
		// rounded up to a power of two (RoundUpToPowerOfTwo in JobSystemSetup.cpp)
		u32 m_QueueCapacity = DEFAULT_QUEUE_CAPACITY;
		// Seeds the victim choice of thieves. Different seeds give different steal orders; results must not change.
		u32 m_StealSeed = 1;
		// Defaults: the fastest correct combination in Docs/Benchmarks/Jobs.md.
		//   - Single-producer jobs are 1.7 to 6.5 times cheaper.
		//   - A ParallelFor chunk costs 9 to 18 ns instead of 106 to 1,633.
		//   - Fan-out / fan-in is 7 times faster at 28 threads.
		//   - Recursive fork-join is 5 percent faster than the spin-locked deque (same file, section on recursive fork-join).
		//   - JobWaitType::SUSPEND_FIBER is opt-in: HELP is as fast or faster in most tests.
		//
		// The four methods default to DefaultJobPolicy().
		// That is the list above unless start-up code or PRISMLAB_JOB_POLICY changed it.
		JobQueueType m_QueueType = DefaultJobPolicy().m_QueueType;
		JobWakeType m_WakeType = DefaultJobPolicy().m_WakeType;
		ParallelForType m_ParallelForType = DefaultJobPolicy().m_ParallelForType;
		JobWaitType m_WaitType = DefaultJobPolicy().m_WaitType;
		u32 m_FiberStackSize = DEFAULT_FIBER_STACK_SIZE; // JobWaitType::SUSPEND_FIBER only
		u32 m_FibersPerThread = DEFAULT_FIBERS_PER_THREAD; // JobWaitType::SUSPEND_FIBER only
		// SubmitBlocking's own threads; 0 = SubmitBlocking runs the job on the calling thread. Inline mode starts none.
		u32 m_BlockingThreadCount = DefaultJobPolicy().m_BlockingThreadCount;
		u32 m_BlockingQueueCapacity = DEFAULT_BLOCKING_QUEUE_CAPACITY;
		// SubmitBackground: workers that may run background jobs at once. 0 = DEFAULT_BACKGROUND_WORKER_PERCENT of the
		// workers, at least 1, and at most all but one (one worker on a one-worker system).
		u32 m_BackgroundWorkerLimit = 0;
		// 0 = SubmitBackground runs the job on the caller
		u32 m_BackgroundQueueCapacity = DefaultJobPolicy().m_BackgroundQueueCapacity;
		// See JobPolicy::m_WakeBackstopMilliseconds; lowered to MAXIMUM_WAKE_BACKSTOP_MILLISECONDS.
		u32 m_WakeBackstopMilliseconds = DefaultJobPolicy().m_WakeBackstopMilliseconds;
		// Every job is a profiler zone named after the job (Submit's `name`): in Tracy while it runs, in the zone
		// statistics while they collect (Source/Profile).
		bool m_ShouldRecordJobZones = true;
		WorkerStartCallback m_WorkerStartCallback = nullptr; // null = workers start without a hook
		void* m_WorkerStartUserData = nullptr;
		// Called after naming each blocking thread; the index is its scratch slot.
		WorkerStartCallback m_BlockingThreadStartCallback = nullptr;
		void* m_BlockingThreadStartUserData = nullptr;
		// Every row of the system (queues, statistics, lanes, thread rows, fiber records) comes from it. It must be
		// thread-safe (workers create fibers and the overflow list grows on any thread) and stay valid until
		// DestroyJobSystem returns. A failed allocation logs and aborts, except a fiber record or stack, where the
		// thread helps instead. Thread stacks do not go through it.
		core::Allocator m_Allocator = core::HeapAllocator();
	};

	// Fixed 64-byte record. m_RunFunction receives the payload; the lambda type is erased into that one function pointer.
	// Written by Submit(), copied into a queue slot by SubmitJob, read back by TryPopJob and executed by RunJob.
	struct Job
	{
		void (*m_RunFunction)(void* payload) = nullptr;
		const char* m_Name = nullptr; // string literal (profiler zone name)
		// while queued, its low bit says "submitted inside an IsolationScope" (JobSystem.cpp)
		Counter* m_Counter = nullptr;
		alignas(8) u8 m_CapturedData[JOB_CAPTURED_DATA_BYTES];
	};

	static_assert(sizeof(Job) == JOB_SIZE_BYTES, "a job is exactly one cache line");

	// Cumulative statistics, summed over all threads by GetJobStats. Each thread bumps its own padded counters with relaxed
	// atomics, so collecting them costs the hot path one uncontended increment.
	struct JobStats
	{
		u64 m_ExecutedCount = 0;
		u64 m_StealCount = 0;
		u64 m_FailedStealCount = 0; // a thief found a victim's queue busy (contention signal)
		// Jobs whose push found the ring full and went to the overflow list instead (and, inside an IsolationScope, jobs
		// that ran on the submitter because only it may take a job of its region).
		u64 m_OverflowQueuedCount = 0;
		// Every ParallelFor call (also in inline mode, also with count 0) adds one call and `count` items. A test runs a system
		// on a table of known size and requires the item delta to equal the row count: true for any scheduling, false when
		// the system loops on its own instead of using the job system.
		u64 m_ParallelForCallCount = 0;
		u64 m_ParallelForItemCount = 0;
		// SubmitBlocking jobs run by the blocking threads (also in m_ExecutedCount)
		u64 m_BlockingExecutedCount = 0;
		u64 m_BackgroundExecutedCount = 0; // SubmitBackground jobs (also in m_ExecutedCount)
		// Times the background lane's mutex was taken by a submit or a pop. An empty lane is never locked by a Wait or an
		// idle worker, so this stays at the submit count plus one per job popped.
		u64 m_BackgroundLockCount = 0;
	};

	// What a thread remembers about the isolated region it is in: which system, the bottom of its own deque when the region
	// began (jobs at or above it were submitted inside the region), and whether it has a deque of its own to queue on.
	// DOD: a plain record, held in a thread_local of JobSystem.cpp and saved and restored by IsolationScope.
	struct IsolationRegion
	{
		u64 m_SystemId = 0; // 0 = not in a region
		i64 m_QueueBottomAtEntry = 0;
		bool m_CanQueueJobs = false;
	};

	// The rows the system works on, defined in Jobs/JobSystemTypes.h (include it to read them, as JobSystem.cpp, the tests
	// and the debugger views do). Forward-declared here so this header stays free of <mutex>, <condition_variable> and
	// <deque>, which the lanes hold.
	struct JobQueue;
	struct JobThreadStats;
	struct SharedRingBuffer;
	struct FiberThread;
	struct BlockingJobQueue;
	struct BackgroundJobQueue;
	struct OverflowLane;
	struct SleepState;

	// The job system as one public record.
	//
	// Debugging:
	//   - Every row it works on is a field here.
	//   - So the debugger and VS Code show the queues, the per-thread counters and the lanes as plain rows.
	//   - Source/Jobs/Jobs.natvis and GDB/JobsPrinters.py expand a JobQueue's live range [m_Top, m_Bottom) as Job rows.
	//   - The behaviour is in the free functions below.
	//
	// Lifetime:
	//   - CreateJobSystem starts the threads and allocates the rows, DestroyJobSystem joins and frees them.
	//   - The two constructors and the destructor are those two calls.
	//   - So a JobSystem on the stack (the usual case in tools and tests) cleans up on every path.
	//   - A JobSystem made with the default constructor is empty until CreateJobSystem.
	//
	// Access:
	//   - It cannot be copied or moved: the worker threads hold its address.
	//   - CreateJobSystem and DestroyJobSystem write the plain fields.
	//   - The atomics and the rows behind the pointers belong to the scheduler functions in JobSystem.cpp.
	//   - Code outside Source/Jobs reads them and never writes them.
#if defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable : 4324) // "structure was padded due to alignment specifier": the padding is intentional
#endif

	struct JobSystem
	{
		JobSystem() = default;

		// CreateJobSystem(*this, desc): the constructing thread is thread index 0 ("main"); workers are 1..N.
		explicit JobSystem(const JobSystemDesc& desc);

		// JobSystem(8): 8 workers with the other JobSystemDesc defaults.
		explicit JobSystem(u32 workerThreadCount);

		// DestroyJobSystem(*this).
		~JobSystem();

		JobSystem(const JobSystem&) = delete;

		JobSystem& operator=(const JobSystem&) = delete;

		struct JobThread* m_WorkerThreads = nullptr;
		// The worker table contains m_WorkerThreadCount rows.
		u32 m_WorkerThreadCount = 0;
		// m_Queues and m_ThreadStats hold m_QueueCount + 1 rows each: the main thread, every worker, and one extra queue that
		// only CHASE_LEV_DEQUE mode uses (for threads that are neither the creator nor a worker).
		// [0] = main, [i] = worker i; allocated aligned, see JobSystemSetup.cpp
		JobQueue* m_Queues = nullptr;
		JobThreadStats* m_ThreadStats = nullptr;
		SharedRingBuffer* m_SharedRing = nullptr; // SHARED_RING_BUFFER mode only
		u32 m_QueueCount = 0; // main thread + workers; 0 = not created (or destroyed)
		// queues a thief or an idle check scans: m_QueueCount, + 1 in CHASE_LEV_DEQUE mode
		u32 m_ScannedQueueCount = 0;
		u32 m_StealSeed = 1;
		// Copied from JobSystemDesc by CreateJobSystem; the defaults here are the desc's, so the two never disagree.
		JobQueueType m_QueueType = JobQueueType::CHASE_LEV_DEQUE;
		JobWakeType m_WakeType = JobWakeType::WAIT_ON_ADDRESS;
		u32 m_WakeBackstopMilliseconds = 0; // see JobPolicy
		ParallelForType m_ParallelForType = ParallelForType::LAZY_BINARY_SPLITTING;
		JobWaitType m_WaitType = JobWaitType::HELP;
		u32 m_FiberStackSize = DEFAULT_FIBER_STACK_SIZE;
		u32 m_FibersPerThread = DEFAULT_FIBERS_PER_THREAD;
		// SUSPEND_FIBER with workers only: one per queue (creator + workers)
		FiberThread* m_FiberThreads = nullptr;
		// unique per JobSystem ever made: the thread-local slot names its system by this
		u64 m_SystemId = 0;
		std::thread::id m_CreatorThreadId; // owns Chase-Lev deque 0
		// The four wake atomics below are written by sleeping and waking threads. They start on a cache line of their own and
		// the next field starts another, so those writes do not invalidate the read-mostly fields every submit and pop reads.
		// set by DestroyJobSystem; workers leave their loop when they see it
		alignas(CACHE_LINE_BYTES) std::atomic<bool> m_ShouldQuit{
			false,
		};
		std::atomic<u32> m_SleeperCount{ 0 }; // workers asleep or about to sleep; a submit reads it
		// a sleeper was notified and has not started looking for work yet
		std::atomic<bool> m_IsWakePending
		{
			false,
		};
		// WAIT_ON_ADDRESS: bumped by every wake; sleepers wait for it to change
		std::atomic<u32> m_WakeCounter
		{
			0,
		};
		alignas(CACHE_LINE_BYTES) SleepState* m_SleepState = nullptr;
		// null in inline mode and with 0 blocking threads
		BlockingJobQueue* m_BlockingLane = nullptr;
		JobThread* m_BlockingThreads = nullptr; // [m_BlockingThreadCount] blocking thread rows
		u32 m_BlockingThreadCount = 0;
		core::Allocator m_Allocator{}; // set by CreateJobSystem from the desc
		// null in inline mode and with a capacity of 0
		BackgroundJobQueue* m_BackgroundLane = nullptr;
		OverflowLane* m_OverflowLane = nullptr; // null in inline mode (which has no rings)
		bool m_ShouldRecordJobZones = true;
	};

#if defined(_MSC_VER)
#pragma warning(pop)
#endif

	// Starts the system on the calling thread, which becomes thread 0 and keeps queue 0.
	// `system` must be empty (default-constructed, or destroyed).
	void CreateJobSystem(JobSystem& system, const JobSystemDesc& desc);

	// Joins the workers, then the blocking threads, and frees every row. Queued jobs are dropped: Wait() on your counters
	// first. Dropped blocking jobs still count their counters down. A SubmitBlocking that runs during destruction asserts
	// and runs the job on the caller. An empty system is left as it is.
	void DestroyJobSystem(JobSystem& system);

	// The type-erased submit paths the templates below end in. `job` is copied.
	// Inline mode: run now. Otherwise: count, push on the caller's own queue (ring full: the overflow list), wake a sleeper.
	void SubmitJob(JobSystem& system, const Job& job);

	// SubmitBlocking: count, queue for the blocking threads (full, inline mode or none: run now), wake one.
	void SubmitBlockingJob(JobSystem& system, const Job& job);

	// SubmitBackground: count, queue in the lane (see SubmitBackground for when it runs here instead), wake one.
	void SubmitBackgroundJob(JobSystem& system, const Job& job);

	// SubmitBackgroundJob that never runs the job on the caller: false (not run, counter untouched) where that would.
	bool TrySubmitBackgroundJob(JobSystem& system, const Job& job);

	// Writes the record for `function` into `job` (Submit and MakeJob). Template machinery: the lambda type is erased into
	// one function pointer, and the static_asserts reject state that would not survive a memcpy between queues.
	template <typename Function>
	void FillJob(Job& job, const char* name, Counter* counter, const Function& function)
	{
		static_assert
		(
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

	// Builds the record Submit would queue, without queueing it: fill an array of these and pass it to SubmitBatch.
	template <typename Function>
	Job MakeJob(const char* name, Counter* counter, Function function)
	{
		Job job;
		FillJob(job, name, counter, function);

		return job;
	}

	// Queues function(). `counter` (may be null) counts it until it returns.
	//
	// Rules:
	//   - `function` must be trivially copyable and fit the payload: capture references, pointers and small values.
	//   - Inline mode runs it right here, in submission order.
	//
	// How it works:
	//   - Called by user code and by ParallelFor.
	//   - Template machinery: the lambda is copied into the 40-byte payload.
	//   - The static_asserts in FillJob reject anything that would not survive a memcpy between queues.
	//   - The record is written once, in place.
	//
	// Why written in place:
	//   - Going through MakeJob's return value makes MSVC build it in one stack temporary and copy into a second.
	//   - That reads back just-stored fields (Docs/Benchmarks/Jobs.md, section on recursive fork-join).
	template <typename Function>
	void Submit(JobSystem& system, const char* name, Counter* counter, Function function)
	{
		Job job;
		FillJob(job, name, counter, function);
		SubmitJob(system, job);
	}

	// For work that blocks for a long time, such as a wait on a child process, a file or the network.
	//
	// How it runs:
	//   - function() runs on one of the m_BlockingThreadCount blocking threads, never on a worker.
	//   - So short jobs keep every worker.
	//   - FIFO.
	//   - Inline mode, or 0 blocking threads, runs it here.
	//
	// Waiting:
	//   - `counter` works as for Submit: Wait(counter) and IsCounterDone see blocking and normal jobs alike.
	//   - Prefer polling the counter, or submitting the follow-up work from the blocking job, over Wait inside a job.
	//     With JobWaitType::HELP such a Wait spins and yields until the blocking job ends.
	template <typename Function>
	void SubmitBlocking(JobSystem& system, const char* name, Counter* counter, Function function)
	{
		Job job;
		FillJob(job, name, counter, function);
		SubmitBlockingJob(system, job);
	}

	// For long work that computes, such as a shader compile, a mesh build or an upload preparation.
	// It is for a job that takes a long time on a worker and that a frame must not wait behind.
	//
	// How it runs, in a FIFO lane apart from the deques:
	//   - Wait does not run it, except a Wait on a counter that has background jobs pending.
	//   - So a waiter of frame jobs returns as soon as they are done, instead of being held by a long job it picked up.
	//   - A Wait on a background counter takes the oldest job of the lane, which may be another caller's.
	//     It runs that job outside the worker limit below.
	//   - Workers take it only when no ordinary job is left, and at most m_BackgroundWorkerLimit of them at once.
	//     So ordinary jobs always find a worker.
	//
	// Usage:
	//   - `counter` works as for Submit.
	//   - Work that sleeps instead of computing (a file, a child process) goes through SubmitBlocking.
	//   - Inline mode, a lane of capacity 0, a full lane or a call inside an IsolationScope run it here.
	template <typename Function>
	void SubmitBackground(JobSystem& system, const char* name, Counter* counter, Function function)
	{
		Job job;
		FillJob(job, name, counter, function);
		SubmitBackgroundJob(system, job);
	}

	// Returns false without running the job or changing its counter if it cannot be queued.
	template <typename Function>
	bool TrySubmitBackground(JobSystem& system, const char* name, Counter* counter, Function function)
	{
		Job job;
		FillJob(job, name, counter, function);

		return TrySubmitBackgroundJob(system, job);
	}

	// Queues `count` jobs at once: one counter update per run of equal counters, one publish of the queue (one lock or one
	// release store) and at most one wake-up, instead of one of each per job. The records are copied, so the array may be
	// reused as soon as this returns. Inline mode runs them here, in order.
	void SubmitBatch(JobSystem& system, const Job* batch, u32 count);

	// Called by the submitter of a group (and by ParallelFor itself). It never sleeps: see Wait in JobSystem.cpp.
	// Runs jobs (any jobs, not only those of `counter`, but no background job unless `counter` has one) until the counter
	// reaches zero. Helping instead of sleeping is what makes nested parallelism safe: a job may ParallelFor and wait
	// without starving the pool.
	// Inside an IsolationScope it runs only jobs of that region; holding a lock across a Wait needs one (see IsolationScope).
	void Wait(JobSystem& system, Counter& counter);

	// Runs one queued job on the calling thread, if there is one, and returns true when it ran one. Typical caller: a loop
	// that waits for something else and wants to stay useful (a scheduling loop).
	// Inside an IsolationScope only a job of that region counts.
	// With SUSPEND_FIBER, finding no job may resume a ready fiber of this thread when switching is safe, and still returns
	// false. Do not hold a lock across this call if a ready job may need it.
	bool RunOneQueuedJob(JobSystem& system);

	// The chunk body ParallelForErased calls: `context` is the caller's lambda.
	using ChunkFunction = void (*)(void* context, u32 begin, u32 end, u32 chunk);
	// Non-template body of ParallelFor. A null `system` runs the chunks here, in order, like inline mode, and counts
	// nothing (there is no JobStats to count in).
	void ParallelForErased
	(
		JobSystem* system,
		const char* name,
		u32 count,
		u32 minimumItemsPerJob,
		ChunkFunction function,
		void* context
	);

	// Splits [0, count) into chunks and runs function(begin, end, chunkIndex) once for each. Returns when all are done.
	//
	// Chunks:
	//   - There are ceil(count / minimumItemsPerJob) of them.
	//   - They may run on different threads.
	//   - One chunk, inline mode or a null system runs them here, in order, with the same chunk bounds.
	//
	// Failures:
	//   - Out of memory in a chunk: the std::bad_alloc reaches the caller once no chunk runs any more, whichever thread ran it.
	//   - Chunks that had not started by then may be left out.
	//   - No other exception may leave a chunk.
	//   - On a worker it ends the process.
	//   - On the calling thread it would unwind the stack that the other chunks still use.
	//
	// The chunk body:
	//   - It stays on the caller's stack and is only referenced, never copied into a job.
	//   - The reference is a void* context and a function pointer (see ParallelForErased).
	//   - So a lambda of any size works.
	//
	// Choosing `minimumItemsPerJob`:
	//   - Choose it from time, not from an item count.
	//   - With the default LAZY_BINARY_SPLITTING a chunk of about 1 us of work is enough.
	//   - There a smaller minimumItemsPerJob costs little.
	//   - One job per chunk (ONE_JOB_PER_CHUNK) needs about 5 to 10 us per job to reach its best time.
	//   - Measured in Docs/Benchmarks/Jobs.md ("Minimum items per job").
	//   - profile::SummarizeZones shows the real durations.
	//
	// The pointer form:
	//   - It is for modules whose context may carry no job system (tools, unit tests).
	//   - They call it with that pointer and need no null check of their own.
	template <typename Function>
	void ParallelFor(JobSystem* system, const char* name, u32 count, u32 minimumItemsPerJob, Function&& function)
	{
		ParallelForErased
		(
			system,
			name,
			count,
			minimumItemsPerJob,
			[](void* context, u32 begin, u32 end, u32 chunk)
			{
				(*static_cast<std::remove_reference_t<Function>*>(context))(begin, end, chunk);
			},
			const_cast<void*>(static_cast<const void*>(&function))
		);
	}

	template <typename Function>
	void ParallelFor(JobSystem& system, const char* name, u32 count, u32 minimumItemsPerJob, Function&& function)
	{
		ParallelFor(&system, name, count, minimumItemsPerJob, static_cast<Function&&>(function));
	}

	inline u32 WorkerCount(const JobSystem& system)
	{
		return system.m_WorkerThreadCount;
	}

	// Includes the creating thread.
	inline u32 ThreadCount(const JobSystem& system)
	{
		return WorkerCount(system) + 1;
	}

	inline bool IsInlineMode(const JobSystem& system)
	{
		return system.m_WorkerThreadCount == 0;
	}

	// 0 for the main thread and for any thread that is not a worker of this system, 1..N for workers.
	// Implemented with a thread_local slot that remembers which system set it, so two systems never mix up threads.
	// Not a scratch-arena index: blocking and foreign threads share 0 with the main thread. Use CurrentScratchSlot.
	u32 CurrentThreadIndex(const JobSystem& system);

	// The calling thread's index into a core::ScratchArenas table: 0 for the creating thread, 1..N for the workers,
	// N + 1 .. N + B for the blocking threads. Any other thread gets core::NO_SCRATCH_SLOT, and a core::ScratchScope opened
	// with it falls back to the persistent heap. No two threads of a system share a slot, so their scratch arenas never mix
	// (CurrentThreadIndex gives 0 to every thread that is not a worker).
	u32 CurrentScratchSlot(const JobSystem& system);

	// Slots a core::ScratchArenas table for this system needs: ThreadCount plus the blocking threads.
	inline u32 ScratchSlotCount(const JobSystem& system)
	{
		return ThreadCount(system) + system.m_BlockingThreadCount;
	}

	// Summed over threads; the counts are cumulative. Relaxed reads, so a call made while jobs run is a snapshot.
	JobStats GetJobStats(const JobSystem& system);

#if JOBS_ENABLE_VARIANTS
	// Test hook, test builds only (the switch of the variants): the next `count` notifications that wake a sleeping worker on the
	// condition variable are dropped, after the submitter has marked one in flight, so a test can show that the sleep timeout
	// of the wake backstop recovers a lost notification. Resets DroppedSleepNotificationCount to 0. The rows are process-wide:
	// call it while no other job system is submitting.
	void DropNextSleepNotifications(u32 count);

	// How many notifications DropNextSleepNotifications has dropped since it was called.
	u32 DroppedSleepNotificationCount();
#endif

	// IsolationScope's two halves: EnterIsolation makes this thread enter a region of `system` and returns the region it was
	// in before; LeaveIsolation restores that region.
	IsolationRegion EnterIsolation(JobSystem& system);

	void LeaveIsolation(const IsolationRegion& previousRegion);

	// A scope in which this thread's Wait runs only jobs submitted inside the scope.
	//
	// Why:
	//   - It is for a job that holds a lock and then waits.
	//   - Without it, Wait may pick up an unrelated job that wants the same lock, on the same thread, and deadlock.
	//
	//     std::lock_guard<std::mutex> lock(cache.m_Mutex);
	//     if (!cache.m_IsValid)
	//     {
	//         jobs::IsolationScope isolate(system);
	//         jobs::ParallelFor(system, "BuildCache", count, minimumItemsPerJob, build);  // threads that take a chunk are isolated too
	//         cache.m_IsValid = true;
	//     }
	//
	// How it works:
	//   - It is RAII because the region must end on every path out of the scope.
	//   - The record is the region this thread was in before.
	//   - Regions nest. The inner one is stricter.
	//
	// Rule:
	//   - Inside a region, wait only for jobs submitted inside it.
	//   - A job submitted before the region stays queued and another thread has to take it.
	//   - So waiting for it can stall when no other thread is free.
	//
	// Limits:
	//   - Not covered: SubmitBlocking jobs (they run on their own threads and may help with anything if they Wait).
	//   - One region per thread at a time across JobSystems.
	//   - A region of another system on the same thread replaces this one until it ends.
	struct IsolationScope
	{
		explicit IsolationScope(JobSystem& system)
			: m_PreviousRegion(EnterIsolation(system)) {}

		~IsolationScope()
		{
			LeaveIsolation(m_PreviousRegion);
		}

		IsolationScope(const IsolationScope&) = delete;

		IsolationScope& operator=(const IsolationScope&) = delete;

		IsolationRegion m_PreviousRegion;
	};
} // namespace jobs
