// Source/Core/VirtualMemory.cpp
// The engine's anonymous virtual memory calls: VirtualAlloc / VirtualFree on Windows, mmap / mprotect / madvise /
// munmap elsewhere.
#include "Core/VirtualMemory.h"

#include <cstddef>
#include <cstdint>

#include "Core/Allocator.h"

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <sys/mman.h>
#include <unistd.h>
#endif

namespace
{
	// True when `size`, rounded up to whole pages, neither wraps u64 nor passes the size_t the system calls take (a
	// 32-bit target would cut it and map far less than was asked for).
	bool FitsAddressSpace(u64 size, u64 pageSize)
	{
		return size <= static_cast<u64>(SIZE_MAX) - (pageSize - 1);
	}
} // namespace

namespace core
{
	u64 GetPageSize()
	{
		static const u64 pageSize = []
		{
#if defined(_WIN32)
			SYSTEM_INFO info;
			GetSystemInfo(&info);
			return static_cast<u64>(info.dwPageSize);
#else
			return static_cast<u64>(sysconf(_SC_PAGESIZE));
#endif
		}();

		return pageSize;
	}

	void* ReserveVirtualMemory(u64 size)
	{
		if (!FitsAddressSpace(size, GetPageSize()))
		{
			return nullptr;
		}

		const u64 bytes = AlignUp(size ? size : 1, GetPageSize());
#if defined(_WIN32)
		return VirtualAlloc(nullptr, static_cast<SIZE_T>(bytes), MEM_RESERVE, PAGE_NOACCESS);
#else
		void* memory = mmap
		(
			nullptr,
			static_cast<size_t>(bytes),
			PROT_NONE,
			MAP_PRIVATE | MAP_ANONYMOUS,
			-1,
			0
		);

		return memory == MAP_FAILED ? nullptr : memory;
#endif
	}

	bool CommitVirtualMemory(void* memory, u64 size)
	{
		if (!FitsAddressSpace(size, GetPageSize()))
		{
			return false;
		}

		const u64 bytes = AlignUp(size, GetPageSize());
#if defined(_WIN32)
		return VirtualAlloc(memory, static_cast<SIZE_T>(bytes), MEM_COMMIT, PAGE_READWRITE) !=
			nullptr;
#else
		return mprotect(memory, static_cast<size_t>(bytes), PROT_READ | PROT_WRITE) == 0;
#endif
	}

	bool DecommitVirtualMemory(void* memory, u64 size)
	{
		// VirtualFree reads a size of 0 at the start of a reservation as "decommit all of it".
		if (size == 0)
		{
			return true;
		}

		if (!FitsAddressSpace(size, GetPageSize()))
		{
			return false;
		}

		const u64 bytes = AlignUp(size, GetPageSize());
#if defined(_WIN32)
		return VirtualFree(memory, static_cast<SIZE_T>(bytes), MEM_DECOMMIT) != 0;
#else
		// DONTNEED frees the pages (they read back as zero on the next commit); PROT_NONE makes stray access fault.
		const bool isAdvised = madvise(memory, static_cast<size_t>(bytes), MADV_DONTNEED) == 0;

		if (!isAdvised)
		{
			return false;
		}

		const bool isProtected = mprotect(memory, static_cast<size_t>(bytes), PROT_NONE) == 0;

		return isProtected;
#endif
	}

	bool ReleaseVirtualMemory(void* memory, u64 size)
	{
#if defined(_WIN32)
		MARK_UNUSED(size);
		return VirtualFree(memory, 0, MEM_RELEASE) != 0; // the size must be 0 with MEM_RELEASE
#else
		// A size that wraps or is cut when rounded would unmap only the first pages of the reservation.
		if (!FitsAddressSpace(size, GetPageSize()))
		{
			return false;
		}

		return munmap(memory, static_cast<size_t>(AlignUp(size ? size : 1, GetPageSize()))) == 0;
#endif
	}

	bool MapGuardedMemory(u64 usableSize, u32 guardPageCount, GuardedMapping& mapping)
	{
		mapping = GuardedMapping{};
		const u64 pageSize = GetPageSize(); // 4 KB, or 16 KB on some arm64
		const u64 guardSize = guardPageCount * pageSize;

		// The guard pages and the rounded usable bytes together must fit as well.
		const bool doesUsableFit = FitsAddressSpace(usableSize, pageSize);

		if (!doesUsableFit)
		{
			return false;
		}

		const u64 usableBytes = AlignUp(usableSize ? usableSize : 1, pageSize);

		if (guardSize > static_cast<u64>(SIZE_MAX) - usableBytes)
		{
			return false;
		}

		const u64 totalSize = guardSize + usableBytes;
#if defined(_WIN32)
		u8* base = static_cast<u8*>(ReserveVirtualMemory(totalSize));

		if (base == nullptr)
		{
			return false;
		}

		// The guard pages stay reserved and uncommitted, so touching them faults.
		if (!CommitVirtualMemory(base + guardSize, usableBytes))
		{
			ReleaseVirtualMemory(base, totalSize);

			return false;
		}
#else
		// Writable from the start, pages backed on first touch. MAP_NORESERVE keeps an unused stack at address space
		// only: without it, a system in strict overcommit mode (vm.overcommit_memory = 2) charges the whole writable
		// mapping against its commit limit up front.
#if defined(MAP_NORESERVE)
		constexpr int GUARDED_MAP_FLAGS = MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE;
#else
		constexpr int GUARDED_MAP_FLAGS = MAP_PRIVATE | MAP_ANONYMOUS;
#endif
		void* memory = mmap
		(
			nullptr,
			static_cast<size_t>(totalSize),
			PROT_READ | PROT_WRITE,
			GUARDED_MAP_FLAGS,
			-1,
			0
		);

		if (memory == MAP_FAILED)
		{
			return false;
		}

		if (mprotect(memory, static_cast<size_t>(guardSize), PROT_NONE) != 0)
		{
			munmap(memory, static_cast<size_t>(totalSize));

			return false;
		}

		u8* base = static_cast<u8*>(memory);
#endif
		mapping = GuardedMapping{
			.m_Base = base,
			.m_SizeBytes = totalSize,
			.m_GuardSize = guardSize,
			.m_Usable = base + guardSize,
			.m_UsableSize = usableBytes,
		};

		return true;
	}

	void UnmapGuardedMemory(GuardedMapping& mapping)
	{
		if (mapping.m_Base != nullptr)
		{
			ReleaseVirtualMemory(mapping.m_Base, mapping.m_SizeBytes);
		}

		mapping = GuardedMapping{};
	}
} // namespace core
