// Source/Platform/Tests/CrashChild.cpp
// A small program that crashes on purpose; Tests/CrashHandlerTests.cpp starts it and inspects what it leaves behind.
//   EnginePlatformCrashChild <output folder> <access|abort|divide|stack|thread|trap|exit> (trap: not on Windows)

#include <cstdlib>
#include <cstring>
#include <thread>

#if !defined(_WIN32)
#include <sys/resource.h>
#endif
#if defined(__linux__)
#include <sys/prctl.h>
#endif

#include "Platform/CrashHandler.h"

// AddressSanitizer reports these signals itself and then ends the program with exit code 1.
// The crashes here are on purpose, and the test looks for the signal and for the report of our own handler.
// The sanitizer calls this function by its name at start.
#if defined(PRISMLAB_ADDRESS_SANITIZER_BUILD) && !defined(_WIN32)
extern "C" const char* __asan_default_options();

extern "C" const char* __asan_default_options()
{
	return "handle_segv=0:handle_sigbus=0:handle_sigfpe=0:handle_sigill=0";
}
#endif

namespace
{
	constexpr int EXIT_BAD_ARGUMENTS = 40;
	constexpr int EXIT_NOT_INSTALLED = 41;
	constexpr int EXIT_DID_NOT_CRASH = 42;
	constexpr int EXIT_CLEAN = 0;
	constexpr u32 RECURSION_BUFFER_BYTES = 1024;

	// Keeps the crash from leaving a large kernel core dump; the crash handler under test writes its own report and still runs.
	// A core size limit of zero is not enough: the kernel ignores RLIMIT_CORE for a dump that goes through a pipe handler, so
	// the process is also marked not dumpable, which skips the dump however it is routed.
	void DisableKernelCoreDump()
	{
#if !defined(_WIN32)
		const rlimit noCore = { .rlim_cur = 0, .rlim_max = 0 };
		setrlimit(RLIMIT_CORE, &noCore);
#endif
#if defined(__linux__)
		prctl(PR_SET_DUMPABLE, 0, 0, 0, 0);
#endif
	}

	// The null store and the division below are the crashes under test. UBSan ends the program at them before the signal that the
	// crash handler must report, so its checks are switched off for these two functions.
#if defined(__clang__) || defined(__GNUC__)
#define CRASH_CHILD_NO_UBSAN __attribute__((no_sanitize("undefined")))
#else
#define CRASH_CHILD_NO_UBSAN
#endif

	CRASH_CHILD_NO_UBSAN void CrashWithBadPointer()
	{
		int* volatile target = nullptr; // volatile so the compiler cannot prove the write away
		*target = 1;
	}

	CRASH_CHILD_NO_UBSAN void CrashWithDivision()
	{
		// a literal 1 here lets GCC compute 1 / x with a comparison, which does not trap
		volatile int dividend = 7;
		volatile int divisor = 0;
		volatile int result = dividend / divisor;
		MARK_UNUSED(result);
	}

#if !defined(_WIN32)
	// A breakpoint instruction, as a debugger break or a trap check emits it.
	void CrashWithBreakpoint()
	{
#if defined(__x86_64__) || defined(__i386__)
		__asm__ __volatile__("int3");
#elif defined(__aarch64__)
		__asm__ __volatile__("brk #0");
#else
		__builtin_trap();
#endif
	}
#endif

#if defined(_MSC_VER) && !defined(__clang__)
	__declspec(noinline)
#else
	__attribute__((noinline))
#endif
	u64
	RecurseForever(u64 depth)
	{
		volatile u8 buffer[RECURSION_BUFFER_BYTES];
		buffer[depth % RECURSION_BUFFER_BYTES] = 1;

		if (depth == ~0ull) // keeps compilers from reporting infinite recursion; a stack never lasts this long
		{
			return 0;
		}

		return RecurseForever(depth + 1) + buffer[depth % RECURSION_BUFFER_BYTES];
	}
} // namespace

int main(int argumentCount, char** arguments)
{
	if (argumentCount != 3)
	{
		return EXIT_BAD_ARGUMENTS;
	}

	DisableKernelCoreDump();

	platform::CrashHandler handler;
	platform::CrashHandlerDesc desc;
	desc.m_OutputDirectory = arguments[1];
	desc.m_FilePrefix = "crashtest";

	if (platform::InstallCrashHandler(desc, handler) != platform::PlatformStatus::OK)
	{
		return EXIT_NOT_INSTALLED;
	}

	const char* scenario = arguments[2];

	if (std::strcmp(scenario, "access") == 0)
	{
		CrashWithBadPointer();
	}

	if (std::strcmp(scenario, "abort") == 0)
	{
		std::abort();
	}

	if (std::strcmp(scenario, "divide") == 0)
	{
		CrashWithDivision();
	}

	if (std::strcmp(scenario, "stack") == 0)
	{
		return static_cast<int>(RecurseForever(0));
	}

	if (std::strcmp(scenario, "thread") == 0)
	{
		std::thread worker
		(
			[&handler]
			{
				// Ignored on purpose: it only matters for a stack overflow, and this thread reads a bad pointer.
				MARK_UNUSED(platform::RegisterThreadForCrashHandling(handler));
				CrashWithBadPointer();
			}
		);

		worker.join();
	}
#if !defined(_WIN32)

	if (std::strcmp(scenario, "trap") == 0)
	{
		CrashWithBreakpoint();
	}
#endif

	if (std::strcmp(scenario, "exit") == 0)
	{
		platform::UninstallCrashHandler(handler);

		return EXIT_CLEAN;
	}

	return EXIT_DID_NOT_CRASH;
}
