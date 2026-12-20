// Source/Core/Allocator.h
// Allocator: a fat pointer {context, function table} passed by value to every function that allocates (Zig style).
// USAGE:
//   void BuildTable(core::Allocator persistent, core::Allocator scratch);    // the caller decides where memory comes from
//   u32* rows = core::AllocateArray<u32>(scratch, count);                     // value-initialised, nullptr when out of memory
//   core::FreeArray(scratch, rows, count);                                    // sized free: allocators need no headers
//   Node* node = core::Create<Node>(persistent, Node{ .m_Id = 3 });  core::Destroy(persistent, node);
// IMPLEMENTATIONS: HeapAllocator, CrtHeapAllocator, PageAllocator (here); ArenaAllocator (Arena.h); StackFrontAllocator and
//   StackBackAllocator (StackAllocator.h); BlockPoolAllocator (BlockPool.h); TrackingAllocator (TrackingAllocator.h);
//   frame and per-thread scratch allocators (MemoryContext.h).
// Allocators are not thread-safe unless their header says so; every thread uses its own (see ScratchArenas).

#pragma once

#include <cstring>
#include <new>
#include <type_traits>
#include <utility>

#include "Core/BasicTypes.h"

namespace core
{
	// Alignment of plain malloc on every platform PrismLab targets (alignof(std::max_align_t) is 8 on 32-bit MSVC, 16
	// elsewhere); larger alignments take the aligned path.
	inline constexpr u64 MALLOC_ALIGNMENT = 16;

	// Returns `size` bytes aligned to `alignment` (a power of two), or nullptr. The memory is not initialised.
	using AllocateFunction = void* (*)(void* context, u64 size, u64 alignment);
	// Grows or shrinks `memory` in place; returns false (and changes nothing) when it cannot. Never moves the block.
	using ResizeFunction = bool (*)(void* context, void* memory, u64 oldSize, u64 newSize, u64 alignment);
	// Releases a block from this allocator; `size` and `alignment` are the ones it was allocated (or last resized) with.
	using FreeFunction = void (*)(void* context, void* memory, u64 size, u64 alignment);

	// One table per allocator kind, shared by every instance of that kind (static storage).
	struct AllocatorFunctions
	{
		AllocateFunction m_Allocate = nullptr;
		ResizeFunction m_Resize = nullptr;
		FreeFunction m_Free = nullptr;
		// Optional (nullptr = allocate, then memset). Returns zero-filled memory like m_Allocate; an allocator that gets
		// fresh pages from the operating system (mimalloc, calloc, VirtualAlloc, mmap) knows they are already zero and
		// skips the memset, so a huge request is not committed page by page.
		AllocateFunction m_AllocateZeroed = nullptr;
	};

	// Two pointers, passed by value: 16 bytes, two registers in the x64 and arm64 calling conventions.
	struct Allocator
	{
		void* m_Context = nullptr;
		const AllocatorFunctions* m_Functions = nullptr;
	};

	// Whether systems use the allocators passed to them (arena, frame, scratch, pool, mimalloc) or the C runtime heap behind
	// the same interface. Selected at run time in MemoryContext; the CMake option PRISMLAB_ALLOCATORS (passed | global)
	// sets the default.
	enum class AllocatorMode : u8
	{
		PASSED, // scratch and frame memory come from arenas, persistent memory from HeapAllocator (mimalloc)
		GLOBAL, // every allocator is CrtHeapAllocator: one malloc and one free per allocation, as with std containers
	};

#if defined(PRISMLAB_ALLOCATORS_GLOBAL) && PRISMLAB_ALLOCATORS_GLOBAL
	inline constexpr AllocatorMode DEFAULT_ALLOCATOR_MODE = AllocatorMode::GLOBAL;
#else
	inline constexpr AllocatorMode DEFAULT_ALLOCATOR_MODE = AllocatorMode::PASSED;
#endif

	const char* AllocatorModeName(AllocatorMode mode);

	// The general-purpose heap, chosen by the CMake option PRISMLAB_HEAP: mimalloc (https://github.com/microsoft/mimalloc,
	// the default when Source/Core is built with ENGINE_MIMALLOC_DIR), binned (our BinnedHeap.h) or crt. Thread-safe. Resize grows in place only within the block's size
	// class (mi_expand); otherwise growing containers fall back to allocate + copy + free.
	Allocator HeapAllocator();

	// malloc / free (aligned variants above MALLOC_ALIGNMENT), whatever HeapAllocator is. Thread-safe. Resize only
	// shrinks. The reference point for measurements (AllocatorMode::GLOBAL).
	Allocator CrtHeapAllocator();

	// mimalloc directly, whatever HeapAllocator is (for comparisons); the C runtime heap when mimalloc is not built in.
	Allocator MimallocHeapAllocator();

	bool HasMimalloc();

	// "mimalloc", "binned" or "crt": what HeapAllocator uses in this build.
	const char* HeapAllocatorName();

	// Whole pages straight from the operating system (VirtualAlloc, mmap). Thread-safe. For large, long-lived blocks:
	// arena backing stores, big tables. Sizes round up to the page size; alignment up to the page size is free.
	Allocator PageAllocator();

	u64 GetPageSize();

	inline bool IsValid(Allocator allocator)
	{
		return allocator.m_Functions != nullptr;
	}

	inline bool IsPowerOfTwo(u64 value)
	{
		return value != 0 && (value & (value - 1)) == 0;
	}

