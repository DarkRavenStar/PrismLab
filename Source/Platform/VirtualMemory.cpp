// Source/Platform/VirtualMemory.cpp
// Reserve / commit / decommit with status values and range checks over Core/VirtualMemory.h, and read-only file
// mapping: Windows (CreateFileMapping) and the Linux kernel family (mmap).

#include "Platform/VirtualMemory.h"

#include "Core/Allocator.h"
#include "Core/VirtualMemory.h"
#include "Platform/WidePath.h"

#if PLATFORM_IS_WINDOWS
#include <windows.h>
#elif PLATFORM_HAS_LINUX_KERNEL
#include <cerrno>

#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace
{
	// True when [offset, offset + size) lies inside the region and both are page multiples.
	bool IsValidRange(const platform::VirtualRegion& region, u64 offsetBytes, u64 sizeBytes, u64 pageSize)
	{
		if (region.m_Base == nullptr || sizeBytes == 0)
		{
			return false;
		}

		const bool isOffsetAligned = platform::IsAligned(offsetBytes, pageSize);
		const bool isSizeAligned = platform::IsAligned(sizeBytes, pageSize);

		if (!isOffsetAligned || !isSizeAligned)
		{
			return false;
		}

		return offsetBytes <= region.m_SizeBytes && sizeBytes <= region.m_SizeBytes - offsetBytes;
	}

#if PLATFORM_IS_WINDOWS
	constexpr u32 WIDE_PATH_CAPACITY = 1024;

	platform::PlatformStatus GetStatusFromLastError()
	{
		switch (GetLastError())
		{
			case ERROR_FILE_NOT_FOUND:
			case ERROR_PATH_NOT_FOUND: return platform::PlatformStatus::NOT_FOUND;
			case ERROR_ACCESS_DENIED: return platform::PlatformStatus::PERMISSION_DENIED;
			case ERROR_NOT_ENOUGH_MEMORY:
			case ERROR_OUTOFMEMORY: return platform::PlatformStatus::OUT_OF_MEMORY;
			default: return platform::PlatformStatus::IO_ERROR;
		}
	}
#elif PLATFORM_HAS_LINUX_KERNEL
	platform::PlatformStatus GetStatusFromErrno()
	{
		switch (errno)
		{
			case ENOENT: return platform::PlatformStatus::NOT_FOUND;
			case EACCES:
			case EPERM: return platform::PlatformStatus::PERMISSION_DENIED;
			case ENOMEM: return platform::PlatformStatus::OUT_OF_MEMORY;
			case EINVAL: return platform::PlatformStatus::INVALID_ARGUMENT;
			default: return platform::PlatformStatus::IO_ERROR;
		}
	}
#endif
} // namespace

namespace platform
{
	u64 GetPageSize()
	{
		return core::GetPageSize();
	}

	PlatformStatus ReserveAddressSpace(u64 sizeBytes, VirtualRegion& region)
	{
		if (sizeBytes == 0 || region.m_Base != nullptr)
		{
			return PlatformStatus::INVALID_ARGUMENT;
		}

		const u64 rounded = AlignUp(sizeBytes, GetReservationGranularity());

		if (rounded < sizeBytes)
		{
			return PlatformStatus::INVALID_ARGUMENT; // rounding up passed the largest u64
		}

		void* base = core::ReserveVirtualMemory(rounded);

		if (base == nullptr)
		{
			return PlatformStatus::OUT_OF_MEMORY;
		}

		region = { .m_Base = base, .m_SizeBytes = rounded };

		return PlatformStatus::OK;
	}

	PlatformStatus CommitPages(const VirtualRegion& region, u64 offsetBytes, u64 sizeBytes)
	{
		if (!IsValidRange(region, offsetBytes, sizeBytes, GetPageSize()))
		{
			return PlatformStatus::INVALID_ARGUMENT;
		}

		void* address = static_cast<u8*>(region.m_Base) + offsetBytes;

		return core::CommitVirtualMemory(address, sizeBytes) ? PlatformStatus::OK
			: PlatformStatus::OUT_OF_MEMORY;
	}

	PlatformStatus DecommitPages(const VirtualRegion& region, u64 offsetBytes, u64 sizeBytes)
	{
		if (!IsValidRange(region, offsetBytes, sizeBytes, GetPageSize()))
		{
			return PlatformStatus::INVALID_ARGUMENT;
		}

		void* address = static_cast<u8*>(region.m_Base) + offsetBytes;

		return core::DecommitVirtualMemory(address, sizeBytes) ? PlatformStatus::OK
			: PlatformStatus::IO_ERROR;
	}

	PlatformStatus ReleaseAddressSpace(VirtualRegion& region)
	{
		if (region.m_Base == nullptr)
		{
			return PlatformStatus::INVALID_ARGUMENT;
		}

		const bool didRelease = core::ReleaseVirtualMemory(region.m_Base, region.m_SizeBytes);
		region = VirtualRegion{};

		return didRelease ? PlatformStatus::OK : PlatformStatus::IO_ERROR;
	}

#if PLATFORM_IS_WINDOWS
	u64 GetReservationGranularity()
	{
		SYSTEM_INFO info = {};
		GetSystemInfo(&info);

		return info.dwAllocationGranularity;
	}

