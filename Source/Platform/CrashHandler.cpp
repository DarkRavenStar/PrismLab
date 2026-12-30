// Source/Platform/CrashHandler.cpp
// Crash files without a hosted service. Everything needed at crash time is prepared at install time: the code that runs
// during a crash allocates nothing and, on POSIX, calls only functions POSIX lists as async-signal-safe (signal-safety(7))
// plus plain system calls that touch no C library state (process_vm_readv, pread of /proc/self/mem, sigaltstack, syscall).
// See CrashHandler.h for the output of each platform.

#include "Platform/CrashHandler.h"

#include <atomic>
#include <cstring> // IWYU pragma: keep, used outside Windows
#include <new>

#include "Platform/WidePath.h"

#if PLATFORM_IS_WINDOWS
#include <windows.h>
#include <dbghelp.h>
#include <signal.h>
#include <stdlib.h>
#if defined(_MSC_VER)
#include <crtdbg.h>
#endif
#elif PLATFORM_HAS_LINUX_KERNEL
#include <cerrno>
#include <cstdint>

#include <elf.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <time.h>
#include <ucontext.h>
#include <unistd.h>
#endif

namespace platform
{
	struct CrashHandlerState;
} // namespace platform

namespace
{
	// The only global state of this module: crash callbacks take no user data. Atomic so a signal handler can read it.
	std::atomic<platform::CrashHandlerState*> g_ActiveState{ nullptr };

	constexpr u32 DECIMAL_DIGITS_U64 = 20;
	constexpr u32 PATH_PREFIX_CAPACITY = 1024;

#if PLATFORM_IS_WINDOWS
	using MiniDumpWriteDumpFunction = BOOL(WINAPI*)(
		HANDLE,
		DWORD,
		HANDLE,
		MINIDUMP_TYPE,
		PMINIDUMP_EXCEPTION_INFORMATION,
		PMINIDUMP_USER_STREAM_INFORMATION,
		PMINIDUMP_CALLBACK_INFORMATION
	);

	// raised from the SIGABRT and C runtime error callbacks
	constexpr DWORD ABORT_EXCEPTION_CODE = 0xE0000A01;
	constexpr DWORD DUMP_THREAD_STACK_BYTES = 256 * 1024;
	constexpr DWORD DUMP_TIMEOUT_MILLISECONDS = 60 * 1000;
	constexpr DWORD SECOND_CRASH_WAIT_MILLISECONDS = 60 * 1000;
	constexpr ULONG STACK_GUARANTEE_BYTES = 64 * 1024;
	constexpr u32 WIDE_PATH_CAPACITY = PATH_PREFIX_CAPACITY + 64;
	constexpr u64 FILETIME_TICKS_PER_SECOND = 10000000;
	constexpr u64 FILETIME_TICKS_TO_UNIX_EPOCH = 116444736000000000;
	constexpr MINIDUMP_TYPE MINIMAL_DUMP_TYPE = static_cast<MINIDUMP_TYPE>
	(
		MiniDumpWithThreadInfo | MiniDumpWithUnloadedModules | MiniDumpWithIndirectlyReferencedMemory
	);
	constexpr MINIDUMP_TYPE FULL_DUMP_TYPE = static_cast<MINIDUMP_TYPE>
	(
		MiniDumpWithFullMemory | MiniDumpWithHandleData | MiniDumpWithThreadInfo | MiniDumpWithUnloadedModules
	);
#elif PLATFORM_HAS_LINUX_KERNEL
	constexpr int FATAL_SIGNALS[] = { SIGSEGV, SIGBUS, SIGFPE, SIGILL, SIGABRT, SIGTRAP };
	constexpr u32 FATAL_SIGNAL_COUNT = sizeof(FATAL_SIGNALS) / sizeof(FATAL_SIGNALS[0]);
	// larger than MINSIGSTKSZ with big vector state saved on it
	constexpr u32 ALTERNATE_STACK_BYTES = 64 * 1024;
	constexpr u32 MAX_MODULES = 512;
	constexpr u32 MODULE_PATH_CAPACITY = 256;
	constexpr u32 BUILD_ID_CAPACITY = 32;  // SHA-1 ids are 20 bytes
	constexpr u32 REPORT_BUFFER_BYTES = 4096;
	constexpr u32 REPORT_FLUSH_MARGIN = 512;  // room kept for one more line
	constexpr u32 MAPS_CHUNK_BYTES = 8192;
	constexpr u32 MAPS_LINE_CAPACITY = 1024;
	constexpr u32 MAX_FRAMES = 128;
	constexpr u32 MAX_STACK_WORDS_SCANNED = 2048;
	constexpr u32 MAX_STACK_CANDIDATES = 96;
	constexpr u64 STACK_WORD_ALIGNMENT_MASK = sizeof(u64) - 1;
	// the bias only needs the first segment's page start
	constexpr u64 PAGE_OFFSET_MASK_MINIMUM = 4096 - 1;
	constexpr u32 SECOND_CRASH_WAIT_SECONDS = 5;
	constexpr const char* REPORT_MAGIC = "PRISMLAB_CRASH_REPORT 1\n";

	// Register positions in mcontext gregs on x86-64; fixed by the kernel ABI, spelled here because the REG_* names
	// depend on feature macros that differ between C libraries.
#if defined(__x86_64__)
	constexpr u32 X86_64_GREG_RBP = 10;
	constexpr u32 X86_64_GREG_RSP = 15;
	constexpr u32 X86_64_GREG_RIP = 16;
#elif defined(__aarch64__)
	constexpr u32 ARM64_FRAME_POINTER_REGISTER = 29;
	constexpr u32 ARM64_LINK_REGISTER = 30;
#endif

	struct ModuleRow
	{
		u64 m_Base = 0;
		u64 m_End = 0;
		u64 m_LoadBias = 0;
		u32 m_BuildIdBytes = 0;
		u8 m_BuildId[BUILD_ID_CAPACITY] = {};
		char m_Path[MODULE_PATH_CAPACITY] = {};
	};

	struct RegisterSet
	{
		u64 m_ProgramCounter = 0;
		u64 m_StackPointer = 0;
		u64 m_FramePointer = 0;
		u64 m_LinkRegister = 0;
	};
#endif
} // namespace

