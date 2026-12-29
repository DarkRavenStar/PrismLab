// Source/Core/VirtualMemory.h
// Reserve address space, then commit pages on demand, and map memory with guard pages.
//
//   - It uses VirtualAlloc on Windows, mmap + mprotect elsewhere.
//   - VirtualMemory.cpp is the only place that asks the system for anonymous memory.
//   - Arenas, PageAllocator, fiber stacks and platform::ReserveAddressSpace all go through these calls.
//
// USAGE:
//   void* base = core::ReserveVirtualMemory(1ull << 30);        // 1 GiB of address space, no physical memory yet
//   if (base == nullptr || !core::CommitVirtualMemory(base, 64 * 1024)) { /* refused */ }  // first 64 KiB, zeroed
//   core::ReleaseVirtualMemory(base, 1ull << 30);
//   core::GuardedMapping stack;
//   if (core::MapGuardedMemory(64 * 1024, 1, stack)) { ... core::UnmapGuardedMemory(stack); }  // 1 guard page below
// Sizes and addresses are multiples of GetPageSize() (Allocator.h); the functions round sizes up.

#pragma once

#include "Core/BasicTypes.h"

namespace core
{
	// nullptr when the address space is not available.
	[[nodiscard]] void* ReserveVirtualMemory(u64 size);

	// Makes [memory, memory + size) readable and writable; false when the system is out of memory.
	[[nodiscard]] bool CommitVirtualMemory(void* memory, u64 size);

	// Returns the pages of [memory, memory + size) to the system; the range stays reserved (contents are lost). False
	// when the system refuses; on POSIX the contents may already be discarded even if protection fails.
	[[nodiscard]] bool DecommitVirtualMemory(void* memory, u64 size);

	// Releases a whole reservation made by ReserveVirtualMemory with the same size. False when the system refuses
	// (a wrong address or size); there is nothing to retry.
	bool ReleaseVirtualMemory(void* memory, u64 size);

	// Inaccessible guard pages followed by readable and writable bytes (fiber stacks, which grow down into the guard).
	struct GuardedMapping
	{
		u8* m_Base = nullptr; // start of the guard pages
		u64 m_SizeBytes = 0; // guard and usable bytes together
		u64 m_GuardSize = 0;
		u8* m_Usable = nullptr; // lowest usable byte, m_Base + m_GuardSize
		u64 m_UsableSize = 0;
	};

	// `usableSize` rounded up to whole pages above `guardPageCount` guard pages. On POSIX the usable pages are backed
	// on first touch; on Windows they are committed at once. False (and an empty mapping) when the system refuses.
	[[nodiscard]] bool MapGuardedMemory(u64 usableSize, u32 guardPageCount, GuardedMapping& mapping);

	// Releases the mapping and empties the struct; an empty one is ignored.
	void UnmapGuardedMemory(GuardedMapping& mapping);
} // namespace core