	PlatformStatus MapFileReadOnly(const char* path, MappedFile& file)
	{
		if (file.m_Data != nullptr || file.m_NativeHandles[0] != nullptr || file.m_NativeHandles[1] != nullptr)
		{
			return PlatformStatus::INVALID_ARGUMENT;
		}

		wchar_t widePath[WIDE_PATH_CAPACITY];

		if (!platform::detail::ConvertUTF8ToWidePath(path, widePath, static_cast<int>(WIDE_PATH_CAPACITY)))
		{
			return PlatformStatus::INVALID_ARGUMENT;
		}

		HANDLE fileHandle =
			CreateFileW(widePath, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);

		if (fileHandle == INVALID_HANDLE_VALUE)
		{
			return GetStatusFromLastError();
		}

		LARGE_INTEGER size = {};

		if (!GetFileSizeEx(fileHandle, &size))
		{
			const PlatformStatus status = GetStatusFromLastError();
			CloseHandle(fileHandle);

			return status;
		}

		if (size.QuadPart == 0)
		{
			CloseHandle(fileHandle); // an empty file cannot be mapped: give an empty view

			return PlatformStatus::OK;
		}

		HANDLE mappingHandle = CreateFileMappingW(fileHandle, nullptr, PAGE_READONLY, 0, 0, nullptr);

		if (mappingHandle == nullptr)
		{
			const PlatformStatus status = GetStatusFromLastError();
			CloseHandle(fileHandle);

			return status;
		}

		const void* view = MapViewOfFile(mappingHandle, FILE_MAP_READ, 0, 0, 0);

		if (view == nullptr)
		{
			const PlatformStatus status = GetStatusFromLastError();
			CloseHandle(mappingHandle);
			CloseHandle(fileHandle);

			return status;
		}

		file.m_Data = view;
		file.m_SizeBytes = static_cast<u64>(size.QuadPart);
		file.m_NativeHandles[0] = fileHandle;
		file.m_NativeHandles[1] = mappingHandle;

		return PlatformStatus::OK;
	}

	void UnmapFile(MappedFile& file)
	{
		if (file.m_Data != nullptr)
		{
			UnmapViewOfFile(file.m_Data);
		}

		if (file.m_NativeHandles[1] != nullptr)
		{
			CloseHandle(static_cast<HANDLE>(file.m_NativeHandles[1]));
		}

		if (file.m_NativeHandles[0] != nullptr)
		{
			CloseHandle(static_cast<HANDLE>(file.m_NativeHandles[0]));
		}

		file = MappedFile{};
	}

#elif PLATFORM_HAS_LINUX_KERNEL
	u64 GetReservationGranularity()
	{
		return GetPageSize();
	}

	PlatformStatus MapFileReadOnly(const char* path, MappedFile& file)
	{
		if (path == nullptr || file.m_Data != nullptr || file.m_NativeHandles[0] != nullptr ||
			file.m_NativeHandles[1] != nullptr)
		{
			return PlatformStatus::INVALID_ARGUMENT;
		}

		const int descriptor = open(path, O_RDONLY | O_CLOEXEC);

		if (descriptor < 0)
		{
			return GetStatusFromErrno();
		}

		struct stat info = {};

		if (fstat(descriptor, &info) != 0)
		{
			const PlatformStatus status = GetStatusFromErrno();
			close(descriptor);

			return status;
		}

		if (!S_ISREG(info.st_mode))
		{
			close(descriptor);

			return PlatformStatus::INVALID_ARGUMENT; // a directory or a device
		}

		if (info.st_size == 0)
		{
			close(descriptor);

			return PlatformStatus::OK; // empty view
		}

		void* view = mmap(nullptr, static_cast<size_t>(info.st_size), PROT_READ, MAP_PRIVATE, descriptor, 0);

		const PlatformStatus status = view != MAP_FAILED ? PlatformStatus::OK : GetStatusFromErrno();

		close(descriptor); // the mapping stays valid after the descriptor is closed

		if (status != PlatformStatus::OK)
		{
			return status;
		}

		file.m_Data = view;
		file.m_SizeBytes = static_cast<u64>(info.st_size);

		return PlatformStatus::OK;
	}

	void UnmapFile(MappedFile& file)
	{
		if (file.m_Data != nullptr)
		{
			munmap(const_cast<void*>(file.m_Data), static_cast<size_t>(file.m_SizeBytes));
		}

		file = MappedFile{};
	}

#else
	u64 GetReservationGranularity()
	{
		return GetPageSize();
	}

	PlatformStatus MapFileReadOnly(const char*, MappedFile& file)
	{
		file = MappedFile{};

		return PlatformStatus::NOT_SUPPORTED;
	}

	void UnmapFile(MappedFile& file)
	{
		file = MappedFile{};
	}
#endif
} // namespace platform