namespace platform
{
	struct CrashHandlerState
	{
		core::Allocator m_Allocator;

#if PLATFORM_IS_WINDOWS
		WCHAR m_PathPrefix[WIDE_PATH_CAPACITY] = {};
		u32 m_PathPrefixLength = 0;
		HMODULE m_DbgHelp = nullptr;
		MiniDumpWriteDumpFunction m_WriteDump = nullptr;
		MINIDUMP_TYPE m_DumpType = MINIMAL_DUMP_TYPE;
		LPTOP_LEVEL_EXCEPTION_FILTER m_PreviousFilter = nullptr;
		UINT m_PreviousErrorMode = 0;
		EXCEPTION_POINTERS* m_Exception = nullptr;
		DWORD m_CrashingThreadId = 0;
		LONG m_IsHandling = 0;
		void (*m_PreviousAbortSignal)(int) = SIG_DFL;
#if defined(_MSC_VER)
		_invalid_parameter_handler m_PreviousInvalidParameter = nullptr;
		_purecall_handler m_PreviousPureCall = nullptr;
		u32 m_PreviousAbortBehavior = 0;
#endif
#elif PLATFORM_HAS_LINUX_KERNEL
		char m_PathPrefix[PATH_PREFIX_CAPACITY] = {};
		u32 m_PathPrefixLength = 0;
		struct sigaction m_PreviousActions[FATAL_SIGNAL_COUNT] = {};
		// m_PreviousActions[0 .. count) are saved; the rest are zero, which would mean SIG_DFL
		u32 m_InstalledSignalCount = 0;
		u8* m_AlternateStacks = nullptr;
		std::atomic<u32>* m_SlotInUse = nullptr;
		u32 m_MaxThreads = 0;
		std::atomic<u32> m_IsHandling{ 0 };

		// Crash-time scratch, kept here so that a crash needs no allocation and little stack.
		int m_ReportFile = -1;
		u32 m_ReportBytesUsed = 0;
		u32 m_ModuleCount = 0;
		char m_ReportBuffer[REPORT_BUFFER_BYTES] = {};
		char m_MapsChunk[MAPS_CHUNK_BYTES] = {};
		char m_MapsLine[MAPS_LINE_CAPACITY] = {};
		ModuleRow m_Modules[MAX_MODULES] = {};
		u64 m_Frames[MAX_FRAMES] = {};
#endif
	};
} // namespace platform

namespace
{

#if PLATFORM_IS_WINDOWS
	u32 AppendWideText(WCHAR* buffer, u32 position, const WCHAR* text)
	{
		while (*text != L'\0' && position + 1 < WIDE_PATH_CAPACITY)
		{
			buffer[position++] = *text++;
		}

		buffer[position] = L'\0';

		return position;
	}

	u32 AppendWideDecimal(WCHAR* buffer, u32 position, u64 value)
	{
		WCHAR digits[DECIMAL_DIGITS_U64 + 1];
		u32 index = DECIMAL_DIGITS_U64;
		digits[index] = L'\0';

		do
		{
			digits[--index] = static_cast<WCHAR>(L'0' + value % 10);
			value /= 10;
		} while (value != 0);

		return AppendWideText(buffer, position, digits + index);
	}

	void WriteDumpFile(platform::CrashHandlerState& state)
	{
		FILETIME now = {};
		GetSystemTimeAsFileTime(&now);
		const u64 ticks = (static_cast<u64>(now.dwHighDateTime) << 32) | now.dwLowDateTime;
		const u64 unixSeconds = (ticks - FILETIME_TICKS_TO_UNIX_EPOCH) / FILETIME_TICKS_PER_SECOND;

		WCHAR path[WIDE_PATH_CAPACITY];
		u32 position = AppendWideText(path, 0, state.m_PathPrefix);
		position = AppendWideText(path, position, L"-");
		position = AppendWideDecimal(path, position, unixSeconds);
		position = AppendWideText(path, position, L"-");
		position = AppendWideDecimal(path, position, GetCurrentProcessId());
		AppendWideText(path, position, L".dmp");

		HANDLE file = CreateFileW(path, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);

		if (file == INVALID_HANDLE_VALUE)
		{
			return;
		}

		MINIDUMP_EXCEPTION_INFORMATION exception = {};
		exception.ThreadId = state.m_CrashingThreadId;
		exception.ExceptionPointers = state.m_Exception;
		exception.ClientPointers = FALSE;

		// A failed MiniDumpWriteDump leaves a file without its contents, so it starts again, the last time with the least data.
		for (const MINIDUMP_TYPE dumpType : { state.m_DumpType, state.m_DumpType, MiniDumpNormal })
		{
			SetFilePointer(file, 0, nullptr, FILE_BEGIN);
			SetEndOfFile(file);

			const BOOL isWritten =
				state.m_WriteDump(GetCurrentProcess(), GetCurrentProcessId(), file, dumpType, &exception, nullptr, nullptr);

			if (isWritten)
			{
				break;
			}
		}

		CloseHandle(file);
	}

	DWORD WINAPI DumpThreadMain(void* parameter)
	{
		WriteDumpFile(*static_cast<platform::CrashHandlerState*>(parameter));

		return 0;
	}

	// Writes from a helper thread: the crashing thread may have no stack left, and the documentation of
	// MiniDumpWriteDump warns against calling it on the thread being described. The helper exists only during the crash.
	LONG WINAPI OnUnhandledException(EXCEPTION_POINTERS* exception)
	{
		platform::CrashHandlerState* state = g_ActiveState.load(std::memory_order_acquire);

		if (state == nullptr)
		{
			return EXCEPTION_CONTINUE_SEARCH;
		}

		if (InterlockedExchange(&state->m_IsHandling, 1) != 0)
		{
			// another thread is writing; the process ends with its dump
			Sleep(SECOND_CRASH_WAIT_MILLISECONDS);

			return EXCEPTION_EXECUTE_HANDLER;
		}

		state->m_Exception = exception;
		state->m_CrashingThreadId = GetCurrentThreadId();
		HANDLE thread =
			CreateThread(nullptr, DUMP_THREAD_STACK_BYTES, &DumpThreadMain, state, STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr);

		if (thread != nullptr)
		{
			WaitForSingleObject(thread, DUMP_TIMEOUT_MILLISECONDS);
			CloseHandle(thread);
		}
		else
		{
			WriteDumpFile(*state);
		}

		// ends the process quietly, with the exception code as its exit code
		return EXCEPTION_EXECUTE_HANDLER;
	}

