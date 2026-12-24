// Source/Platform/FileWrite.cpp
// Atomic file replacement (see FileWrite.h). Windows uses the wide API with UTF-8 paths; everything else uses stdio and rename.

#include "Platform/FileWrite.h"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdio>
#include <string>
#include <string_view>
#include <vector>

#include "Core/Log.h"
#include "Platform/ContentURI.h"
#include "Platform/FileRead.h"
#include "Platform/WidePath.h"

#if PLATFORM_IS_WINDOWS
#include <windows.h>
#include <fcntl.h>
#include <io.h>
#include <sys/stat.h>
#else
#include <csignal>
#include <cstdlib>
#include <ctime>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace
{
	// True when the document holds all of the new content or all of the previous one after a failed write.
	bool LeavesNewOrPreviousContent(const char* uri, std::span<const u8> bytes, const std::vector<u8>& previous)
	{
		std::vector<u8> left;

		if (platform::ReadWholeFile(uri, left) != platform::PlatformStatus::OK)
		{
			return false;
		}

		const bool isWritten = std::equal(left.begin(), left.end(), bytes.begin(), bytes.end());

		return isWritten || left == previous;
	}

	// An Android SAF content:// URI can neither take a sibling .tmp file nor be renamed over: the handler writes it
	// directly (truncating, ContentResolver mode "wt"). Such a write can fail and leave the document empty or half
	// written, so its content is read first and written back after a failure that left neither that nor the new content.
	platform::PlatformStatus WriteContentKeepingPrevious(const char* uri, std::span<const u8> bytes)
	{
		const platform::ContentURIHandler handler = platform::GetContentURIHandler();

		if (handler.m_Write == nullptr)
		{
			return platform::PlatformStatus::NOT_SUPPORTED;
		}

		std::vector<u8> previous;
		bool hasPrevious = false;

		if (handler.m_Read != nullptr)
		{
			hasPrevious = platform::ReadWholeFile(uri, previous) == platform::PlatformStatus::OK;
		}

		const platform::PlatformStatus status = handler.m_Write(uri, bytes, handler.m_UserData);

		if (status != platform::PlatformStatus::OK && hasPrevious)
		{
			// A write can report a failure although all of it arrived (a flush a pipe does not take), or fail before it
			// opened the document: then there is nothing to put back.
			if (LeavesNewOrPreviousContent(uri, bytes, previous))
			{
				return status;
			}

			const platform::PlatformStatus restored = handler.m_Write(uri, previous, handler.m_UserData);

			if (restored != platform::PlatformStatus::OK)
			{
				CORE_LOG_ERROR("cannot put the previous content of %s back; it may be incomplete", uri);
			}
		}

		return status;
	}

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

	// Windows allows 260 characters for a path and file systems 255 for a name: a longer temporary path than this is not tried.
	constexpr size_t LONGEST_TEMPORARY_PATH = 240;

	// `<target>.<process id>-<sequence><suffix>`: no other save, in this or another process, writes to the same name. Where
	// that would be too long, `<folder>/~<process id>-<sequence><suffix>`.
	std::string MakeTemporaryPath(const std::string& target, u32 sequence)
	{
		const std::string ending =
			std::to_string(GetProcessNumber()) + '-' + std::to_string(sequence) +
			platform::ATOMIC_WRITE_TEMPORARY_SUFFIX;
		std::string temporary = target + '.' + ending;

		if (temporary.size() > LONGEST_TEMPORARY_PATH)
		{
			// a backslash is part of a name elsewhere; "C:name" keeps its drive
			const size_t separator = target.find_last_of(PLATFORM_IS_WINDOWS ? "/\\:" : "/");
			const size_t folderLength = separator == std::string::npos ? 0 : separator + 1;
			temporary = target.substr(0, folderLength) + '~' + ending;
		}

		return temporary;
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

	// The path of the file a symbolic link names, or `path` itself when it is no link or the file is gone. Only a link is
	// followed: the placeholder files of cloud folders carry a reparse point too and must stay as they are.
	std::string FindSaveTarget(const std::string& path)
	{
		std::wstring widePath;

		if (!platform::detail::ConvertUTF8ToWidePath(path.c_str(), widePath))
		{
			return path;
		}

		WIN32_FIND_DATAW entry = {};
		const HANDLE search = FindFirstFileW(widePath.c_str(), &entry);

		if (search == INVALID_HANDLE_VALUE)
		{
			return path;
		}

		FindClose(search);
		const bool hasReparsePoint = (entry.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0;

		if (!hasReparsePoint || entry.dwReserved0 != IO_REPARSE_TAG_SYMLINK)
		{
			return path;
		}

		constexpr DWORD SHARE_ALL = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;
		const HANDLE file = CreateFileW(widePath.c_str(), 0, SHARE_ALL, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);

		if (file == INVALID_HANDLE_VALUE)
		{
			return path;
		}

		std::wstring wideTarget;
		const DWORD capacity = GetFinalPathNameByHandleW(file, nullptr, 0, FILE_NAME_NORMALIZED);
		wideTarget.resize(capacity);
		const DWORD length = GetFinalPathNameByHandleW(file, wideTarget.data(), capacity, FILE_NAME_NORMALIZED);
		CloseHandle(file);

		if (length == 0 || length >= capacity)
		{
			return path;
		}

		wideTarget.resize(length);
		std::string target;
		const bool isConverted = platform::detail::ConvertWidePathToUTF8(wideTarget, target);

		return isConverted ? target : path;
	}

	// A device such as NUL or a named pipe (//./pipe/name): it takes the bytes itself, and no file may take its place.
	bool IsStream(const std::string& path)
	{
		// the full paths of these names, in every folder; the prefix alone also names whole disks and plain files
		constexpr const wchar_t* NULL_DEVICE = L"\\\\.\\NUL";
		constexpr const wchar_t* CONSOLE_DEVICE = L"\\\\.\\CON";
		constexpr std::wstring_view PIPE_PREFIX = L"\\\\.\\pipe\\";
		constexpr DWORD DEVICE_PATH_CAPACITY = MAX_PATH; // a longer full path is a file's
		std::wstring widePath;

		if (!platform::detail::ConvertUTF8ToWidePath(path.c_str(), widePath))
		{
			return false;
		}

		wchar_t fullPath[DEVICE_PATH_CAPACITY] = {};
		const DWORD length = GetFullPathNameW(widePath.c_str(), DEVICE_PATH_CAPACITY, fullPath, nullptr);

		if (length == 0 || length >= DEVICE_PATH_CAPACITY)
		{
			return false;
		}

		const bool isNullDevice = _wcsicmp(fullPath, NULL_DEVICE) == 0;
		const bool isConsole = _wcsicmp(fullPath, CONSOLE_DEVICE) == 0;
		const bool isPipe = _wcsnicmp(fullPath, PIPE_PREFIX.data(), PIPE_PREFIX.size()) == 0;

		return isNullDevice || isConsole || isPipe;
	}

	platform::PlatformStatus WriteToStream(const std::string& path, std::span<const u8> bytes)
	{
		std::wstring widePath;

		if (!platform::detail::ConvertUTF8ToWidePath(path.c_str(), widePath))
		{
			return platform::PlatformStatus::INVALID_ARGUMENT;
		}

		std::FILE* const file = _wfopen(widePath.c_str(), L"wb");

		if (file == nullptr)
		{
			return StatusFromOpenError(errno);
		}

		const size_t writtenBytes = bytes.empty() ? 0 : std::fwrite(bytes.data(), 1, bytes.size(), file);
		const bool isClosed = std::fclose(file) == 0; // writes what is still buffered
		const bool isComplete = writtenBytes == bytes.size();

		return isClosed && isComplete ? platform::PlatformStatus::OK : platform::PlatformStatus::IO_ERROR;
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

	constexpr u32 MAXIMUM_LINK_HOPS = 40; // as deep as Linux itself follows
	constexpr size_t LINK_TARGET_CAPACITY = 4096;

	// The file a save writes: the end of a chain of symbolic links, else `path` itself. Renaming over the link would
	// replace it with a file and leave the file it points at with the old content.
	std::string FollowLinks(const std::string& path)
	{
		std::string target = path;

		for (u32 hop = 0; hop < MAXIMUM_LINK_HOPS; ++hop)
		{
			char link[LINK_TARGET_CAPACITY];
			const ssize_t length = readlink(target.c_str(), link, sizeof link);

			// not a link (or one too long to follow)
			if (length <= 0 || static_cast<size_t>(length) == sizeof link)
			{
				break;
			}

			const std::string next(link, static_cast<size_t>(length));
			const std::size_t lastSlash = target.find_last_of('/');
			const bool isRelative = next[0] != '/' && lastSlash != std::string::npos;
			target = isRelative ? target.substr(0, lastSlash + 1) + next : next;
		}

		return target;
	}

	// After FollowLinks only a chain it did not reach the end of (too deep, or a loop) still leaves a link.
	bool IsLink(const std::string& path)
	{
		struct stat information;

		const bool hasInformation = lstat(path.c_str(), &information) == 0;

		if (!hasInformation)
		{
			return false;
		}

		return S_ISLNK(information.st_mode);
	}

	// The rename only needs a writable folder: a file its owner made read-only is refused here, as Windows does. Every
	// other failure (no file yet, a loop or a file among the folders) is left to the open of the temporary file to report.
	bool IsWriteRefused(const std::string& targetPath)
	{
		const bool isAllowed = access(targetPath.c_str(), W_OK) == 0;

		if (isAllowed)
		{
			return false;
		}

		const bool isRefusal = errno == EACCES || errno == EROFS || errno == EPERM;

		return isRefusal;
	}

	// A pipe, a device such as /dev/null or a socket: it takes the bytes itself, and nothing may take its place.
	bool IsStream(const std::string& path)
	{
		struct stat information;

		const bool hasInformation = stat(path.c_str(), &information) == 0;

		if (!hasInformation)
		{
			return false;
		}

		const bool isRegularFile = S_ISREG(information.st_mode);
		const bool isFolder = S_ISDIR(information.st_mode);

		return !isRegularFile && !isFolder;
	}

	platform::PlatformStatus WriteOpenedStream(const std::string& path, std::span<const u8> bytes)
	{
		const int descriptor = open(path.c_str(), O_WRONLY | O_CLOEXEC);

		if (descriptor < 0)
		{
			return StatusFromOpenError(errno);
		}

		size_t writtenBytes = 0;

		while (writtenBytes < bytes.size())
		{
			const ssize_t count = write(descriptor, bytes.data() + writtenBytes, bytes.size() - writtenBytes);

			if (count < 0 && errno == EINTR)
			{
				continue;
			}

			if (count <= 0)
			{
				break;
			}

			writtenBytes += static_cast<size_t>(count);
		}

		const bool isClosed = close(descriptor) == 0;

		const bool isComplete = writtenBytes == bytes.size();

		return isClosed && isComplete ? platform::PlatformStatus::OK : platform::PlatformStatus::IO_ERROR;
	}

	// A reader that leaves raises SIGPIPE, which ends the process: the signal is held back on this thread for the write and
	// then taken away, so the write reports the broken pipe.
	platform::PlatformStatus WriteToStream(const std::string& path, std::span<const u8> bytes)
	{
		sigset_t pipeSignal;
		sigset_t previousMask;
		sigemptyset(&pipeSignal);
		sigaddset(&pipeSignal, SIGPIPE);
		pthread_sigmask(SIG_BLOCK, &pipeSignal, &previousMask);
		const platform::PlatformStatus status = WriteOpenedStream(path, bytes);
		const timespec noWait = {};
		sigtimedwait(&pipeSignal, nullptr, &noWait);
		pthread_sigmask(SIG_SETMASK, &previousMask, nullptr);

		return status;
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
			return WriteContentKeepingPrevious(path, bytes);
		}

		// Asked of the path itself: on Linux the link /dev/fd/N of a pipe reads "pipe:[1234]", which names no file.
		if (IsStream(path))
		{
			return WriteToStream(path, bytes);
		}

#if PLATFORM_IS_WINDOWS
		// Renaming over a link would replace the link and leave the file it names with its old content.
		const std::string target = FindSaveTarget(path);
#else
		const std::string target = FollowLinks(path);

		// the rename would put a file where the link is
		if (IsLink(target))
		{
			return platform::PlatformStatus::IO_ERROR;
		}

		if (IsWriteRefused(target))
		{
			return platform::PlatformStatus::PERMISSION_DENIED;
		}
#endif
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
