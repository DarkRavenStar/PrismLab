// Source/Jobs/Tests/JobSystemGlobalNewTest.cpp
// A job system given an allocator takes all of its memory from it. The balance of a counting allocator cannot show a row
// that goes to the global heap instead, so this program replaces the global operator new and counts calls on every
// thread while it creates and destroys a job system. It is a program of its own: the replacement would otherwise
// reach every other test.
//
// std::thread itself takes memory with global new, on the thread that starts it. The program measures that cost for one
// thread first and expects exactly that much per thread the job system starts.

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <new>
#include <thread>
#if defined(_WIN32)
#include <malloc.h>
#endif

#include "Core/Allocator.h"
#include "Jobs/JobSystem.h"

namespace
{
	constexpr u32 TEST_WORKER_COUNT = 2;
	constexpr u32 TEST_BLOCKING_THREAD_COUNT = 1;

	// The interval includes startup and shutdown on the workers and the blocking lane as well as the caller.
	std::atomic<bool> g_IsCountingGlobalNew{ false };
	std::atomic<u64> g_GlobalNewCount{ 0 };

	// Memory straight from the C heap, so neither the test allocator nor the replaced operators call operator new.
	void* AllocateFromHeap(size_t size, size_t alignment)
	{
		const size_t byteCount = size == 0 ? 1 : size;

		if (alignment <= alignof(std::max_align_t))
		{
			return std::malloc(byteCount);
		}
#if defined(_WIN32)
		return _aligned_malloc(byteCount, alignment);
#else
		// aligned_alloc takes whole multiples of the alignment only.
		return std::aligned_alloc(alignment, (byteCount + alignment - 1) & ~(alignment - 1));
#endif
	}

	void FreeToHeap(void* memory, size_t alignment)
	{
#if defined(_WIN32)
		if (alignment > alignof(std::max_align_t))
		{
			_aligned_free(memory);

			return;
		}
#else
		MARK_UNUSED(alignment);
#endif
		std::free(memory);
	}

	void* AllocateGlobal(size_t size, size_t alignment)
	{
		if (g_IsCountingGlobalNew.load(std::memory_order_acquire))
		{
			g_GlobalNewCount.fetch_add(1, std::memory_order_relaxed);
		}

		void* memory = AllocateFromHeap(size, alignment);

		if (memory == nullptr)
		{
			std::abort();
		}

		return memory;
	}

	void* AllocateTest(void*, u64 size, u64 alignment)
	{
		return AllocateFromHeap(static_cast<size_t>(size), static_cast<size_t>(alignment));
	}

	bool ResizeTest(void*, void*, u64, u64, u64)
	{
		return false;
	}

	void FreeTest(void*, void* memory, u64, u64 alignment)
	{
		FreeToHeap(memory, static_cast<size_t>(alignment));
	}

	constexpr core::AllocatorFunctions TEST_ALLOCATOR_FUNCTIONS =
	{
		.m_Allocate = AllocateTest,
		.m_Resize = ResizeTest,
		.m_Free = FreeTest,
	};

	void StartCounting()
	{
		g_GlobalNewCount.store(0, std::memory_order_relaxed);
		g_IsCountingGlobalNew.store(true, std::memory_order_release);
	}

	u64 StopCounting()
	{
		g_IsCountingGlobalNew.store(false, std::memory_order_release);

		return g_GlobalNewCount.load(std::memory_order_relaxed);
	}

	// The global new calls the standard library makes to start one thread.
	u64 CountThreadStartAllocations()
	{
		StartCounting();
		std::thread thread
		(
			[]
			{
			}
		);

		thread.join();
		const u64 count = StopCounting();

		return count;
	}

	[[nodiscard]] bool CountsAllocationsOnStartedThread(u64 allocationsPerThread)
	{
		constexpr size_t PROBE_BYTES = 32;
		StartCounting();
		std::thread thread
		(
			[]
			{
				// An explicit call cannot be elided like a new-expression whose result never escapes.
				void* memory = ::operator new(PROBE_BYTES);
				::operator delete(memory);
			}
		);

		thread.join();
		const u64 count = StopCounting();

		return count == allocationsPerThread + 1;
	}

