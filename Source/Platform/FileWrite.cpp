// Source/Platform/FileWrite.cpp
// Atomic file replacement (see FileWrite.h). Windows uses the wide API with UTF-8 paths; everything else uses stdio and rename.

#include "Platform/FileWrite.h"

#include <atomic>
#include <cerrno>
#include <cstdio>
#include <string>

#include "Platform/ContentURI.h"
#include "Platform/WidePath.h"

#if PLATFORM_IS_WINDOWS
#include <windows.h>
#include <fcntl.h>
#include <io.h>
#include <sys/stat.h>
#else
#include <cstdlib>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace
{

	// Numbers the saves of this process, so that two threads saving one path never share a temporary file.
	std::atomic<u32> s_TemporarySequence = 0;

	u32 GetProcessNumber()
	{
#if PLATFORM_IS_WINDOWS
		return static_cast<u32>(GetCurrentProcessId());
#else
		return static_cast<u32>(getpid());
#endif
	}

	// `<target>.<process id>-<sequence><suffix>`: no other save, in this or another process, writes to the same name.
	std::string MakeTemporaryPath(const std::string& target, u32 sequence)
	{
		return target + '.' + std::to_string(GetProcessNumber()) + '-' + std::to_string(sequence) +
			platform::ATOMIC_WRITE_TEMPORARY_SUFFIX;
	}

	constexpr u32 TEMPORARY_NAME_ATTEMPTS = 64;

	// Maps the errno of a failed open to the module's status values.
	platform::PlatformStatus StatusFromOpenError(int error)
	{
		switch (error)
		{
			case EINVAL: return platform::PlatformStatus::INVALID_ARGUMENT;
			case ENOENT:
			case ENOTDIR: return platform::PlatformStatus::NOT_FOUND;
			case EACCES:
			case EPERM:
			case EROFS:
			case EISDIR: return platform::PlatformStatus::PERMISSION_DENIED;
			default: return platform::PlatformStatus::IO_ERROR;
		}
	}

#if PLATFORM_IS_WINDOWS
	std::FILE* OpenForWrite(const std::string& path, bool& alreadyExists)
	{
		alreadyExists = false;
		std::wstring widePath;

		if (!platform::detail::ConvertUTF8ToWidePath(path.c_str(), widePath))
		{
			errno = EINVAL;

			return nullptr;
		}

		const int descriptor = _wopen(widePath.c_str(), _O_CREAT | _O_EXCL | _O_WRONLY | _O_BINARY, _S_IREAD | _S_IWRITE);

		if (descriptor < 0)
		{
			alreadyExists = errno == EEXIST;

			return nullptr;
		}

		std::FILE* file = _wfdopen(descriptor, L"wb");

		if (file == nullptr)
		{
			_close(descriptor);
		}

		return file;
	}

	bool FlushToDisk(std::FILE* file)
	{
		const bool isFlushed = std::fflush(file) == 0;

		if (!isFlushed)
		{
			return false;
		}

		const bool isCommitted = _commit(_fileno(file)) == 0;

		return isCommitted;
	}

	void RemoveFile(const std::string& path)
	{
		std::wstring widePath;

		if (platform::detail::ConvertUTF8ToWidePath(path.c_str(), widePath))
		{
			DeleteFileW(widePath.c_str());
		}
	}

	platform::PlatformStatus ReplaceTarget(const std::string& temporaryPath, const std::string& path)
	{
		std::wstring wideTemporary;
		std::wstring widePath;

		const bool isTemporaryConverted = platform::detail::ConvertUTF8ToWidePath(temporaryPath.c_str(), wideTemporary);

		if (!isTemporaryConverted)
		{
			return platform::PlatformStatus::INVALID_ARGUMENT;
		}

		const bool isPathConverted = platform::detail::ConvertUTF8ToWidePath(path.c_str(), widePath);

		if (!isPathConverted)
		{
			return platform::PlatformStatus::INVALID_ARGUMENT;
		}

		if (MoveFileExW(wideTemporary.c_str(), widePath.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0)
		{
			return platform::PlatformStatus::OK;
		}

		const DWORD error = GetLastError();

		return error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND
			? platform::PlatformStatus::NOT_FOUND
																			  : platform::PlatformStatus::PERMISSION_DENIED;
	}
#else
	constexpr mode_t PERMISSION_BITS = 07777; // read, write, execute, set-id and sticky bits

	std::FILE* OpenForWrite(const std::string& path, bool& alreadyExists)
	{
		const int descriptor = open(path.c_str(), O_CREAT | O_EXCL | O_WRONLY, 0666);
		alreadyExists = descriptor < 0 && errno == EEXIST;

		if (descriptor < 0)
		{
			return nullptr;
		}

		std::FILE* file = fdopen(descriptor, "wb");

		if (file == nullptr)
		{
			close(descriptor);
		}

		return file;
	}

	// The new file replaces the target, so it takes the target's permissions before any content is written to it. A
	// refused change is ignored: some file systems have no permissions, and the save matters more than keeping them.
	void CopyPermissions(const std::string& targetPath, std::FILE* file)
	{
		struct stat information;

		const bool hasInformation = stat(targetPath.c_str(), &information) == 0;
		bool isRegularFile = false;

		if (hasInformation)
		{
			isRegularFile = S_ISREG(information.st_mode);
		}

		if (isRegularFile)
		{
			fchmod(fileno(file), information.st_mode & PERMISSION_BITS);
		}
	}

	bool FlushToDisk(std::FILE* file)
	{
		const bool isFlushed = std::fflush(file) == 0;

		if (!isFlushed)
		{
			return false;
		}

		const bool isSynced = fsync(fileno(file)) == 0;

		return isSynced;
	}

	void RemoveFile(const std::string& path)
	{
		std::remove(path.c_str());
	}

	// A rename changes the folder, which has to reach the disk too: otherwise a power cut can bring the old file back
	// after OK was returned. The new content is in place by now, so a folder that cannot be opened or flushed (some file
	// systems refuse) does not turn the save into an error.
	void FlushParentFolder(const std::string& path)
	{
		const std::size_t lastSlash = path.find_last_of('/');
		const std::string folder = lastSlash == std::string::npos ? std::string(".") : path.substr(0, lastSlash + 1);

		const int folderDescriptor = open(folder.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);

		if (folderDescriptor >= 0)
		{
			fsync(folderDescriptor);
			close(folderDescriptor);
		}
	}

	platform::PlatformStatus ReplaceTarget(const std::string& temporaryPath, const std::string& path)
	{
		if (std::rename(temporaryPath.c_str(), path.c_str()) == 0)
		{
			FlushParentFolder(path);

			return platform::PlatformStatus::OK;
		}

		return StatusFromOpenError(errno);
	}
#endif
} // namespace

namespace platform
{
	platform::PlatformStatus WriteFileAtomically(const char* path, std::span<const u8> bytes, FailedReplaceOp failedReplace)
	{
		if (path == nullptr || path[0] == '\0')
		{
			return platform::PlatformStatus::INVALID_ARGUMENT;
		}

		if (IsContentURI(path))
		{
			const ContentURIHandler handler = GetContentURIHandler();

			if (handler.m_Write == nullptr)
			{
				return platform::PlatformStatus::NOT_SUPPORTED;
			}

			// An Android SAF content:// URI can neither take a sibling .tmp file nor be renamed over: the handler writes
			// it directly (truncating, ContentResolver mode "wt"). Not atomic, so `failedReplace` has no meaning here.
			return handler.m_Write(path, bytes, handler.m_UserData);
		}

		const std::string target = path;
		std::string temporary;
		std::FILE* file = nullptr;

		for (u32 attempt = 0; attempt < TEMPORARY_NAME_ATTEMPTS; ++attempt)
		{
			const u32 sequence = s_TemporarySequence.fetch_add(1, std::memory_order_relaxed);
			temporary = MakeTemporaryPath(target, sequence);
			bool alreadyExists = false;
			file = OpenForWrite(temporary, alreadyExists);

			if (file != nullptr || !alreadyExists)
			{
				break;
			}
		}

		if (file == nullptr)
		{
			return StatusFromOpenError(errno);
		}
#if !PLATFORM_IS_WINDOWS
		CopyPermissions(target, file);
#endif
		const bool isEmpty = bytes.empty();
		const size_t writtenBytes = isEmpty ? 0 : std::fwrite(bytes.data(), 1, bytes.size(), file);
		const bool isWritten = writtenBytes == bytes.size();

		const bool isFlushed = isWritten ? FlushToDisk(file) : false;
		const bool isClosed = std::fclose(file) == 0;

		if (!isWritten || !isFlushed || !isClosed)
		{
			RemoveFile(temporary);

			return platform::PlatformStatus::IO_ERROR;
		}

		const platform::PlatformStatus replaced = ReplaceTarget(temporary, target);

		if (replaced != platform::PlatformStatus::OK && failedReplace == FailedReplaceOp::REMOVE_TEMPORARY)
		{
			RemoveFile(temporary);
		}

		return replaced;
	}

	platform::PlatformStatus WriteFileAtomically(const char* path, std::string_view text)
	{
		return WriteFileAtomically(path, std::span<const u8>(reinterpret_cast<const u8*>(text.data()), text.size()));
	}
} // namespace platform