	[[noreturn]] void RaiseAbortException()
	{
		RaiseException(ABORT_EXCEPTION_CODE, EXCEPTION_NONCONTINUABLE, 0, nullptr);
		// not reached: the exception filter ends the process
		TerminateProcess(GetCurrentProcess(), ABORT_EXCEPTION_CODE);

		for (;;)
		{
		}
	}

	void OnAbortSignal(int)
	{
		RaiseAbortException();
	}

#if defined(_MSC_VER)
	void OnInvalidParameter(const wchar_t*, const wchar_t*, const wchar_t*, u32, uintptr_t)
	{
		RaiseAbortException();
	}

	void OnPureCall()
	{
		RaiseAbortException();
	}
#endif

	platform::PlatformStatus InstallNative(const platform::CrashHandlerDesc& desc, platform::CrashHandlerState& state)
	{
		WCHAR directory[PATH_PREFIX_CAPACITY];
		WCHAR prefix[PATH_PREFIX_CAPACITY];

		const bool isDirectoryConverted =
			platform::detail::ConvertUTF8ToWidePath(desc.m_OutputDirectory, directory, PATH_PREFIX_CAPACITY);

		if (!isDirectoryConverted)
		{
			return platform::PlatformStatus::INVALID_ARGUMENT;
		}

		const bool isPrefixConverted = platform::detail::ConvertUTF8ToWidePath(desc.m_FilePrefix, prefix, PATH_PREFIX_CAPACITY);

		if (!isPrefixConverted)
		{
			return platform::PlatformStatus::INVALID_ARGUMENT;
		}

		const DWORD attributes = GetFileAttributesW(directory);

		if (attributes == INVALID_FILE_ATTRIBUTES || (attributes & FILE_ATTRIBUTE_DIRECTORY) == 0)
		{
			return platform::PlatformStatus::NOT_FOUND;
		}

		u32 position = AppendWideText(state.m_PathPrefix, 0, directory);
		position = AppendWideText(state.m_PathPrefix, position, L"\\");
		state.m_PathPrefixLength = AppendWideText(state.m_PathPrefix, position, prefix);

		// Loaded now, not during the crash, and only from the system folder.
		state.m_DbgHelp = LoadLibraryExW(L"dbghelp.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);

		if (state.m_DbgHelp == nullptr)
		{
			return platform::PlatformStatus::NOT_SUPPORTED;
		}

		void* writeDump = reinterpret_cast<void*>(GetProcAddress(state.m_DbgHelp, "MiniDumpWriteDump"));

		if (writeDump == nullptr)
		{
			return platform::PlatformStatus::NOT_SUPPORTED;
		}

		state.m_WriteDump = reinterpret_cast<MiniDumpWriteDumpFunction>(writeDump);
		state.m_DumpType = desc.m_WithFullMemory ? FULL_DUMP_TYPE : MINIMAL_DUMP_TYPE;

		// No Windows Error Reporting or C runtime dialog: the process may run with nobody watching.
		state.m_PreviousErrorMode = SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX | SEM_NOOPENFILEERRORBOX);
#if defined(_MSC_VER)
		_set_error_mode(_OUT_TO_STDERR);
		state.m_PreviousAbortBehavior = _set_abort_behavior(0, _WRITE_ABORT_MSG | _CALL_REPORTFAULT);

		_CrtSetReportMode(_CRT_ASSERT, _CRTDBG_MODE_DEBUG);
		_CrtSetReportMode(_CRT_ERROR, _CRTDBG_MODE_DEBUG);
		state.m_PreviousInvalidParameter = _set_invalid_parameter_handler(&OnInvalidParameter);
		state.m_PreviousPureCall = _set_purecall_handler(&OnPureCall);
#endif
		state.m_PreviousAbortSignal = signal(SIGABRT, &OnAbortSignal);
		state.m_PreviousFilter = SetUnhandledExceptionFilter(&OnUnhandledException);

		return platform::PlatformStatus::OK;
	}

	void UninstallNative(platform::CrashHandlerState& state)
	{
		if (state.m_WriteDump != nullptr)
		{
			SetUnhandledExceptionFilter(state.m_PreviousFilter);
			signal(SIGABRT, state.m_PreviousAbortSignal);
			SetErrorMode(state.m_PreviousErrorMode);
#if defined(_MSC_VER)
			_set_invalid_parameter_handler(state.m_PreviousInvalidParameter);
			_set_purecall_handler(state.m_PreviousPureCall);
			_set_abort_behavior(state.m_PreviousAbortBehavior, _WRITE_ABORT_MSG | _CALL_REPORTFAULT);
#endif
		}

		if (state.m_DbgHelp != nullptr)
		{
			FreeLibrary(state.m_DbgHelp);
		}
	}

	platform::PlatformStatus RegisterThreadNative(platform::CrashHandlerState&)
	{
		ULONG guarantee = STACK_GUARANTEE_BYTES;

		return SetThreadStackGuarantee(&guarantee) ? platform::PlatformStatus::OK : platform::PlatformStatus::IO_ERROR;
	}

	void UnregisterThreadNative(platform::CrashHandlerState&) {}
#elif PLATFORM_HAS_LINUX_KERNEL
	// The second way to read memory that may be unmapped: /proc/self/mem answers an unmapped address with an error instead
	// of a fault. Used when process_vm_readv is not available, so a report keeps its module and frame rows.
	bool ReadMemoryThroughProcFile(u64 address, void* target, u64 bytes)
	{
		const int memoryFile = open("/proc/self/mem", O_RDONLY | O_CLOEXEC);

		if (memoryFile < 0)
		{
			return false;
		}

		// pread64 and off64_t: a plain off_t is 32 bits on 32-bit Android, which turns an address above 2 GiB negative.
		// An address above the largest signed offset cannot be a /proc/self/mem position at all.
		constexpr u64 LARGEST_FILE_OFFSET = static_cast<u64>(INT64_MAX);

		if (address > LARGEST_FILE_OFFSET)
		{
			close(memoryFile);

			return false;
		}

		const ssize_t readBytes = pread64(memoryFile, target, static_cast<size_t>(bytes), static_cast<off64_t>(address));
		close(memoryFile);

		return readBytes == static_cast<ssize_t>(bytes);
	}

