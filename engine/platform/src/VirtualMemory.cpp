// engine/platform/src/VirtualMemory.cpp
// Reserve / commit / decommit and read-only file mapping: Windows (VirtualAlloc, CreateFileMapping) and the
// Linux kernel family (mmap, mprotect, madvise).
#include <platform/VirtualMemory.h>

#if PLATFORM_IS_WINDOWS
#include <windows.h>
#elif PLATFORM_HAS_LINUX_KERNEL
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#endif

namespace
{
    // True when [offset, offset + size) lies inside the region and both are page multiples.
    [[maybe_unused]] bool IsValidRange(const platform::VirtualRegion& region, u64 offsetBytes, u64 sizeBytes, u64 pageSize)
    {
        if (region.m_Base == nullptr || sizeBytes == 0)
        {
            return false;
        }
        if (!platform::IsAligned(offsetBytes, pageSize) || !platform::IsAligned(sizeBytes, pageSize))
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
        case ERROR_PATH_NOT_FOUND:
            return platform::PlatformStatus::NOT_FOUND;
        case ERROR_ACCESS_DENIED:
            return platform::PlatformStatus::PERMISSION_DENIED;
        case ERROR_NOT_ENOUGH_MEMORY:
        case ERROR_OUTOFMEMORY:
            return platform::PlatformStatus::OUT_OF_MEMORY;
        default:
            return platform::PlatformStatus::IO_ERROR;
        }
    }
#elif PLATFORM_HAS_LINUX_KERNEL
    platform::PlatformStatus GetStatusFromErrno()
    {
        switch (errno)
        {
        case ENOENT:
            return platform::PlatformStatus::NOT_FOUND;
        case EACCES:
        case EPERM:
            return platform::PlatformStatus::PERMISSION_DENIED;
        case ENOMEM:
            return platform::PlatformStatus::OUT_OF_MEMORY;
        case EINVAL:
            return platform::PlatformStatus::INVALID_ARGUMENT;
        default:
            return platform::PlatformStatus::IO_ERROR;
        }
    }
#endif
}  // namespace

namespace platform
{
#if PLATFORM_IS_WINDOWS
    u64 GetPageSize()
    {
        SYSTEM_INFO info = {};
        GetSystemInfo(&info);
        return info.dwPageSize;
    }

    u64 GetReservationGranularity()
    {
        SYSTEM_INFO info = {};
        GetSystemInfo(&info);
        return info.dwAllocationGranularity;
    }

