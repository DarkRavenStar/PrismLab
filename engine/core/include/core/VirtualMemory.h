// engine/core/include/core/VirtualMemory.h
// Reserve address space, then commit pages on demand (VirtualAlloc on Windows, mmap + mprotect elsewhere).
// USAGE:
//   void* base = core::ReserveVirtualMemory(1ull << 30);        // 1 GiB of address space, no physical memory yet
//   core::CommitVirtualMemory(base, 64 * 1024);                  // first 64 KiB usable (zero-filled)
//   core::ReleaseVirtualMemory(base, 1ull << 30);
// Sizes and addresses are multiples of GetPageSize() (Allocator.h); the functions round sizes up.
#pragma once

#include <core/BasicTypes.h>

namespace core
{
    // nullptr when the address space is not available.
    void* ReserveVirtualMemory(u64 size);
    // Makes [memory, memory + size) readable and writable; false when the system is out of memory.
    bool CommitVirtualMemory(void* memory, u64 size);
    // Returns the pages of [memory, memory + size) to the system; the range stays reserved (contents are lost).
    void DecommitVirtualMemory(void* memory, u64 size);
    // Releases a whole reservation made by ReserveVirtualMemory with the same size.
    void ReleaseVirtualMemory(void* memory, u64 size);
}  // namespace core