	// Reads memory that may be unmapped without faulting: the kernel checks the address and reports EFAULT.
	// A sandbox that answers with an error code (a container's default profile) can refuse process_vm_readv with EPERM or
	// ENOSYS; then the same read goes through /proc/self/mem, and when that fails too the read is reported as failed and the
	// caller skips the row. A filter that kills the process with SIGSYS instead of answering with a code is not covered:
	// the fallback never runs there. Whether an Android app's filter does that is not known, so this limit applies there.
	bool ReadMemorySafely(u64 address, void* target, u64 bytes)
	{
		iovec local;
		iovec remote;
		local.iov_base = target;
		local.iov_len = static_cast<size_t>(bytes);
		remote.iov_base = reinterpret_cast<void*>(static_cast<uintptr_t>(address));
		remote.iov_len = static_cast<size_t>(bytes);

		const ssize_t readBytes = process_vm_readv(getpid(), &local, 1, &remote, 1, 0);

		if (readBytes == static_cast<ssize_t>(bytes))
		{
			return true;
		}

		// EFAULT and a short count mean the memory is not readable: a second try would only repeat the answer.
		const bool isRefused = readBytes < 0 && (errno == EPERM || errno == ENOSYS || errno == EACCES);

		if (!isRefused)
		{
			return false;
		}

		return ReadMemoryThroughProcFile(address, target, bytes);
	}

	void FlushReport(platform::CrashHandlerState& state)
	{
		u32 written = 0;

		while (written < state.m_ReportBytesUsed)
		{
			const ssize_t result = write(state.m_ReportFile, state.m_ReportBuffer + written, state.m_ReportBytesUsed - written);
			const bool isInterrupted = result < 0 && errno == EINTR;

			if (isInterrupted)
			{
				continue;
			}

			if (result <= 0)
			{
				break;
			}

			written += static_cast<u32>(result);
		}

		state.m_ReportBytesUsed = 0;
	}

	void ReportText(platform::CrashHandlerState& state, const char* text)
	{
		while (*text != '\0')
		{
			if (state.m_ReportBytesUsed == REPORT_BUFFER_BYTES)
			{
				FlushReport(state);
			}

			state.m_ReportBuffer[state.m_ReportBytesUsed++] = *text++;
		}
	}

	void ReportHex(platform::CrashHandlerState& state, u64 value)
	{
		char text[19] = "0x0000000000000000";
		static const char HEX_DIGITS[] = "0123456789abcdef";

		for (u32 i = 0; i < 16; ++i)
		{
			text[17 - i] = HEX_DIGITS[(value >> (i * 4)) & 0xF];
		}

		ReportText(state, text);
	}

	void ReportDecimal(platform::CrashHandlerState& state, u64 value)
	{
		char digits[DECIMAL_DIGITS_U64 + 1];
		u32 index = DECIMAL_DIGITS_U64;
		digits[index] = '\0';

		do
		{
			digits[--index] = static_cast<char>('0' + value % 10);
			value /= 10;
		} while (value != 0);

		ReportText(state, digits + index);
	}

	void ReportHexLine(platform::CrashHandlerState& state, const char* key, u64 value)
	{
		ReportText(state, key);
		ReportText(state, " ");
		ReportHex(state, value);
		ReportText(state, "\n");
	}

	void ReportDecimalLine(platform::CrashHandlerState& state, const char* key, u64 value)
	{
		ReportText(state, key);
		ReportText(state, " ");
		ReportDecimal(state, value);
		ReportText(state, "\n");
	}

	// Signal codes can be negative (SI_TKILL is -6), so the sign is written before the magnitude.
	void ReportSignedDecimalLine(platform::CrashHandlerState& state, const char* key, i64 value)
	{
		ReportText(state, key);
		ReportText(state, " ");

		if (value < 0)
		{
			ReportText(state, "-");
		}

		// Negating in unsigned arithmetic stays defined for every value.
		ReportDecimal(state, value < 0 ? 0 - static_cast<u64>(value) : static_cast<u64>(value));
		ReportText(state, "\n");
	}

	const char* GetSignalName(int signalNumber)
	{
		switch (signalNumber)
		{
			case SIGSEGV: return "SIGSEGV";
			case SIGBUS: return "SIGBUS";
			case SIGFPE: return "SIGFPE";
			case SIGILL: return "SIGILL";
			case SIGABRT: return "SIGABRT";
			case SIGTRAP: return "SIGTRAP";
			default: return "UNKNOWN";
		}
	}

	u64 ParseHexText(const char*& cursor)
	{
		u64 value = 0;

		while (true)
		{
			const char c = *cursor;
			u32 digit = 0;

			if (c >= '0' && c <= '9')
			{
				digit = static_cast<u32>(c - '0');
			}
			else if (c >= 'a' && c <= 'f')
			{
				digit = static_cast<u32>(c - 'a' + 10);
			}
			else
			{
				return value;
			}

			value = (value << 4) | digit;
			++cursor;
		}
	}

	// True when the note is a GNU build id note (type, name size and the name "GNU"); the name is read from `nameAddress`.
	bool IsGNUBuildIDNote(const Elf64_Nhdr& note, u64 nameAddress)
	{
		char name[4] = {};

		if (note.n_type != NT_GNU_BUILD_ID || note.n_namesz != sizeof(name))
		{
			return false;
		}

		const bool isNameRead = ReadMemorySafely(nameAddress, name, sizeof(name));

		if (!isNameRead)
		{
			return false;
		}

		return std::memcmp(name, "GNU", sizeof(name)) == 0;
	}

	// Copies the build id bytes of `note` (stored at `descriptionAddress`) into the module; false when they do not fit or
	// cannot be read.
	bool ReadBuildIDBytes(ModuleRow& module, const Elf64_Nhdr& note, u64 descriptionAddress)
	{
		if (note.n_descsz == 0 || note.n_descsz > BUILD_ID_CAPACITY)
		{
			return false;
		}

		const bool isRead = ReadMemorySafely(descriptionAddress, module.m_BuildId, note.n_descsz);

		if (!isRead)
		{
			return false;
		}

		module.m_BuildIdBytes = note.n_descsz;

		return true;
	}

