// Source/Platform/VirtualMemory.h
// Reserve / commit / decommit address space for allocators, and read-only memory-mapped files.
//
// How it works:
//   - A region is a plain record. The calls are free functions.
//   - Offsets and sizes must be multiples of the page size.
//   - The anonymous memory calls forward to Core/VirtualMemory.h and add status values and range checks.
//   - Mapped files: CreateFileMapping on Windows, mmap(PROT_READ) on Linux, Android and OpenHarmony/HarmonyOS.
//
// Status:
//   - Not used by the application yet. Only tests use it.
//   - It builds as engine::platform_study.

#pragma once

#include "Platform/PlatformConfig.h"

namespace platform
{
	struct VirtualRegion
	{
		void* m_Base = nullptr;
		u64 m_SizeBytes = 0; // reserved size
	};

	struct MappedFile
	{
		const void* m_Data = nullptr;
		u64 m_SizeBytes = 0;
		void* m_NativeHandles[2] = {}; // Windows: file and mapping handle; POSIX: unused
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

	// `alignment` must be a power of two.
	constexpr bool IsAligned(u64 value, u64 alignment)
	{
		return (value & (alignment - 1)) == 0;
	}

	// Reserves address space without backing memory; touching it faults. The size is rounded up to the granularity.
	[[nodiscard]] PlatformStatus ReserveAddressSpace(u64 sizeBytes, VirtualRegion& region);

	// Makes [offset, offset + size) of the region readable and writable; contents start as zero.
	[[nodiscard]] PlatformStatus CommitPages(const VirtualRegion& region, u64 offsetBytes, u64 sizeBytes);

	// Gives the memory back to the system but keeps the address range reserved. Contents are lost.
	[[nodiscard]] PlatformStatus DecommitPages(const VirtualRegion& region, u64 offsetBytes, u64 sizeBytes);

	// Releases the whole reservation (committed pages included).
	[[nodiscard]] PlatformStatus ReleaseAddressSpace(VirtualRegion& region);

	// Maps a whole file read-only. NOT_FOUND when it does not exist; a zero-length file maps to an empty view. The mapping
	// does not prevent another process from truncating or replacing it; callers must keep the file stable while reading.
	[[nodiscard]] PlatformStatus MapFileReadOnly(const char* path, MappedFile& file);

	// Invalidates the mapped data and resets the record; an empty record is safe to pass.
	void UnmapFile(MappedFile& file);
} // namespace platform
