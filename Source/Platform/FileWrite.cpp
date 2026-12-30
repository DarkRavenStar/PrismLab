// Source/Platform/FileWrite.cpp
// Atomic file replacement (see FileWrite.h). Windows uses the wide API with UTF-8 paths; everything else uses stdio and rename.

#include "Platform/FileWrite.h"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <filesystem> // IWYU pragma: keep, used outside Windows
#include <string>
#include <string_view>
#include <system_error> // IWYU pragma: keep, used outside Windows
#include <vector>

#include "Core/Log.h"
#include "Platform/ContentURI.h"
#include "Platform/FilePath.h" // IWYU pragma: keep, used outside Windows
#include "Platform/FileRead.h"
#include "Platform/ProcessNumber.h"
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
#include <sys/syscall.h>
#include <unistd.h>
#endif

namespace
{
	enum class SwapOp : u8
	{
		NOT_SWAPPED,
		SWAPPED_WITH_BACKUP,
		SWAPPED_WITHOUT_BACKUP, // the replaced file kept the temporary name
	};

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

	// Windows allows 260 characters for a path and file systems 255 for a name: a longer temporary path than this is not tried.
	constexpr size_t LONGEST_TEMPORARY_PATH = 240;

	// `<target>.<process id>-<sequence><suffix>`: no other save, in this or another process, writes to the same name. Where
	// that would be too long, `<folder>/~<process id>-<sequence><suffix>`.
	std::string MakeTemporaryPath(const std::string& target, u32 sequence)
	{
		const std::string ending = std::to_string(platform::CurrentProcessNumber()) + '-' + std::to_string(sequence) +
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

	// Opens `path` so that no other program can open it for writing until the handle is closed; it can still be read and
	// renamed over. A program that has it open for writing is waited for briefly, then INVALID_HANDLE_VALUE.
	HANDLE OpenHoldingOffWriters(const std::wstring& path)
	{
		constexpr DWORD SHARE_ALL_BUT_WRITE = FILE_SHARE_READ | FILE_SHARE_DELETE;
		constexpr u64 LONGEST_WAIT_MILLISECONDS = 100; // a save runs on the thread that draws
		constexpr DWORD RETRY_MILLISECONDS = 2;
		const u64 start = GetTickCount64();
		bool isTimeLeft = true;

		while (isTimeLeft)
		{
			const HANDLE file = CreateFileW
			(
				path.c_str(),
				GENERIC_READ,
				SHARE_ALL_BUT_WRITE,
				nullptr,
				OPEN_EXISTING,
				FILE_ATTRIBUTE_NORMAL,
				nullptr
			);

			const bool isOpen = file != INVALID_HANDLE_VALUE;
			const bool isHeldByWriter = !isOpen && GetLastError() == ERROR_SHARING_VIOLATION;

			if (!isHeldByWriter)
			{
				return file;
			}

			Sleep(RETRY_MILLISECONDS); // it may take much longer than asked: the time is read, not counted
			isTimeLeft = GetTickCount64() - start < LONGEST_WAIT_MILLISECONDS;
		}

		return INVALID_HANDLE_VALUE;
	}

	bool ReadHeldFile(HANDLE file, std::vector<u8>& bytes)
	{
		LARGE_INTEGER size = {};

		const bool hasSize = GetFileSizeEx(file, &size) != 0;
		const bool isReadableAtOnce = hasSize && size.QuadPart <= MAXDWORD;

		if (!isReadableAtOnce)
		{
			return false;
		}

		bytes.resize(static_cast<size_t>(size.QuadPart));
		DWORD readBytes = 0;

		if (bytes.empty())
		{
			return true;
		}

		const DWORD count = static_cast<DWORD>(bytes.size());

		const bool isRead = ReadFile(file, bytes.data(), count, &readBytes, nullptr) != 0;

		return isRead && readBytes == count;
	}

	// Renames `from` over `target` in one step, also while `target` is open: its path names a file at every moment. False
	// where the file system cannot (some network shares, FAT) or the target is read-only; both files are then as they were.
	bool RenameOverOpenFile(const std::wstring& from, const std::wstring& target)
	{
		// FileRenameInfoEx and its flags REPLACE_IF_EXISTS and POSIX_SEMANTICS, which not every SDK header names
		constexpr FILE_INFO_BY_HANDLE_CLASS RENAME_INFORMATION = static_cast<FILE_INFO_BY_HANDLE_CLASS>(22);
		constexpr DWORD RENAME_FLAGS = 0x1 | 0x2;
		const DWORD capacity = GetFullPathNameW(target.c_str(), 0, nullptr, nullptr);

		if (capacity == 0)
		{
			return false;
		}

		std::wstring fullTarget(capacity, L'\0');
		const DWORD length = GetFullPathNameW(target.c_str(), capacity, fullTarget.data(), nullptr);

		if (length == 0 || length >= capacity)
		{
			return false;
		}

		constexpr DWORD SHARE_ALL = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;
		const HANDLE file = CreateFileW
		(
			from.c_str(),
			DELETE | GENERIC_WRITE | SYNCHRONIZE,
			SHARE_ALL,
			nullptr,
			OPEN_EXISTING,
			FILE_ATTRIBUTE_NORMAL,
			nullptr
		);

		if (file == INVALID_HANDLE_VALUE)
		{
			return false;
		}

		const size_t nameBytes = length * sizeof(wchar_t);
		std::vector<u8> storage(sizeof(FILE_RENAME_INFO) + nameBytes);
		FILE_RENAME_INFO* const information = reinterpret_cast<FILE_RENAME_INFO*>(storage.data());
		std::memcpy(storage.data(), &RENAME_FLAGS, sizeof RENAME_FLAGS); // the first field
		information->FileNameLength = static_cast<DWORD>(nameBytes);
		std::memcpy(information->FileName, fullTarget.data(), nameBytes);

		const bool isRenamed =
			SetFileInformationByHandle(file, RENAME_INFORMATION, information, static_cast<DWORD>(storage.size())) != 0;

		if (isRenamed)
		{
			FlushFileBuffers(file); // the rename reaches the disk with it
		}

		CloseHandle(file);

		return isRenamed;
	}

	// Puts the temporary file in the place of `target` and keeps what `target` held at `backupPath`. No other program can
	// write the file between the copy and the rename. NOT_SWAPPED: the system did not, and both files are as they were.
	SwapOp SwapKeepingReplaced(const std::string& temporaryPath, const std::string& target, const char* backupPath)
	{
		std::wstring wideTemporary;
		std::wstring wideTarget;

		const bool isConverted = platform::detail::ConvertUTF8ToWidePath(temporaryPath.c_str(), wideTemporary) &&
			platform::detail::ConvertUTF8ToWidePath(target.c_str(), wideTarget);

		if (!isConverted)
		{
			return SwapOp::NOT_SWAPPED;
		}

		const HANDLE held = OpenHoldingOffWriters(wideTarget);

		if (held == INVALID_HANDLE_VALUE)
		{
			return SwapOp::NOT_SWAPPED;
		}

		std::vector<u8> replaced;
		bool isSwapped = false;

		const bool isKept = ReadHeldFile(held, replaced) &&
			platform::WriteFileAtomically(backupPath, replaced, platform::FailedReplaceOp::REMOVE_TEMPORARY) ==
				platform::PlatformStatus::OK;

		if (isKept)
		{
			isSwapped = RenameOverOpenFile(wideTemporary, wideTarget);
		}

		CloseHandle(held);

		return isSwapped ? SwapOp::SWAPPED_WITH_BACKUP : SwapOp::NOT_SWAPPED;
	}

	// The one permission here is "read only", which would keep a later save from replacing the backup.
	void RestrictBackup(const std::string&, const char*) {}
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

#if defined(SYS_renameat2)
	constexpr u32 EXCHANGE_NAMES = 1u << 1; // RENAME_EXCHANGE of <linux/fs.h>

	// Swaps what two names stand for, in one step. False where the kernel or the file system cannot.
	bool ExchangeFiles(const std::string& first, const std::string& second)
	{
		return syscall(SYS_renameat2, AT_FDCWD, first.c_str(), AT_FDCWD, second.c_str(), EXCHANGE_NAMES) == 0;
	}
#endif

	// Puts the temporary file in the place of `target` and gives the replaced file the name `backupPath`. NOT_SWAPPED: the
	// system did not, and both files have the names they had.
	SwapOp SwapKeepingReplaced(const std::string& temporaryPath, const std::string& target, const char* backupPath)
	{
#if defined(SYS_renameat2)
		struct stat information;

		// an exchange would swap a folder too, and nothing may take a folder's place
		const bool isRegularFile = lstat(target.c_str(), &information) == 0 && S_ISREG(information.st_mode);

		if (!isRegularFile)
		{
			return SwapOp::NOT_SWAPPED;
		}

		const bool isExchanged = ExchangeFiles(temporaryPath, target);

		if (!isExchanged)
		{
			return SwapOp::NOT_SWAPPED;
		}

		// the temporary name stands for the replaced file now
		if (std::rename(temporaryPath.c_str(), backupPath) == 0)
		{
			FlushParentFolder(target);
			FlushParentFolder(backupPath);

			return SwapOp::SWAPPED_WITH_BACKUP;
		}

		// a backup on another volume, or one that cannot be written
		if (ExchangeFiles(temporaryPath, target))
		{
			return SwapOp::NOT_SWAPPED;
		}

		FlushParentFolder(target);

		return SwapOp::SWAPPED_WITHOUT_BACKUP;
#else
		MARK_UNUSED(temporaryPath);
		MARK_UNUSED(target);
		MARK_UNUSED(backupPath);

		return SwapOp::NOT_SWAPPED;
#endif
	}

	// A copied backup is no more open to others than the file. Some file systems have no permissions.
	void RestrictBackup(const std::string& target, const char* backupPath)
	{
		std::error_code error;
		const std::filesystem::perms permissions = std::filesystem::status(platform::MakeFilePath(target), error).permissions();

		if (!error)
		{
			std::filesystem::permissions(platform::MakeFilePath(backupPath), permissions, error);
		}
	}
#endif

	// The file a save of `path` replaces: the end of its links. A status other than OK refuses the save.
	platform::PlatformStatus FindReplacedFile(const char* path, std::string& target)
	{
#if PLATFORM_IS_WINDOWS
		// Renaming over a link would replace the link and leave the file it names with its old content.
		target = FindSaveTarget(path);
#else
		target = FollowLinks(path);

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

		return platform::PlatformStatus::OK;
	}

	// Writes `bytes` to a new temporary file beside `target` and flushes it to the disk; `temporary` receives its path.
	platform::PlatformStatus WriteTemporary(const std::string& target, std::span<const u8> bytes, std::string& temporary)
	{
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

		return platform::PlatformStatus::OK;
	}

	// Copies what stands at `path` to `backupPath`. OK with `hasBackup` false: there is nothing to keep.
	platform::PlatformStatus CopyToBackup(const char* path, const char* backupPath, bool& hasBackup)
	{
		hasBackup = false;
		std::vector<u8> previous;
		const platform::PlatformStatus read = platform::ReadWholeFile(path, previous);

		if (read == platform::PlatformStatus::NOT_FOUND)
		{
			return platform::PlatformStatus::OK;
		}

		if (read != platform::PlatformStatus::OK)
		{
			return read;
		}

		const platform::PlatformStatus written =
			platform::WriteFileAtomically(backupPath, previous, platform::FailedReplaceOp::REMOVE_TEMPORARY);

		hasBackup = written == platform::PlatformStatus::OK;

		if (hasBackup)
		{
			RestrictBackup(path, backupPath);
		}

		return written;
	}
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

		std::string target;
		const platform::PlatformStatus found = FindReplacedFile(path, target);

		if (found != platform::PlatformStatus::OK)
		{
			return found;
		}

		std::string temporary;
		const platform::PlatformStatus written = WriteTemporary(target, bytes, temporary);

		if (written != platform::PlatformStatus::OK)
		{
			return written;
		}

		const platform::PlatformStatus replaced = ReplaceTarget(temporary, target);

		if (replaced != platform::PlatformStatus::OK && failedReplace == FailedReplaceOp::REMOVE_TEMPORARY)
		{
			RemoveFile(temporary);
		}

		return replaced;
	}

