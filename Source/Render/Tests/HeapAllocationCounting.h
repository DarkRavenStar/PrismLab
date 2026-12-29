// Source/Render/Tests/HeapAllocationCounting.h
// Counts the global heap allocations of a test executable by replacing the global allocation functions.
//
// Include it:
//   - From exactly one translation unit of the executable (replacement functions are defined once per program).
//   - Not under ThreadSanitizer, whose runtime defines them (Cmake/Sanitizers.cmake).
//
// Usage:
//   - A test sets g_HeapCounter.m_IsCounting around the code it watches and reads m_Count.
//   - Every other test behaves as before because the replacement forwards to the C runtime.
//
// Why:
//   - core::AllocationTracker would not do here.
//   - It sees only what goes through a core::Allocator, not the std::vector storage.

#pragma once

#include <atomic>
#include <cstddef>
#include <cstdlib>
#include <new>

#include "Core/BasicTypes.h"

namespace
{
	// Atomics only keep a stray thread from tearing the numbers.
	struct HeapAllocationCounter
	{
		std::atomic<bool> m_IsCounting{ false };
		std::atomic<u64> m_Count{ 0 };
	};

	HeapAllocationCounter g_HeapCounter;

	// Null when the system has no memory left.
	void* TryCountedAllocate(std::size_t size, std::size_t alignment) noexcept
	{
		if (g_HeapCounter.m_IsCounting.load(std::memory_order_relaxed))
		{
			g_HeapCounter.m_Count.fetch_add(1, std::memory_order_relaxed);
		}

		void* memory = nullptr;
#if defined(_WIN32)
		memory = _aligned_malloc(size == 0 ? 1 : size, alignment);
#else
		memory = std::aligned_alloc(alignment, ((size == 0 ? 1 : size) + alignment - 1) / alignment * alignment);
#endif

		return memory;
	}

	void* CountedAllocate(std::size_t size, std::size_t alignment)
	{
		void* memory = TryCountedAllocate(size, alignment);

		if (memory == nullptr)
		{
			throw std::bad_alloc();
		}

		return memory;
	}

	void CountedFree(void* memory)
	{
#if defined(_WIN32)
		_aligned_free(memory);
#else
		std::free(memory);
#endif
	}
} // namespace

// Replacement global allocation functions (the whole test executable): count, then allocate. The default alignment goes through
// the same path so one release function matches every form. Every form is replaced, the nothrow ones too (std::stable_sort
// takes its buffer through them): one left to the runtime would hand memory to a release function that is not its own.
void* operator new(std::size_t size)
{
	return CountedAllocate(size, alignof(std::max_align_t));
}

void* operator new[](std::size_t size)
{
	return CountedAllocate(size, alignof(std::max_align_t));
}

void* operator new(std::size_t size, std::align_val_t alignment)
{
	return CountedAllocate(size, static_cast<std::size_t>(alignment));
}

void* operator new[](std::size_t size, std::align_val_t alignment)
{
	return CountedAllocate(size, static_cast<std::size_t>(alignment));
}

void operator delete(void* memory) noexcept
{
	CountedFree(memory);
}

void operator delete[](void* memory) noexcept
{
	CountedFree(memory);
}

void operator delete(void* memory, std::size_t) noexcept
{
	CountedFree(memory);
}

void operator delete[](void* memory, std::size_t) noexcept
{
	CountedFree(memory);
}

void operator delete(void* memory, std::align_val_t) noexcept
{
	CountedFree(memory);
}

void operator delete[](void* memory, std::align_val_t) noexcept
{
	CountedFree(memory);
}

void operator delete(void* memory, std::size_t, std::align_val_t) noexcept
{
	CountedFree(memory);
}

void operator delete[](void* memory, std::size_t, std::align_val_t) noexcept
{
	CountedFree(memory);
}

void* operator new(std::size_t size, const std::nothrow_t&) noexcept
{
	return TryCountedAllocate(size, alignof(std::max_align_t));
}

void* operator new(std::size_t size, std::align_val_t alignment, const std::nothrow_t&) noexcept
{
	return TryCountedAllocate(size, static_cast<std::size_t>(alignment));
}

void* operator new[](std::size_t size, const std::nothrow_t&) noexcept
{
	return TryCountedAllocate(size, alignof(std::max_align_t));
}

void* operator new[](std::size_t size, std::align_val_t alignment, const std::nothrow_t&) noexcept
{
	return TryCountedAllocate(size, static_cast<std::size_t>(alignment));
}

void operator delete(void* memory, const std::nothrow_t&) noexcept
{
	CountedFree(memory);
}

void operator delete(void* memory, std::align_val_t, const std::nothrow_t&) noexcept
{
	CountedFree(memory);
}

void operator delete[](void* memory, const std::nothrow_t&) noexcept
{
	CountedFree(memory);
}

void operator delete[](void* memory, std::align_val_t, const std::nothrow_t&) noexcept
{
	CountedFree(memory);
}
