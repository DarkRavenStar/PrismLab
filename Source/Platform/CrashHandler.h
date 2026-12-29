// Source/Platform/CrashHandler.h
// Writes a crash file when the process dies, for offline symbolication. No service and no dialog.
//
// Shape:
//   - A plain record owned by the caller and free functions.
//   - The one global in this module is a pointer to the installed state, because OS crash callbacks take no user data.
//     So there is one handler per process.
//
// Windows:
//   - A minidump (<prefix>-<unix time>-<pid>.dmp) through dbghelp's MiniDumpWriteDump.
//   - It is written by a short-lived thread started only during the crash, so it also works after a stack overflow.
//   - Open it with the program's .pdb in Visual Studio or WinDbg.
//
// Linux, Android, OpenHarmony/HarmonyOS:
//   - A text report (.txt) from a signal handler that never allocates or takes a C library lock.
//   - It holds the signal, registers, a frame-pointer walk and likely return addresses found on the stack.
//   - It lists every loaded module with its base, load bias and build id.
//   - Tools/SymbolizeCrash.py resolves it against kept symbol files.
//
// After the file:
//   - The process ends as it would have: previous signal handlers run and the exit reason is kept.
//
// USAGE (once at start-up; job workers register from the worker start callback):
//   platform::CrashHandler crashHandler;
//   platform::InstallCrashHandler({ .m_OutputDirectory = logFolder, .m_Allocator = allocator }, crashHandler);
//   platform::RegisterThreadForCrashHandling(crashHandler);  // on every other thread that can crash

#pragma once

#include "Core/Allocator.h"
#include "Platform/PlatformConfig.h"

namespace platform
{
	inline constexpr u32 CRASH_HANDLER_DEFAULT_MAX_THREADS = 64;

	struct CrashHandlerDesc
	{
		const char* m_OutputDirectory = nullptr; // must exist; UTF-8
		const char* m_FilePrefix = "crash";
		// POSIX: how many alternate signal stacks are reserved
		u32 m_MaxThreads = CRASH_HANDLER_DEFAULT_MAX_THREADS;
		bool m_WithFullMemory = false; // Windows: include all of the process memory in the minidump
		// owns everything needed at crash time, up front
		core::Allocator m_Allocator = core::HeapAllocator();
	};

	struct CrashHandlerState;

	struct CrashHandler
	{
		CrashHandlerState* m_State = nullptr;
	};

	// Registers the calling thread too. UNAVAILABLE when a handler is already installed in this process, NOT_FOUND when
	// the output directory does not exist, NOT_SUPPORTED on a platform without a back end.
	[[nodiscard]] PlatformStatus InstallCrashHandler(const CrashHandlerDesc& desc, CrashHandler& handler);

	// Restores the previous handlers. Other registered threads must have unregistered or ended first: POSIX signal
	// stacks are freed here.
	void UninstallCrashHandler(CrashHandler& handler);

	// Prepares the calling thread so that a stack overflow can still be reported: an alternate signal stack on POSIX,
	// a larger stack guarantee on Windows. A thread that did not register still reports every other crash.
	// OUT_OF_MEMORY when m_MaxThreads threads are already registered.
	[[nodiscard]] PlatformStatus RegisterThreadForCrashHandling(CrashHandler& handler);

	// Call before a registered thread ends if it will be replaced by others, so that its slot can be reused. Outside Windows,
	// a thread that ends without the call gets back the stack it had before registration, but its slot stays taken.
	void UnregisterThreadFromCrashHandling(CrashHandler& handler);
} // namespace platform