	// `alignment` must be a power of two; the addition must not overflow.
	inline u64 AlignUp(u64 value, u64 alignment)
	{
		return (value + alignment - 1) & ~(alignment - 1);
	}

	// Returns uninitialised memory, or nullptr on failure; alignment must be a power of two.
	[[nodiscard]] inline void* Allocate(Allocator allocator, u64 size, u64 alignment = MALLOC_ALIGNMENT)
	{
		// a named local, so a breakpoint can show the block before it is returned
		void* memory = allocator.m_Functions->m_Allocate(allocator.m_Context, size, alignment);

		return memory;
	}

	// Like Allocate, but every byte is zero. Uses the allocator's zeroed entry when it has one, otherwise memsets.
	[[nodiscard]] inline void* AllocateZeroed(Allocator allocator, u64 size, u64 alignment = MALLOC_ALIGNMENT)
	{
		if (allocator.m_Functions->m_AllocateZeroed)
		{
			return allocator.m_Functions->m_AllocateZeroed(allocator.m_Context, size, alignment);
		}

		void* memory = allocator.m_Functions->m_Allocate(allocator.m_Context, size, alignment);

		if (memory)
		{
			std::memset(memory, 0, static_cast<size_t>(size));
		}

		return memory;
	}

	// Resizes in place; false leaves the original block unchanged. Pass its current size and alignment.
	[[nodiscard]] inline bool Resize(
		Allocator allocator,
		void* memory,
		u64 oldSize,
		u64 newSize,
		u64 alignment = MALLOC_ALIGNMENT
	)
	{
		const AllocatorFunctions& functions = *allocator.m_Functions;
		const bool didResize = functions.m_Resize(allocator.m_Context, memory, oldSize, newSize, alignment);

		return didResize;
	}

	// Pass the block's current size and alignment; nullptr is accepted.
	inline void Free(Allocator allocator, void* memory, u64 size, u64 alignment = MALLOC_ALIGNMENT)
	{
		if (memory)
		{
			allocator.m_Functions->m_Free(allocator.m_Context, memory, size, alignment);
		}
	}

	// Resize in place when the allocator can, otherwise allocate, copy min(oldSize, newSize) bytes and free the old
	// block. Returns nullptr (and leaves `memory` valid) when out of memory. memory == nullptr allocates.
	[[nodiscard]] void* Reallocate
	(
		Allocator allocator,
		void* memory,
		u64 oldSize,
		u64 newSize,
		u64 alignment = MALLOC_ALIGNMENT
	);

	// Copies `length` characters plus a terminator. nullptr when out of memory. Free with Free(allocator, p, length + 1, 1).
	[[nodiscard]] char* CopyString(Allocator allocator, const char* text, u64 length);

	// The largest block any backend can address: size_t is 32 bits on 32-bit targets, so a u64 byte count above it would
	// be truncated by the cast inside the backend, and the caller would write past the short block.
	inline constexpr u64 MAX_ALLOCATION_BYTES = static_cast<u64>(~size_t{ 0 });

	// ---- Typed helpers. T must be trivially relocatable in practice; arrays are value-initialised (zero for scalars).

	// Returns raw, uninitialised storage, or nullptr on allocation failure or size overflow.
	template <typename T>
	[[nodiscard]] T* AllocateArrayUninitialized(Allocator allocator, u64 count)
	{
		static_assert(std::is_trivially_default_constructible_v<T>);

		if (count > MAX_ALLOCATION_BYTES / sizeof(T))
		{
			return nullptr;
		}

		return static_cast<T*>(Allocate(allocator, sizeof(T) * count, alignof(T)));
	}

	template <typename T>
	[[nodiscard]] T* AllocateArray(Allocator allocator, u64 count)
	{
		static_assert(std::is_trivially_destructible_v<T>, "FreeArray runs no destructors; use Create/Destroy");

		if (count > MAX_ALLOCATION_BYTES / sizeof(T))
		{
			return nullptr;
		}

		T* items = static_cast<T*>(Allocate(allocator, sizeof(T) * count, alignof(T)));

		if (items)
		{
			for (u64 i = 0; i < count; ++i)
			{
				new (items + i) T{};
			}
		}

		return items;
	}

	// `count` items of raw zero bytes, no constructors run (what calloc gave pools). nullptr when out of memory or too big.
	// Goes through the allocator's zeroed entry, so a large request on fresh OS pages is not touched.
	template <typename T>
	[[nodiscard]] T* AllocateZeroedArray(Allocator allocator, u64 count)
	{
		static_assert(std::is_trivially_destructible_v<T>);

		if (count > MAX_ALLOCATION_BYTES / sizeof(T))
		{
			return nullptr;
		}

		return static_cast<T*>(AllocateZeroed(allocator, sizeof(T) * count, alignof(T)));
	}

	// Pass the current allocation count; no element destructors are called.
	template <typename T>
	void FreeArray(Allocator allocator, T* items, u64 count)
	{
		Free(allocator, items, sizeof(T) * count, alignof(T));
	}

	// One object, constructed in place (any type, destructors included). nullptr when out of memory.
	template <typename T, typename... Arguments>
	[[nodiscard]] T* Create(Allocator allocator, Arguments&&... arguments)
	{
		void* memory = Allocate(allocator, sizeof(T), alignof(T));

		return memory ? new (memory) T(std::forward<Arguments>(arguments)...) : nullptr;
	}

	template <typename T>
	void Destroy(Allocator allocator, T* object)
	{
		if (object)
		{
			object->~T();
			Free(allocator, object, sizeof(T), alignof(T));
		}
	}
} // namespace core
