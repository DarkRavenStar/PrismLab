// Source/Jobs/JobSystemParts.h
// What the .cpp files of the job system share and nothing outside them needs: questions about a system's method, and the
// functions one of these files calls in another. The public interface is JobSystem.h.

#pragma once

#include "Core/Assert.h"
#include "Jobs/Fiber.h"
#include "Jobs/JobSystem.h"
#include "Jobs/JobSystemTypes.h"

namespace jobs
{
	// The benchmark-only methods (JOBS_ENABLE_VARIANTS) as questions about a system.
	//
	// Without the switch:
	//   - Their enumerators do not exist, so each answers false.
	//   - The branches that serve them are constant-false code the compiler drops.
	//   - CreateJobSystem has already replaced any other value by the production method (see ProductionMethodOrRequested).
	//
	// SleepsOnFutex:
	//   - True when idle workers wait on the wake epoch (futex) with no timeout: the default.
	//   - A wake backstop above 0 puts them on the mutex and condition variable with a timeout instead.
	//     So no job nobody waits for stays queued past it.
	inline bool SleepsOnFutex(const jobs::JobSystem& system)
	{
		return system.m_WakeType == jobs::JobWakeType::WAIT_ON_ADDRESS && system.m_WakeBackstopMilliseconds == 0;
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

	// True when queue `index` uses the spin-locked ring code (every queue in SPIN_LOCKED_DEQUE mode, else the foreign queue).
	inline bool IsLockedQueue(const jobs::JobSystem& system, u32 index)
	{
		const bool isSpinLocked = UsesSpinLockedDeques(system);

		return isSpinLocked || index == system.m_QueueCount;
	}

	// Defined in JobSystem.cpp, which owns the thread slot: the creator claims it for a new system and gives it back.
	void ClaimCreatorThreadSlot(const jobs::JobSystem& system);

	void ReleaseCreatorThreadSlot(const jobs::JobSystem& system);

	// Defined in JobSystem.cpp: the thread loops and scheduler steps that start-up and shutdown call.
	// The worker loop: run, poll, then sleep (see the sleeper scheme above WorkerMain).
	void WorkerMain(jobs::JobSystem& system, u32 threadIndex);

	// The loop of one blocking thread: take the oldest blocking job, run it, until the system is destroyed.
	// `scratchSlot` is what CurrentScratchSlot returns on this thread.
	void BlockingThreadMain(jobs::JobSystem& system, u32 scratchSlot);

	// The end of every job: one less pending in its counter (release), resuming a parked fiber waiter if this was the last
	// job (see COUNTER_WAITER_BIT).
	void CompleteJobCounter(jobs::Counter* counter);

	// Switches this thread to `to`, then finishes what the fiber that switched back to us left to do.
	void SwitchThreadToFiber(jobs::JobSystem& system, FiberThread& fiberThread, SuspendedFiber* to);

#if JOBS_HAS_FIBERS && defined(PRISMLAB_ADDRESS_SANITIZER_BUILD)
	// Defined in JobSystemSetup.cpp: lets the free pooled fibers of this thread end, so AddressSanitizer frees their fake stacks.
	void RetirePooledFibers(jobs::JobSystem& system, FiberThread& fiberThread);
#endif
} // namespace jobs