	// Walks the notes in [noteAddress, noteEnd) and fills in the module's build id; true when one was found.
	bool ReadBuildIDFromNotes(ModuleRow& module, u64 noteAddress, u64 noteEnd)
	{
		while (noteAddress + sizeof(Elf64_Nhdr) <= noteEnd)
		{
			Elf64_Nhdr note;
			const bool isNoteRead = ReadMemorySafely(noteAddress, &note, sizeof(note));

			if (!isNoteRead)
			{
				break;
			}

			const u64 nameAddress = noteAddress + sizeof(note);
			const u64 descriptionAddress = nameAddress + ((static_cast<u64>(note.n_namesz) + 3) & ~3ull);
			const bool isBuildId = IsGNUBuildIDNote(note, nameAddress);
			const bool isFilled = isBuildId ? ReadBuildIDBytes(module, note, descriptionAddress) : false;

			if (isFilled)
			{
				return true;
			}

			noteAddress = descriptionAddress + ((static_cast<u64>(note.n_descsz) + 3) & ~3ull);
		}

		return false;
	}

	// Fills in the load bias and the build id by reading the ELF program headers from memory.
	void ReadElfInformation(ModuleRow& module)
	{
		Elf64_Ehdr header;

		if (!ReadMemorySafely(module.m_Base, &header, sizeof(header)))
		{
			return;
		}

		bool hasFirstLoad = false;

		for (u32 i = 0; i < header.e_phnum; ++i)
		{
			Elf64_Phdr programHeader;

			if (!ReadMemorySafely
			(
				module.m_Base + header.e_phoff + static_cast<u64>(i) * sizeof(programHeader),
				&programHeader,
				sizeof(programHeader)
			))
			{
				return;
			}

			if (programHeader.p_type == PT_LOAD && !hasFirstLoad)
			{
				module.m_LoadBias = module.m_Base - (programHeader.p_vaddr & ~PAGE_OFFSET_MASK_MINIMUM);

				hasFirstLoad = true;
			}
		}

		for (u32 i = 0; i < header.e_phnum && hasFirstLoad; ++i)
		{
			Elf64_Phdr programHeader;

			if (!ReadMemorySafely
			(
				module.m_Base + header.e_phoff + static_cast<u64>(i) * sizeof(programHeader),
				&programHeader,
				sizeof(programHeader)
			))
			{
				return;
			}

			if (programHeader.p_type != PT_NOTE)
			{
				continue;
			}

			const u64 noteAddress = module.m_LoadBias + programHeader.p_vaddr;
			const u64 noteEnd = noteAddress + programHeader.p_memsz;
			const bool isBuildIdFound = ReadBuildIDFromNotes(module, noteAddress, noteEnd);

			if (isBuildIdFound)
			{
				return;
			}
		}
	}

	// One /proc/self/maps line: "start-end perms offset dev inode   path".
	void HandleMapsLine(platform::CrashHandlerState& state, const char* line)
	{
		const char* cursor = line;
		const u64 start = ParseHexText(cursor);

		if (*cursor != '-')
		{
			return;
		}

		++cursor;
		const u64 end = ParseHexText(cursor);

		if (*cursor != ' ' || cursor[1] != 'r')
		{
			return; // unreadable mappings can hold no ELF header
		}

		const char* path = cursor;

		while (*path != '\0' && *path != '/')
		{
			++path;
		}

		const bool isDeviceFile = std::strncmp(path, "/dev/", 5) == 0;

		if (*path != '/' || isDeviceFile)
		{
			return;
		}

		u8 magic[SELFMAG];
		const bool isMagicRead = ReadMemorySafely(start, magic, sizeof(magic));
		const bool isElfStart = isMagicRead ? std::memcmp(magic, ELFMAG, SELFMAG) == 0 : false;

		if (!isElfStart)
		{
			const bool hasModule = state.m_ModuleCount > 0;
			const bool isSameFile = hasModule ? std::strcmp(state.m_Modules[state.m_ModuleCount - 1].m_Path, path) == 0 : false;

			if (isSameFile)
			{
				// a later segment of the same file
				state.m_Modules[state.m_ModuleCount - 1].m_End = end;
			}

			return;
		}

		if (state.m_ModuleCount == MAX_MODULES)
		{
			return;
		}

		ModuleRow& module = state.m_Modules[state.m_ModuleCount++];
		module.m_Base = start;
		module.m_End = end;
		module.m_LoadBias = start;
		module.m_BuildIdBytes = 0;

		size_t length = std::strlen(path);
		length = length < MODULE_PATH_CAPACITY - 1 ? length : MODULE_PATH_CAPACITY - 1;
		std::memcpy(module.m_Path, path, length);
		module.m_Path[length] = '\0';
		ReadElfInformation(module);
	}

	// Feeds the `chunkBytes` bytes of the maps chunk to the line buffer; every finished line is handled. `lineLength` carries
	// a partial line over to the next chunk.
	void HandleMapsChunk(platform::CrashHandlerState& state, ssize_t chunkBytes, u32& lineLength)
	{
		for (ssize_t i = 0; i < chunkBytes; ++i)
		{
			const char c = state.m_MapsChunk[i];

			if (c == '\n')
			{
				state.m_MapsLine[lineLength] = '\0';
				HandleMapsLine(state, state.m_MapsLine);
				lineLength = 0;
			}
			else if (lineLength + 1 < MAPS_LINE_CAPACITY)
			{
				state.m_MapsLine[lineLength++] = c;
			}
		}
	}

	void CollectModules(platform::CrashHandlerState& state)
	{
		const int file = open("/proc/self/maps", O_RDONLY | O_CLOEXEC);

		if (file < 0)
		{
			return;
		}

		u32 lineLength = 0;

		while (true)
		{
			const ssize_t chunkBytes = read(file, state.m_MapsChunk, sizeof(state.m_MapsChunk));

			if (chunkBytes < 0 && errno == EINTR)
			{
				continue;
			}

			if (chunkBytes <= 0)
			{
				break;
			}

			HandleMapsChunk(state, chunkBytes, lineLength);
		}

		close(file);
	}

	const ModuleRow* FindModule(const platform::CrashHandlerState& state, u64 address, u32& moduleIndex)
	{
		for (u32 i = 0; i < state.m_ModuleCount; ++i)
		{
			if (address >= state.m_Modules[i].m_Base && address < state.m_Modules[i].m_End)
			{
				moduleIndex = i;

				return &state.m_Modules[i];
			}
		}

		return nullptr;
	}

	void ReportAddress(platform::CrashHandlerState& state, const char* key, u32 index, u64 address)
	{
		ReportText(state, key);
		ReportText(state, " ");
		ReportDecimal(state, index);
		ReportText(state, " ");
		ReportHex(state, address);
		u32 moduleIndex = 0;

		if (const ModuleRow* module = FindModule(state, address, moduleIndex))
		{
			ReportText(state, " module ");
			ReportDecimal(state, moduleIndex);
			ReportText(state, " offset ");
			ReportHex(state, address - module->m_LoadBias);
		}

		ReportText(state, "\n");
	}