    PlatformStatus ReserveAddressSpace(u64 sizeBytes, VirtualRegion& region)
    {
        region = VirtualRegion{};
        if (sizeBytes == 0)
        {
            return PlatformStatus::INVALID_ARGUMENT;
        }
        const u64 rounded = AlignUp(sizeBytes, GetReservationGranularity());
        void* base = VirtualAlloc(nullptr, static_cast<SIZE_T>(rounded), MEM_RESERVE, PAGE_NOACCESS);
        if (base == nullptr)
        {
            return GetStatusFromLastError();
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
        void* address = static_cast<unsigned char*>(region.m_Base) + offsetBytes;
        return VirtualAlloc(address, static_cast<SIZE_T>(sizeBytes), MEM_COMMIT, PAGE_READWRITE) != nullptr
                   ? PlatformStatus::OK
                   : GetStatusFromLastError();
    }

    PlatformStatus DecommitPages(const VirtualRegion& region, u64 offsetBytes, u64 sizeBytes)
    {
        if (!IsValidRange(region, offsetBytes, sizeBytes, GetPageSize()))
        {
            return PlatformStatus::INVALID_ARGUMENT;
        }
        void* address = static_cast<unsigned char*>(region.m_Base) + offsetBytes;
        return VirtualFree(address, static_cast<SIZE_T>(sizeBytes), MEM_DECOMMIT) ? PlatformStatus::OK : GetStatusFromLastError();
    }

    PlatformStatus ReleaseAddressSpace(VirtualRegion& region)
    {
        if (region.m_Base == nullptr)
        {
            return PlatformStatus::INVALID_ARGUMENT;
        }
        const bool didRelease = VirtualFree(region.m_Base, 0, MEM_RELEASE) != 0;  // size must be 0 with MEM_RELEASE
        const PlatformStatus status = didRelease ? PlatformStatus::OK : GetStatusFromLastError();
        region = VirtualRegion{};
        return status;
    }

    PlatformStatus MapFileReadOnly(const char* path, MappedFile& file)
    {
        file = MappedFile{};
        wchar_t widePath[WIDE_PATH_CAPACITY];
        if (path == nullptr ||
            MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1, widePath, static_cast<int>(WIDE_PATH_CAPACITY)) <= 0)
        {
            return PlatformStatus::INVALID_ARGUMENT;
        }
        HANDLE fileHandle = CreateFileW(
            widePath, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr
        );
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
            CloseHandle(fileHandle);  // an empty file cannot be mapped: give an empty view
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
    u64 GetPageSize()
    {
        return static_cast<u64>(sysconf(_SC_PAGESIZE));
    }

    u64 GetReservationGranularity()
    {
        return GetPageSize();
    }

    PlatformStatus ReserveAddressSpace(u64 sizeBytes, VirtualRegion& region)
    {
        region = VirtualRegion{};
        if (sizeBytes == 0)
        {
            return PlatformStatus::INVALID_ARGUMENT;
        }
        const u64 rounded = AlignUp(sizeBytes, GetReservationGranularity());
        // PROT_NONE + MAP_NORESERVE: address space only, no commit charge, touching it faults.
        void* base = mmap(nullptr, static_cast<size_t>(rounded), PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
        if (base == MAP_FAILED)
        {
            return GetStatusFromErrno();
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
        void* address = static_cast<unsigned char*>(region.m_Base) + offsetBytes;
        return mprotect(address, static_cast<size_t>(sizeBytes), PROT_READ | PROT_WRITE) == 0 ? PlatformStatus::OK
                                                                                                : GetStatusFromErrno();
    }

    PlatformStatus DecommitPages(const VirtualRegion& region, u64 offsetBytes, u64 sizeBytes)
    {
        if (!IsValidRange(region, offsetBytes, sizeBytes, GetPageSize()))
        {
            return PlatformStatus::INVALID_ARGUMENT;
        }
        void* address = static_cast<unsigned char*>(region.m_Base) + offsetBytes;
        // DONTNEED frees the pages (they read back as zero on the next commit); PROT_NONE makes stray access fault.
        if (madvise(address, static_cast<size_t>(sizeBytes), MADV_DONTNEED) != 0)
        {
            return GetStatusFromErrno();
        }
        return mprotect(address, static_cast<size_t>(sizeBytes), PROT_NONE) == 0 ? PlatformStatus::OK : GetStatusFromErrno();
    }

    PlatformStatus ReleaseAddressSpace(VirtualRegion& region)
    {
        if (region.m_Base == nullptr)
        {
            return PlatformStatus::INVALID_ARGUMENT;
        }
        const PlatformStatus status =
            munmap(region.m_Base, static_cast<size_t>(region.m_SizeBytes)) == 0 ? PlatformStatus::OK : GetStatusFromErrno();
        region = VirtualRegion{};
        return status;
    }

    PlatformStatus MapFileReadOnly(const char* path, MappedFile& file)
    {
        file = MappedFile{};
        if (path == nullptr)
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
            return PlatformStatus::INVALID_ARGUMENT;  // a directory or a device
        }
        if (info.st_size == 0)
        {
            close(descriptor);
            return PlatformStatus::OK;  // empty view
        }
        void* view = mmap(nullptr, static_cast<size_t>(info.st_size), PROT_READ, MAP_PRIVATE, descriptor, 0);
        const PlatformStatus status = view != MAP_FAILED ? PlatformStatus::OK : GetStatusFromErrno();
        close(descriptor);  // the mapping stays valid after the descriptor is closed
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
    u64 GetPageSize()
    {
        return 4096;
    }

    u64 GetReservationGranularity()
    {
        return GetPageSize();
    }

    PlatformStatus ReserveAddressSpace(u64, VirtualRegion& region)
    {
        region = VirtualRegion{};
        return PlatformStatus::NOT_SUPPORTED;
    }

    PlatformStatus CommitPages(const VirtualRegion&, u64, u64)
    {
        return PlatformStatus::NOT_SUPPORTED;
    }

    PlatformStatus DecommitPages(const VirtualRegion&, u64, u64)
    {
        return PlatformStatus::NOT_SUPPORTED;
    }

    PlatformStatus ReleaseAddressSpace(VirtualRegion&)
    {
        return PlatformStatus::NOT_SUPPORTED;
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
}  // namespace platform
