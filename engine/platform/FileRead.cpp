// engine/platform/FileRead.cpp
// Whole-file reading (see FileRead.h). Windows opens through the wide API with UTF-8 paths; everything else uses stdio.
#include "platform/FileRead.h"

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <exception>

#include "platform/WidePath.h"

#if !PLATFORM_IS_WINDOWS
#include <sys/stat.h>
#endif

namespace
{
    using platform::PlatformStatus;

    // Size of the chunk used when the stream cannot report its size (a pipe).
    constexpr size_t UNSEEKABLE_CHUNK_BYTES = 1 << 14;

    PlatformStatus StatusFromOpenError(int error)
    {
        switch (error)
        {
            case ENOENT:
            case ENOTDIR:
                return PlatformStatus::NOT_FOUND;
            case EACCES:
            case EPERM:
            case EISDIR:
                return PlatformStatus::PERMISSION_DENIED;
            default:
                return PlatformStatus::IO_ERROR;
        }
    }

    // Opens for binary reading; null with errno set (EINVAL for a path that is not valid UTF-8) on failure.
    std::FILE* OpenForRead(const char* path)
    {
#if PLATFORM_IS_WINDOWS
        std::wstring widePath;
        if (!platform::detail::ConvertUtf8ToWidePath(path, widePath))
        {
            errno = EINVAL;
            return nullptr;
        }
        return _wfopen(widePath.c_str(), L"rb");
#else
        return std::fopen(path, "rb");
#endif
    }

    // Size in bytes; false when the stream cannot seek, in which case the caller reads in chunks.
    bool GetFileSize(std::FILE* file, u64& size)
    {
#if PLATFORM_IS_WINDOWS
        if (_fseeki64(file, 0, SEEK_END) != 0)
        {
            return false;
        }
        const long long end = _ftelli64(file);
        if (end < 0 || _fseeki64(file, 0, SEEK_SET) != 0)
        {
            return false;
        }
#else
        if (fseeko(file, 0, SEEK_END) != 0)
        {
            return false;
        }
        const off_t end = ftello(file);
        if (end < 0 || fseeko(file, 0, SEEK_SET) != 0)
        {
            return false;
        }
#endif
        size = static_cast<u64>(end);
        return true;
    }

    // `Resize(destination, count)` makes the destination hold `count` bytes (false when it cannot); `Data(destination)` is
    // its storage. One body for the three destination types, so the read loop exists once.
    template <typename Destination, typename ResizeFunction, typename DataFunction>
    PlatformStatus ReadInto(const char* path, Destination& destination, ResizeFunction Resize, DataFunction Data)
    {
        Resize(destination, 0);
        if (path == nullptr || path[0] == '\0')
        {
            return PlatformStatus::INVALID_ARGUMENT;
        }
        errno = 0;
        std::FILE* file = OpenForRead(path);
        if (file == nullptr)
        {
            return errno == EINVAL ? PlatformStatus::INVALID_ARGUMENT : StatusFromOpenError(errno);
        }
#if !PLATFORM_IS_WINDOWS
        // POSIX fopen succeeds on a folder and then reports an absurd size; a folder is not a file that can be read.
        struct stat fileInfo;
        if (fstat(fileno(file), &fileInfo) == 0 && S_ISDIR(fileInfo.st_mode))
        {
            std::fclose(file);
            return PlatformStatus::PERMISSION_DENIED;
        }
#endif
        PlatformStatus status = PlatformStatus::OK;
        u64 size = 0;
        if (GetFileSize(file, size))
        {
            if (size > 0 && !Resize(destination, size))
            {
                status = PlatformStatus::OUT_OF_MEMORY;
            }
            else if (size > 0 && std::fread(Data(destination), 1, static_cast<size_t>(size), file) != size)
            {
                status = PlatformStatus::IO_ERROR;  // a short read is not a whole file
            }
        }
        else
        {
            // fread returns 0 at the end of the file and on an error alike, so ferror decides which it was.
            u8 chunk[UNSEEKABLE_CHUNK_BYTES];
            u64 total = 0;
            size_t count = 0;
            while ((count = std::fread(chunk, 1, sizeof chunk, file)) > 0)
            {
                if (!Resize(destination, total + count))
                {
                    status = PlatformStatus::OUT_OF_MEMORY;
                    break;
                }
                std::memcpy(Data(destination) + total, chunk, count);
                total += count;
            }
            if (status == PlatformStatus::OK && std::ferror(file) != 0)
            {
                status = PlatformStatus::IO_ERROR;
            }
        }
        std::fclose(file);
        if (status != PlatformStatus::OK)
        {
            Resize(destination, 0);
        }
        return status;
    }
}  // namespace

namespace platform
{
    PlatformStatus ReadWholeFile(const char* path, core::Array<u8>& bytes)
    {
        return ReadInto(
            path,
            bytes,
            [](core::Array<u8>& array, u64 count) { return core::SetCount(array, count); },
            [](core::Array<u8>& array) { return array.m_Items; }
        );
    }

    PlatformStatus ReadWholeFile(const char* path, std::vector<u8>& bytes)
    {
        return ReadInto(
            path,
            bytes,
            [](std::vector<u8>& vector, u64 count)
            {
                // The STL containers report a failed allocation by throwing; ReadInto holds an open FILE and reports
                // OUT_OF_MEMORY as a status, so the exception stops here instead of leaking the file.
                try
                {
                    vector.resize(static_cast<size_t>(count));
                }
                catch (const std::exception&)  // bad_alloc, length_error
                {
                    return false;
                }
                return true;
            },
            [](std::vector<u8>& vector) { return vector.data(); }
        );
    }

    PlatformStatus ReadWholeFile(const char* path, std::string& text)
    {
        return ReadInto(
            path,
            text,
            [](std::string& string, u64 count)
            {
                // The STL containers report a failed allocation by throwing; ReadInto holds an open FILE and reports
                // OUT_OF_MEMORY as a status, so the exception stops here instead of leaking the file.
                try
                {
                    string.resize(static_cast<size_t>(count));
                }
                catch (const std::exception&)  // bad_alloc, length_error
                {
                    return false;
                }
                return true;
            },
            [](std::string& string) { return reinterpret_cast<u8*>(string.data()); }
        );
    }
}  // namespace platform