	RegisterSet ReadRegisters(const void* context)
	{
		RegisterSet registers;
		const ucontext_t* userContext = static_cast<const ucontext_t*>(context);
#if defined(__x86_64__)
		registers.m_ProgramCounter = static_cast<u64>(userContext->uc_mcontext.gregs[X86_64_GREG_RIP]);

		registers.m_StackPointer = static_cast<u64>(userContext->uc_mcontext.gregs[X86_64_GREG_RSP]);

		registers.m_FramePointer = static_cast<u64>(userContext->uc_mcontext.gregs[X86_64_GREG_RBP]);
#elif defined(__aarch64__)
		registers.m_ProgramCounter = userContext->uc_mcontext.pc;
		registers.m_StackPointer = userContext->uc_mcontext.sp;
		registers.m_FramePointer = userContext->uc_mcontext.regs[ARM64_FRAME_POINTER_REGISTER];
		registers.m_LinkRegister = userContext->uc_mcontext.regs[ARM64_LINK_REGISTER];
#else
		MARK_UNUSED(userContext);
#endif
		return registers;
	}

	u32 WalkFramePointers(platform::CrashHandlerState& state, const RegisterSet& registers)
	{
		u32 frameCount = 0;
		state.m_Frames[frameCount++] = registers.m_ProgramCounter;

		if (registers.m_LinkRegister != 0)
		{
			// a leaf function has not saved it yet
			state.m_Frames[frameCount++] = registers.m_LinkRegister;
		}

		u64 framePointer = registers.m_FramePointer;

		while (frameCount < MAX_FRAMES && framePointer != 0 && (framePointer & STACK_WORD_ALIGNMENT_MASK) == 0)
		{
			u64 frameRecord[2] = {};

			const bool isRecordRead = ReadMemorySafely(framePointer, frameRecord, sizeof(frameRecord));

			if (!isRecordRead || frameRecord[1] == 0)
			{
				break;
			}

			state.m_Frames[frameCount++] = frameRecord[1];

			if (frameRecord[0] <= framePointer) // stacks grow down, so the saved frame must be higher
			{
				break;
			}

			framePointer = frameRecord[0];
		}

		return frameCount;
	}

	void ReportStackCandidates(platform::CrashHandlerState& state, const RegisterSet& registers)
	{
		u32 candidateCount = 0;

		for (u32 i = 0; i < MAX_STACK_WORDS_SCANNED && candidateCount < MAX_STACK_CANDIDATES; ++i)
		{
			u64 word = 0;

			if (!ReadMemorySafely(registers.m_StackPointer + static_cast<u64>(i) * sizeof(u64), &word, sizeof(word)))
			{
				break;
			}

			u32 moduleIndex = 0;

			if (FindModule(state, word, moduleIndex) != nullptr)
			{
				ReportAddress(state, "stack_candidate", candidateCount++, word);
			}
		}
	}

	// One module line of the report. Only ReportText, ReportDecimal, ReportHex and FlushReport: async-signal-safe, no allocation.
	static void ReportModule(platform::CrashHandlerState& state, u32 i)
	{
		const ModuleRow& module = state.m_Modules[i];
		ReportText(state, "module ");
		ReportDecimal(state, i);
		ReportText(state, " base ");
		ReportHex(state, module.m_Base);
		ReportText(state, " end ");
		ReportHex(state, module.m_End);
		ReportText(state, " bias ");
		ReportHex(state, module.m_LoadBias);
		ReportText(state, " build_id ");

		if (module.m_BuildIdBytes == 0)
		{
			ReportText(state, "-");
		}

		static const char HEX_DIGITS[] = "0123456789abcdef";

		for (u32 k = 0; k < module.m_BuildIdBytes; ++k)
		{
			const char text[3] = { HEX_DIGITS[module.m_BuildId[k] >> 4], HEX_DIGITS[module.m_BuildId[k] & 0xF], '\0' };

			ReportText(state, text);
		}

		ReportText(state, " path ");
		ReportText(state, module.m_Path);
		ReportText(state, "\n");

		if (state.m_ReportBytesUsed + REPORT_FLUSH_MARGIN >= REPORT_BUFFER_BYTES)
		{
			FlushReport(state);
		}
	}

	void WriteReport(platform::CrashHandlerState& state, int signalNumber, const siginfo_t* information, const void* context)
	{
		timespec now = {};
		clock_gettime(CLOCK_REALTIME, &now);

		char path[PATH_PREFIX_CAPACITY + 64];
		u32 position = state.m_PathPrefixLength;
		std::memcpy(path, state.m_PathPrefix, position);
		const auto appendDecimal = [&](u64 value)
		{
			char digits[DECIMAL_DIGITS_U64];
			u32 index = DECIMAL_DIGITS_U64;

			do
			{
				digits[--index] = static_cast<char>('0' + value % 10);
				value /= 10;
			} while (value != 0);

			path[position++] = '-';
			std::memcpy(path + position, digits + index, DECIMAL_DIGITS_U64 - index);
			position += DECIMAL_DIGITS_U64 - index;
		};

		appendDecimal(static_cast<u64>(now.tv_sec));
		appendDecimal(static_cast<u64>(getpid()));
		std::memcpy(path + position, ".txt", 5);

		state.m_ReportFile = open(path, O_CREAT | O_TRUNC | O_WRONLY | O_CLOEXEC, S_IRUSR | S_IWUSR | S_IRGRP);

		if (state.m_ReportFile < 0)
		{
			return;
		}

		CollectModules(state);
		const RegisterSet registers = ReadRegisters(context);

		ReportText(state, REPORT_MAGIC);
		ReportDecimalLine(state, "time_unix", static_cast<u64>(now.tv_sec));
		ReportDecimalLine(state, "pid", static_cast<u64>(getpid()));
		ReportDecimalLine(state, "tid", static_cast<u64>(syscall(SYS_gettid)));
		ReportDecimalLine(state, "signal", static_cast<u64>(signalNumber));
		ReportText(state, "signal_name ");
		ReportText(state, GetSignalName(signalNumber));
		ReportText(state, "\n");
		ReportSignedDecimalLine(state, "code", static_cast<i64>(information->si_code));
		ReportHexLine(state, "fault_address", static_cast<u64>(reinterpret_cast<uintptr_t>(information->si_addr)));

		ReportHexLine(state, "pc", registers.m_ProgramCounter);
		ReportHexLine(state, "sp", registers.m_StackPointer);
		ReportHexLine(state, "fp", registers.m_FramePointer);
		ReportHexLine(state, "lr", registers.m_LinkRegister);

		for (u32 i = 0; i < state.m_ModuleCount; ++i)
		{
			ReportModule(state, i);
		}

		const u32 frameCount = WalkFramePointers(state, registers);

		for (u32 i = 0; i < frameCount; ++i)
		{
			ReportAddress(state, "frame", i, state.m_Frames[i]);
		}

		ReportStackCandidates(state, registers);
		ReportText(state, "end\n");
		FlushReport(state);
		close(state.m_ReportFile);
	}

