// Source/Core/ThreadSafety.h
// Clang thread-safety annotations and the lock types they need: a mutex, its scoped lock and a spin flag.
// The attributes only act under clang with -Wthread-safety; every other compiler sees empty macros. Why wrappers: neither the
// MSVC STL nor libstdc++ marks std::mutex as a capability, so the analysis knows none of the standard locks.
//
//   core::Mutex m_Mutex;
//   u32 m_Count CORE_GUARDED_BY(m_Mutex) = 0;     // a read or write without the mutex is a compile warning
//   void Push() { core::MutexLock lock(m_Mutex); ++m_Count; }
//
// The analysis is intra-procedural and does not look inside constructors, destructors or lambdas: a function that touches
// guarded data while one thread owns the object (create, destroy) is marked CORE_NO_THREAD_SAFETY_ANALYSIS with the reason.

#pragma once

#include <atomic>
#include <mutex>

#if defined(__clang__)
#define CORE_THREAD_ATTRIBUTE(attribute) __attribute__((attribute))
#else
#define CORE_THREAD_ATTRIBUTE(attribute)
#endif

#define CORE_CAPABILITY(name) CORE_THREAD_ATTRIBUTE(capability(name))
#define CORE_SCOPED_CAPABILITY CORE_THREAD_ATTRIBUTE(scoped_lockable)
#define CORE_GUARDED_BY(capability) CORE_THREAD_ATTRIBUTE(guarded_by(capability))
#define CORE_REQUIRES(...) CORE_THREAD_ATTRIBUTE(requires_capability(__VA_ARGS__))
#define CORE_ACQUIRE(...) CORE_THREAD_ATTRIBUTE(acquire_capability(__VA_ARGS__))
#define CORE_RELEASE(...) CORE_THREAD_ATTRIBUTE(release_capability(__VA_ARGS__))
#define CORE_TRY_ACQUIRE(...) CORE_THREAD_ATTRIBUTE(try_acquire_capability(__VA_ARGS__))
#define CORE_NO_THREAD_SAFETY_ANALYSIS CORE_THREAD_ATTRIBUTE(no_thread_safety_analysis)

namespace core
{
	// std::mutex as a capability. The calls are inline, so a lock costs the same as a plain std::mutex.
	struct CORE_CAPABILITY("mutex") Mutex
	{
		void lock() CORE_ACQUIRE() CORE_NO_THREAD_SAFETY_ANALYSIS
		{
			m_Native.lock();
		}

		bool try_lock() CORE_TRY_ACQUIRE(true) CORE_NO_THREAD_SAFETY_ANALYSIS
		{
			return m_Native.try_lock();
		}

		void unlock() CORE_RELEASE() CORE_NO_THREAD_SAFETY_ANALYSIS
		{
			m_Native.unlock();
		}

		std::mutex m_Native;
	};

	// Holds a Mutex for its scope; replaces both std::lock_guard and std::unique_lock. Native() is the std::unique_lock a
	// std::condition_variable waits on (the wait releases and retakes the mutex inside, which the analysis does not follow).
	struct CORE_SCOPED_CAPABILITY MutexLock
	{
		explicit MutexLock(Mutex& mutex) CORE_ACQUIRE(mutex) CORE_NO_THREAD_SAFETY_ANALYSIS : m_Lock(mutex.m_Native) {}

		~MutexLock() CORE_RELEASE() CORE_NO_THREAD_SAFETY_ANALYSIS {}

		MutexLock(const MutexLock&) = delete;

		MutexLock& operator=(const MutexLock&) = delete;

		std::unique_lock<std::mutex>& Native()
		{
			return m_Lock;
		}

		std::unique_lock<std::mutex> m_Lock;
	};

	// A test-and-set flag as a capability, for the spin locks that guard a few fields (the scoped SpinLock in BinnedHeap.cpp
	// takes it with an acquire exchange and drops it with a release store).
	struct CORE_CAPABILITY("spin flag") SpinFlag
	{
		std::atomic<bool> m_IsLocked{ false };
	};
} // namespace core
