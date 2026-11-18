// engine/platform/FileWrite.cpp
// Atomic file replacement (see FileWrite.h). Windows uses the wide API with UTF-8 paths; everything else uses stdio and rename.
#include <platform/FileWrite.h>

#include <cerrno>
#include <cstdio>
#include <string>

#if PLATFORM_IS_WINDOWS
#include <io.h>
#include <windows.h>
#else
#include <cstdlib>
#include <unistd.h>
#endif

namespace
{
    using platform::PlatformStatus;

    // Maps the errno of a failed open to the module's status values.
    PlatformStatus StatusFromOpenError(int error)
    {
        switch (error)
        {
            case ENOENT:
            case ENOTDIR:
                return PlatformStatus::NOT_FOUND;
            case EACCES:
            case EPERM:
            case EROFS:
            case EISDIR:
                return PlatformStatus::PERMISSION_DENIED;
            default:
                return PlatformStatus::IO_ERROR;
        }
    }

#if PLATFORM_IS_WINDOWS
    // Converts UTF-8 to UTF-16; false when the path is not valid UTF-8.
    bool ToWidePath(const std::string& path, std::wstring& widePath)
    {
        const int length = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path.c_str(), -1, nullptr, 0);
        if (length <= 0)
        {
            return false;
        }
        widePath.assign(static_cast<size_t>(length), L'\0');
        MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path.c_str(), -1, widePath.data(), length);
        widePath.resize(static_cast<size_t>(length) - 1);  // drop the terminator the conversion wrote
        return true;
    }

    std::FILE* OpenForWrite(const std::string& path)
    {
        std::wstring widePath;
        return ToWidePath(path, widePath) ? _wfopen(widePath.c_str(), L"wb") : nullptr;
    }

    bool FlushToDisk(std::FILE* file)
    {
        return std::fflush(file) == 0 && _commit(_fileno(file)) == 0;
    }

    void RemoveFile(const std::string& path)
    {
        std::wstring widePath;
        if (ToWidePath(path, widePath))
        {
            DeleteFileW(widePath.c_str());
        }
    }

    PlatformStatus ReplaceTarget(const std::string& temporaryPath, const std::string& path)
    {
        std::wstring wideTemporary;
        std::wstring widePath;
        if (!ToWidePath(temporaryPath, wideTemporary) || !ToWidePath(path, widePath))
        {
            return PlatformStatus::INVALID_ARGUMENT;
        }
        if (MoveFileExW(wideTemporary.c_str(), widePath.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0)
        {
            return PlatformStatus::OK;
        }
        const DWORD error = GetLastError();
        return error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND ? PlatformStatus::NOT_FOUND
                                                                              : PlatformStatus::PERMISSION_DENIED;
    }
#else
    std::FILE* OpenForWrite(const std::string& path)
    {
        return std::fopen(path.c_str(), "wb");
    }

    bool FlushToDisk(std::FILE* file)
    {
        return std::fflush(file) == 0 && fsync(fileno(file)) == 0;
    }

    void RemoveFile(const std::string& path)
    {
        std::remove(path.c_str());
    }

    PlatformStatus ReplaceTarget(const std::string& temporaryPath, const std::string& path)
    {
        if (std::rename(temporaryPath.c_str(), path.c_str()) == 0)
        {
            return PlatformStatus::OK;
        }
        return StatusFromOpenError(errno);
    }
#endif
}  // namespace

namespace platform
{
    PlatformStatus WriteFileAtomically(const char* path, std::span<const u8> bytes)
    {
        if (path == nullptr || path[0] == '\0')
        {
            return PlatformStatus::INVALID_ARGUMENT;
        }
        const std::string target = path;
        const std::string temporary = target + ATOMIC_WRITE_TEMPORARY_SUFFIX;
        std::FILE* file = OpenForWrite(temporary);
        if (file == nullptr)
        {
            return StatusFromOpenError(errno);
        }
        const bool isWritten = bytes.empty() || std::fwrite(bytes.data(), 1, bytes.size(), file) == bytes.size();
        const bool isFlushed = isWritten && FlushToDisk(file);
        const bool isClosed = std::fclose(file) == 0;
        if (!isWritten || !isFlushed || !isClosed)
        {
            RemoveFile(temporary);
            return PlatformStatus::IO_ERROR;
        }
        return ReplaceTarget(temporary, target);  // on failure the temporary file stays: it holds the only copy of the new content
    }
}  // namespace platform