	bool IsEveryRowFromTheAllocator(jobs::JobWaitType waitType, const char* waitName, u64 allocationsPerThread)
	{
		jobs::JobSystem system;
		jobs::JobSystemDesc desc;
		desc.m_WorkerThreadCount = TEST_WORKER_COUNT;
		desc.m_BlockingThreadCount = TEST_BLOCKING_THREAD_COUNT;
		desc.m_WaitType = waitType;
		desc.m_Allocator = { .m_Context = nullptr, .m_Functions = &TEST_ALLOCATOR_FUNCTIONS };
		StartCounting();
		jobs::CreateJobSystem(system, desc);
#if defined(_WIN32)
		const u32 threadCount = system.m_WorkerThreadCount + system.m_BlockingThreadCount;
#else
		// Non-Windows workers use pthread_create directly (no global operator new); only blocking threads use std::thread.
		const u32 threadCount = system.m_BlockingThreadCount;
#endif
		jobs::DestroyJobSystem(system);
		const u64 count = StopCounting();
		const u64 expected = allocationsPerThread * threadCount;

		if (count != expected)
		{
			std::printf
			(
				"%s: %llu global operator new calls while creating and destroying the job system, %llu expected for its "
				"%u threads\n",
				waitName,
				static_cast<unsigned long long>(count),
				static_cast<unsigned long long>(expected),
				threadCount
			);

			return false;
		}

		return true;
	}
} // namespace

void* operator new(size_t size)
{
	return AllocateGlobal(size, alignof(std::max_align_t));
}

void* operator new[](size_t size)
{
	return AllocateGlobal(size, alignof(std::max_align_t));
}

void* operator new(size_t size, const std::nothrow_t&) noexcept
{
	return AllocateGlobal(size, alignof(std::max_align_t));
}

void* operator new[](size_t size, const std::nothrow_t&) noexcept
{
	return AllocateGlobal(size, alignof(std::max_align_t));
}

void* operator new(size_t size, std::align_val_t alignment)
{
	return AllocateGlobal(size, static_cast<size_t>(alignment));
}

void* operator new[](size_t size, std::align_val_t alignment)
{
	return AllocateGlobal(size, static_cast<size_t>(alignment));
}

void* operator new(size_t size, std::align_val_t alignment, const std::nothrow_t&) noexcept
{
	return AllocateGlobal(size, static_cast<size_t>(alignment));
}

void* operator new[](size_t size, std::align_val_t alignment, const std::nothrow_t&) noexcept
{
	return AllocateGlobal(size, static_cast<size_t>(alignment));
}

void operator delete(void* memory) noexcept
{
	FreeToHeap(memory, alignof(std::max_align_t));
}

void operator delete[](void* memory) noexcept
{
	FreeToHeap(memory, alignof(std::max_align_t));
}

void operator delete(void* memory, size_t) noexcept
{
	FreeToHeap(memory, alignof(std::max_align_t));
}

void operator delete[](void* memory, size_t) noexcept
{
	FreeToHeap(memory, alignof(std::max_align_t));
}

void operator delete(void* memory, const std::nothrow_t&) noexcept
{
	FreeToHeap(memory, alignof(std::max_align_t));
}

void operator delete[](void* memory, const std::nothrow_t&) noexcept
{
	FreeToHeap(memory, alignof(std::max_align_t));
}

void operator delete(void* memory, std::align_val_t alignment) noexcept
{
	FreeToHeap(memory, static_cast<size_t>(alignment));
}

void operator delete[](void* memory, std::align_val_t alignment) noexcept
{
	FreeToHeap(memory, static_cast<size_t>(alignment));
}

void operator delete(void* memory, size_t, std::align_val_t alignment) noexcept
{
	FreeToHeap(memory, static_cast<size_t>(alignment));
}

void operator delete[](void* memory, size_t, std::align_val_t alignment) noexcept
{
	FreeToHeap(memory, static_cast<size_t>(alignment));
}

void operator delete(void* memory, std::align_val_t alignment, const std::nothrow_t&) noexcept
{
	FreeToHeap(memory, static_cast<size_t>(alignment));
}

void operator delete[](void* memory, std::align_val_t alignment, const std::nothrow_t&) noexcept
{
	FreeToHeap(memory, static_cast<size_t>(alignment));
}

int main()
{
	const u64 allocationsPerThread = CountThreadStartAllocations();

	if (!CountsAllocationsOnStartedThread(allocationsPerThread))
	{
		std::printf("global operator new counting missed an allocation on a started thread\n");

		return 1;
	}

	const bool isHelpClean = IsEveryRowFromTheAllocator(jobs::JobWaitType::HELP, "help", allocationsPerThread);

	const bool isFiberClean =
		IsEveryRowFromTheAllocator(jobs::JobWaitType::SUSPEND_FIBER, "suspend fiber", allocationsPerThread);

	return isHelpClean && isFiberClean ? 0 : 1;
}
