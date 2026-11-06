// engine/platform/include/platform/VirtualMemory.h
// Reserve / commit / decommit address space for allocators, and read-only memory-mapped files.
// Paradigm: DOD. A region is a plain record; the calls are free functions. Offsets and sizes must be multiples of the page size.
// Windows: VirtualAlloc(MEM_RESERVE / MEM_COMMIT), VirtualFree(MEM_DECOMMIT / MEM_RELEASE), CreateFileMapping.
// Linux, Android, HarmonyOS: mmap(PROT_NONE), mprotect, madvise(MADV_DONTNEED), munmap, mmap(PROT_READ).
#pragma once

#include <platform/PlatformConfig.h>

namespace platform
{
    struct VirtualRegion
    {
        void* m_Base = nullptr;
        u64 m_SizeBytes = 0;  // reserved size
    };

    struct MappedFile
    {
        const void* m_Data = nullptr;
        u64 m_SizeBytes = 0;
        void* m_NativeHandles[2] = {};  // Windows: file and mapping handle; POSIX: unused
    };

    // Size of one page (4096 on x86-64 and most phones, 16384 on some newer ones). Query it, never assume it.
    u64 GetPageSize();

    // Reservation granularity (Windows 64 KiB; the page size elsewhere).
    u64 GetReservationGranularity();

    // Rounds up to a multiple of `alignment`, which must be a power of two. Pure.
    constexpr u64 AlignUp(u64 value, u64 alignment)
    {
        return (value + alignment - 1) & ~(alignment - 1);
    }

    constexpr bool IsAligned(u64 value, u64 alignment)
    {
        return (value & (alignment - 1)) == 0;
    }

    // Reserves address space without backing memory; touching it faults. The size is rounded up to the granularity.
    PlatformStatus ReserveAddressSpace(u64 sizeBytes, VirtualRegion& region);

    // Makes [offset, offset + size) of the region readable and writable; contents start as zero.
    PlatformStatus CommitPages(const VirtualRegion& region, u64 offsetBytes, u64 sizeBytes);

    // Gives the memory back to the system but keeps the address range reserved. Contents are lost.
    PlatformStatus DecommitPages(const VirtualRegion& region, u64 offsetBytes, u64 sizeBytes);

    // Releases the whole reservation (committed pages included).
    PlatformStatus ReleaseAddressSpace(VirtualRegion& region);

    // Maps a whole file read-only. NOT_FOUND when it does not exist; a zero-length file maps to an empty view.
    PlatformStatus MapFileReadOnly(const char* path, MappedFile& file);

    void UnmapFile(MappedFile& file);
}  // namespace platform