	BackupWriteResult WriteFileAtomicallyWithBackup(const char* path, std::span<const u8> bytes, const char* backupPath)
	{
		const bool hasPaths = path != nullptr && path[0] != '\0' && backupPath != nullptr && backupPath[0] != '\0';

		if (!hasPaths)
		{
			return { .m_Status = PlatformStatus::INVALID_ARGUMENT };
		}

		BackupWriteResult result;

		// no file to swap: the content is copied, then written
		const bool isContentURI = IsContentURI(path);
		const bool isStream = !isContentURI && IsStream(path);

		if (isContentURI || isStream)
		{
			result.m_Status = CopyToBackup(path, backupPath, result.m_HasBackup);
			result.m_IsBackupRefused = result.m_Status != PlatformStatus::OK;

			if (!result.m_IsBackupRefused)
			{
				result.m_Status = WriteFileAtomically(path, bytes);
			}

			return result;
		}

		std::string target;
		result.m_Status = FindReplacedFile(path, target);

		if (result.m_Status != PlatformStatus::OK)
		{
			return result;
		}

		std::string temporary;
		result.m_Status = WriteTemporary(target, bytes, temporary);

		if (result.m_Status != PlatformStatus::OK)
		{
			return result;
		}

		const SwapOp swap = SwapKeepingReplaced(temporary, target, backupPath);

		if (swap != SwapOp::NOT_SWAPPED)
		{
			result.m_HasBackup = swap == SwapOp::SWAPPED_WITH_BACKUP;

			return result;
		}

		result.m_Status = CopyToBackup(target.c_str(), backupPath, result.m_HasBackup);

		if (result.m_Status != PlatformStatus::OK)
		{
			result.m_IsBackupRefused = true;
			RemoveFile(temporary);

			return result;
		}

		result.m_Status = ReplaceTarget(temporary, target);

		return result;
	}

	platform::PlatformStatus WriteFileAtomically(const char* path, std::string_view text)
	{
		return WriteFileAtomically(path, std::span<const u8>(reinterpret_cast<const u8*>(text.data()), text.size()));
	}
} // namespace platform