	void RestorePreviousHandlers(platform::CrashHandlerState& state)
	{
		// Only the slots install filled: restoring an unsaved (zeroed) slot would reset a handler another library installed.
		for (u32 i = 0; i < state.m_InstalledSignalCount; ++i)
		{
			sigaction(FATAL_SIGNALS[i], &state.m_PreviousActions[i], nullptr);
		}

		state.m_InstalledSignalCount = 0;
	}

	void OnFatalSignal(int signalNumber, siginfo_t* information, void* context)
	{
		platform::CrashHandlerState* state = g_ActiveState.load(std::memory_order_acquire);

		if (state != nullptr)
		{
			if (state->m_IsHandling.exchange(1, std::memory_order_acq_rel) == 0)
			{
				WriteReport(*state, signalNumber, information, context);
			}
			else
			{
				// another thread is writing; the process ends with its report
				sleep(SECOND_CRASH_WAIT_SECONDS);
			}

			RestorePreviousHandlers(*state);
		}

		// Returning re-executes a faulting instruction, which now reaches the previous handler. A signal that was sent
		// (abort, kill) has no instruction to repeat, so it is sent again; it stays pending until this handler returns.
		// The same holds for a breakpoint: x86 reports it after the instruction, so returning would run on past the crash.
		if (information->si_code <= 0 || signalNumber == SIGTRAP)
		{
			raise(signalNumber);
		}
	}

	// What the calling thread had before it registered. It is put back when the thread unregisters, and also when the thread
	// ends while still registered: a thread's teardown must not find our stack installed (AddressSanitizer unmaps whatever
	// stack is installed then). One per thread, as the alternate stack is per-thread system state; it holds copies and no
	// pointer to the handler state, which may be gone when the thread ends.
	struct ThreadAlternateStack
	{
		stack_t m_Previous = {};
		const void* m_Installed = nullptr; // null until the thread registers

		~ThreadAlternateStack()
		{
			if (m_Installed == nullptr)
			{
				return;
			}

			stack_t current = {};
			const bool isCurrentKnown = sigaltstack(nullptr, &current) == 0;

			// only while ours is still the installed one: another library may have put its own there since
			if (isCurrentKnown && current.ss_sp == m_Installed)
			{
				sigaltstack(&m_Previous, nullptr);
			}
		}
	};

	thread_local ThreadAlternateStack t_AlternateStack;

	platform::PlatformStatus RegisterThreadNative(platform::CrashHandlerState& state)
	{
		stack_t current = {};

		const int queryResult = sigaltstack(nullptr, &current);

		if (queryResult == 0 && current.ss_sp != nullptr)
		{
			const u8* address = static_cast<const u8*>(current.ss_sp);

			if (address >= state.m_AlternateStacks &&
				address < state.m_AlternateStacks + static_cast<u64>(state.m_MaxThreads) * ALTERNATE_STACK_BYTES)
			{
				return platform::PlatformStatus::OK; // already registered
			}
		}

		for (u32 i = 0; i < state.m_MaxThreads; ++i)
		{
			u32 expected = 0;

			if (!state.m_SlotInUse[i].compare_exchange_strong(expected, 1, std::memory_order_acq_rel))
			{
				continue;
			}

			stack_t previous = {};

			if (sigaltstack(nullptr, &previous) != 0)
			{
				state.m_SlotInUse[i].store(0, std::memory_order_release);

				return platform::PlatformStatus::IO_ERROR;
			}

			stack_t alternate = {};
			alternate.ss_sp = state.m_AlternateStacks + static_cast<u64>(i) * ALTERNATE_STACK_BYTES;
			alternate.ss_size = ALTERNATE_STACK_BYTES;

			if (sigaltstack(&alternate, nullptr) != 0)
			{
				state.m_SlotInUse[i].store(0, std::memory_order_release);

				return platform::PlatformStatus::IO_ERROR;
			}

			// a thread that still has the stack of an uninstalled handler keeps what it had before that one
			if (previous.ss_sp == nullptr || previous.ss_sp != t_AlternateStack.m_Installed)
			{
				t_AlternateStack.m_Previous = previous;
			}

			t_AlternateStack.m_Installed = alternate.ss_sp;

			return platform::PlatformStatus::OK;
		}

		return platform::PlatformStatus::OUT_OF_MEMORY;
	}

	void UnregisterThreadNative(platform::CrashHandlerState& state)
	{
		stack_t current = {};

		const int queryResult = sigaltstack(nullptr, &current);

		if (queryResult != 0 || current.ss_sp == nullptr)
		{
			return;
		}

		const u8* address = static_cast<const u8*>(current.ss_sp);

		if (address < state.m_AlternateStacks ||
			address >= state.m_AlternateStacks + static_cast<u64>(state.m_MaxThreads) * ALTERNATE_STACK_BYTES)
		{
			return;
		}

		const u64 slot = static_cast<u64>(address - state.m_AlternateStacks) / ALTERNATE_STACK_BYTES;
		sigaltstack(&t_AlternateStack.m_Previous, nullptr);
		state.m_SlotInUse[slot].store(0, std::memory_order_release);
	}

