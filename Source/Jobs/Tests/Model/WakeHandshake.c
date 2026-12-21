/* Source/Jobs/Tests/Model/WakeHandshake.c
 * The futex wake handshake of JobSystem.cpp (WakeAfterPush, WakeOneSleeper, WaitForWork, WakeAnotherWorker) as plain C11
 * atomics and pthreads, for a stateless model checker. The same protocol as Tests/WakeModelTests.cpp, which walks it under
 * sequential consistency and x86 TSO with its own search; this file is for the checkers that also cover the C11 / RC11 memory
 * orders (the orders the C++ code is written in, and what ARM does).
 *
 * Property: no run ends with a job queued while every worker sleeps. A futex wait is modelled as a spin on the epoch:
 *     wait(epoch, e)  ==  while (load(epoch, acquire) == e) { }
 * which returns exactly when the epoch differs from the value read before (the kernel's rule: wait returns at once on a
 * different value, and a notify is only ever sent after the bump). The shutdown wake of the real code is the exit condition
 * `consumed == JOBS` inside the spin. A lost wake-up is then a spin that never ends while a job is queued: GenMC reports it
 * with -check-liveness (a loop whose condition never changes is turned into an assumption, so the run is "blocked").
 * One worker only (WORKERS 1): notify_one is not modelled, so with two workers every sleeper would wake on a bump, which is more
 * wake-ups than the futex gives. Tests/WakeModelTests.cpp covers two workers with the exact notify_one rule.
 *
 * GenMC (https://github.com/MPI-SWS/genmc, needs LLVM 19 to 22; not installed here):
 *     genmc -rc11 -check-liveness Source/Jobs/Tests/Model/WakeHandshake.c
 *     genmc -rc11 -check-liveness -DNO_SUBMITTER_FENCE=1 ...    (a mutation: must report a liveness violation)
 * Relacy (header-only, https://github.com/dvyukov/relacy): port the 40 lines of the three thread functions to rl::atomic<int>,
 * a struct with a thread function per role, and rl::yield in the spin; the structure is the same.
 * Plain run (checks only that it compiles and terminates; not a proof): clang -std=c11 -pthread WakeHandshake.c, optionally with
 * -fsanitize=thread.
 *
 * Mutations (each must break it): NO_SUBMITTER_FENCE, NO_SLEEPER_FENCE (the C11 model needs it: relaxed fetch_add is no
 * barrier), NO_QUEUE_CHECK (no HasQueuedJobs between the epoch read and the wait), NO_PENDING_CLEAR (m_IsWakePending not
 * cleared when going to sleep), CLEAR_BEFORE_EPOCH (the flag cleared before the epoch read, as the code did before the fix: a
 * submitter delayed between push and wake-up sets the flag after the clear and bumps the epoch before the read, after the
 * worker took its job; the worker then waits on that epoch while later submits see the stale flag). */

#include <assert.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>

#ifndef JOBS
#define JOBS 2 /* submitters, one job cell each (the per-thread queues) */
#endif
#define WORKERS 1

static atomic_int g_Job[JOBS]; /* 1 = a job is queued in this cell */
static atomic_uint g_Sleepers; /* m_SleeperCount */
static atomic_bool g_Pending; /* m_IsWakePending */
static atomic_uint g_Epoch; /* m_WakeCounter */
static atomic_int g_Consumed;

/* WakeOneSleeper: at most one notification in flight; the notify itself is the epoch bump (see the header). */
static void WakeOneSleeper(void)
{
	if (atomic_load_explicit(&g_Pending, memory_order_relaxed))
	{
		return;
	}

	if (atomic_exchange_explicit(&g_Pending, true, memory_order_acq_rel))
	{
		return;
	}

	atomic_fetch_add_explicit(&g_Epoch, 1, memory_order_release);
}

/* WakeAfterPush */
static void* Submitter(void* argument)
{
	const int cell = (int)(long)argument;
	atomic_store_explicit(&g_Job[cell], 1, memory_order_release);
#ifndef NO_SUBMITTER_FENCE
	atomic_thread_fence(memory_order_seq_cst);
#endif

	if (atomic_load_explicit(&g_Sleepers, memory_order_relaxed) != 0)
	{
		WakeOneSleeper();
	}

	return 0;
}

static bool HasQueuedJobs(void)
{
	for (int cell = 0; cell < JOBS; ++cell)
	{
		if (atomic_load_explicit(&g_Job[cell], memory_order_acquire) != 0)
		{
			return true;
		}
	}

	return false;
}

static bool TryTakeJob(void)
{
	for (int cell = 0; cell < JOBS; ++cell)
	{
		int expected = 1;

		if (atomic_compare_exchange_strong_explicit(&g_Job[cell], &expected, 0, memory_order_acq_rel, memory_order_relaxed))
		{
			atomic_fetch_add_explicit(&g_Consumed, 1, memory_order_relaxed);

			return true;
		}
	}

	return false;
}

/* WaitForWork (futex path) then WakeAnotherWorker */
static void Sleep(void)
{
	atomic_fetch_add_explicit(&g_Sleepers, 1, memory_order_relaxed);
#if !defined(NO_PENDING_CLEAR) && defined(CLEAR_BEFORE_EPOCH)
	atomic_store_explicit(&g_Pending, false, memory_order_relaxed); /* the code before the fix */
#endif
	const unsigned epoch = atomic_load_explicit(&g_Epoch, memory_order_acquire);
#if !defined(NO_PENDING_CLEAR) && !defined(CLEAR_BEFORE_EPOCH)
	atomic_store_explicit(&g_Pending, false, memory_order_relaxed);
#endif
#ifndef NO_SLEEPER_FENCE
	atomic_thread_fence(memory_order_seq_cst);
#endif
	bool shouldWait = true;
#ifndef NO_QUEUE_CHECK
	shouldWait = !HasQueuedJobs();
#endif

	/* wait(epoch, e): a spin; leaves when the epoch changed, or at shutdown (every job taken) */
	while (shouldWait && atomic_load_explicit(&g_Epoch, memory_order_acquire) == epoch &&
		atomic_load_explicit(&g_Consumed, memory_order_relaxed) < JOBS)
	{
	}

	atomic_fetch_sub_explicit(&g_Sleepers, 1, memory_order_relaxed);
	atomic_store_explicit(&g_Pending, false, memory_order_relaxed);

	if (HasQueuedJobs() && atomic_load_explicit(&g_Sleepers, memory_order_relaxed) != 0)
	{
		WakeOneSleeper();
	}
}

static void* Worker(void* argument)
{
	(void)argument;

	while (atomic_load_explicit(&g_Consumed, memory_order_relaxed) < JOBS)
	{
		if (!TryTakeJob())
		{
			Sleep();
		}
	}

	return 0;
}

int main(void)
{
	pthread_t submitters[JOBS];
	pthread_t worker;
	pthread_create(&worker, 0, Worker, 0);

	for (long cell = 0; cell < JOBS; ++cell)
	{
		pthread_create(&submitters[cell], 0, Submitter, (void*)cell);
	}

	for (int cell = 0; cell < JOBS; ++cell)
	{
		pthread_join(submitters[cell], 0);
	}

	pthread_join(worker, 0);
	assert(atomic_load(&g_Consumed) == JOBS);

	return 0;
}