	platform::PlatformStatus InstallNative(const platform::CrashHandlerDesc& desc, platform::CrashHandlerState& state)
	{
		const size_t directoryLength = std::strlen(desc.m_OutputDirectory);
		const size_t prefixLength = std::strlen(desc.m_FilePrefix);

		if (directoryLength + 1 + prefixLength + 1 > sizeof(state.m_PathPrefix))
		{
			return platform::PlatformStatus::INVALID_ARGUMENT;
		}

		struct stat information;

		const bool hasInformation = stat(desc.m_OutputDirectory, &information) == 0;

		if (!hasInformation)
		{
			return platform::PlatformStatus::NOT_FOUND;
		}

		const bool isDirectory = S_ISDIR(information.st_mode);

		if (!isDirectory)
		{
			return platform::PlatformStatus::NOT_FOUND;
		}

		std::memcpy(state.m_PathPrefix, desc.m_OutputDirectory, directoryLength);
		state.m_PathPrefix[directoryLength] = '/';
		std::memcpy(state.m_PathPrefix + directoryLength + 1, desc.m_FilePrefix, prefixLength + 1);
		state.m_PathPrefixLength = static_cast<u32>(directoryLength + 1 + prefixLength);

		state.m_MaxThreads = desc.m_MaxThreads == 0 ? 1 : desc.m_MaxThreads;
		state.m_AlternateStacks =
			static_cast<u8*>(core::Allocate(desc.m_Allocator, static_cast<u64>(state.m_MaxThreads) * ALTERNATE_STACK_BYTES));

		state.m_SlotInUse = core::AllocateArray<std::atomic<u32>>(desc.m_Allocator, state.m_MaxThreads);

		if (state.m_AlternateStacks == nullptr || state.m_SlotInUse == nullptr)
		{
			return platform::PlatformStatus::OUT_OF_MEMORY;
		}

		struct sigaction action = {};
		action.sa_sigaction = &OnFatalSignal;
		action.sa_flags = SA_SIGINFO | SA_ONSTACK;
		sigemptyset(&action.sa_mask);

		for (u32 i = 0; i < FATAL_SIGNAL_COUNT; ++i)
		{
			if (sigaction(FATAL_SIGNALS[i], &action, &state.m_PreviousActions[i]) != 0)
			{
				// the caller uninstalls: it restores the i signals saved so far
				return platform::PlatformStatus::IO_ERROR;
			}

			state.m_InstalledSignalCount = i + 1;
		}

		return platform::PlatformStatus::OK;
	}

	void UninstallNative(platform::CrashHandlerState& state)
	{
		if (state.m_AlternateStacks != nullptr && state.m_SlotInUse != nullptr)
		{
			RestorePreviousHandlers(state);
			UnregisterThreadNative(state);
		}

		// Another thread may still have one of these stacks registered with sigaltstack, and a signal on it (SA_ONSTACK handlers
		// that other libraries restored, a profiler's SIGPROF) would write its frame into freed memory. This thread cannot
		// unregister the others, so the stacks are freed only when every slot is free; otherwise they are kept on purpose (a
		// bounded leak of MaxThreads x ALTERNATE_STACK_BYTES, at most once per install) until the process ends.
		bool areStacksFree = true;

		if (state.m_SlotInUse != nullptr)
		{
			for (u32 i = 0; i < state.m_MaxThreads; ++i)
			{
				areStacksFree = areStacksFree && state.m_SlotInUse[i].load(std::memory_order_acquire) == 0;
			}
		}

		if (areStacksFree)
		{
			core::Free
			(
				state.m_Allocator,
				state.m_AlternateStacks,
				static_cast<u64>(state.m_MaxThreads) * ALTERNATE_STACK_BYTES
			);
		}

		core::FreeArray(state.m_Allocator, state.m_SlotInUse, state.m_MaxThreads);
	}
#else
	platform::PlatformStatus InstallNative(const platform::CrashHandlerDesc&, platform::CrashHandlerState&)
	{
		return platform::PlatformStatus::NOT_SUPPORTED;
	}

	void UninstallNative(platform::CrashHandlerState&) {}

	platform::PlatformStatus RegisterThreadNative(platform::CrashHandlerState&)
	{
		return platform::PlatformStatus::NOT_SUPPORTED;
	}

	void UnregisterThreadNative(platform::CrashHandlerState&) {}
#endif
} // namespace

namespace platform
{
	platform::PlatformStatus InstallCrashHandler(const CrashHandlerDesc& desc, CrashHandler& handler)
	{
		const bool isAllocatorValid = core::IsValid(desc.m_Allocator);

		if (desc.m_OutputDirectory == nullptr || desc.m_FilePrefix == nullptr || !isAllocatorValid)
		{
			return platform::PlatformStatus::INVALID_ARGUMENT;
		}

		void* memory =
			core::Allocate(desc.m_Allocator, sizeof(platform::CrashHandlerState), alignof(platform::CrashHandlerState));

		if (memory == nullptr)
		{
			return platform::PlatformStatus::OUT_OF_MEMORY;
		}

		platform::CrashHandlerState* state = new (memory) platform::CrashHandlerState();
		state->m_Allocator = desc.m_Allocator;
		platform::CrashHandlerState* expected = nullptr;

		if (!g_ActiveState.compare_exchange_strong(expected, state, std::memory_order_acq_rel))
		{
			state->~CrashHandlerState();
			core::Free(desc.m_Allocator, state, sizeof(platform::CrashHandlerState), alignof(platform::CrashHandlerState));

			return platform::PlatformStatus::UNAVAILABLE;
		}

		platform::PlatformStatus status = InstallNative(desc, *state);

		if (status == platform::PlatformStatus::OK)
		{
			handler.m_State = state;
			status = RegisterThreadNative(*state);
		}

		if (status != platform::PlatformStatus::OK)
		{
			handler.m_State = state;
			UninstallCrashHandler(handler);
		}

		return status;
	}

	void UninstallCrashHandler(CrashHandler& handler)
	{
		if (handler.m_State == nullptr)
		{
			return;
		}

		platform::CrashHandlerState* state = handler.m_State;
		UninstallNative(*state);
		g_ActiveState.store(nullptr, std::memory_order_release);
		const core::Allocator allocator = state->m_Allocator;
		state->~CrashHandlerState();
		core::Free(allocator, state, sizeof(platform::CrashHandlerState), alignof(platform::CrashHandlerState));
		handler.m_State = nullptr;
	}

	platform::PlatformStatus RegisterThreadForCrashHandling(CrashHandler& handler)
	{
		return handler.m_State != nullptr
			? RegisterThreadNative(*handler.m_State)
			: platform::PlatformStatus::INVALID_ARGUMENT;
	}

	void UnregisterThreadFromCrashHandling(CrashHandler& handler)
	{
		if (handler.m_State != nullptr)
		{
			UnregisterThreadNative(*handler.m_State);
		}
	}
} // namespace platform
