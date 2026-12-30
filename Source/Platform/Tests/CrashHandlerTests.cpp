// Source/Platform/Tests/CrashHandlerTests.cpp
// Starts EnginePlatformCrashChild, which crashes on purpose, and inspects the exit reason and the crash file it
// leaves. The child runs with no console window and must never show an error dialog; a dialog would hang this test.
// Windows checks the minidump's own structure; Linux checks the text report.

#include <atomic> // IWYU pragma: keep, used outside Windows
#include <chrono> // IWYU pragma: keep, used outside Windows
#include <cstdlib> // IWYU pragma: keep, used outside Windows
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <thread> // IWYU pragma: keep, used outside Windows
#include <vector>

#include "doctest/doctest.h"

#include "TestFolders.h"

#include "Platform/CrashHandler.h"
#include "Test/TestSkip.h" // IWYU pragma: keep, used outside Windows

#if PLATFORM_IS_WINDOWS
#include <windows.h>
#include <crtdbg.h>
#include <signal.h>
#elif PLATFORM_HAS_LINUX_KERNEL
#include <pthread.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

#if PLATFORM_IS_WINDOWS || PLATFORM_IS_LINUX
#define CRASH_TESTS_RUN 1
#else
#define CRASH_TESTS_RUN 0
#endif

namespace
{
#if PLATFORM_IS_WINDOWS && defined(_MSC_VER)
	void TestInvalidParameterHandler(const wchar_t*, const wchar_t*, const wchar_t*, u32, uintptr_t) {}

	void TestPureCallHandler() {}

	void TestAbortSignalHandler(int) {}
#endif

	// A folder of its own for the tests that only install the handler.
	// A crash of another test while the handler is installed then leaves its dump here and not in the shared temp
	// folder.
#if PLATFORM_IS_WINDOWS || PLATFORM_HAS_LINUX_KERNEL
	struct InstallFolder
	{
		std::filesystem::path m_Path;
		std::string m_Text;

		explicit InstallFolder(const char* name)
		{
			m_Path = platform_test::MakeUniqueTemporaryFolder(name);
			std::filesystem::create_directories(m_Path);
			m_Text = m_Path.generic_string();
		}

		~InstallFolder()
		{
			std::error_code ignored;
			std::filesystem::remove_all(m_Path, ignored);
		}

		InstallFolder(const InstallFolder&) = delete;
		InstallFolder& operator=(const InstallFolder&) = delete;
	};
#endif
#if CRASH_TESTS_RUN
	struct CrashFolder
	{
		std::filesystem::path m_Path;

		explicit CrashFolder(const char* name)
		{
			m_Path = platform_test::MakeUniqueTemporaryFolder(name);
			std::filesystem::create_directories(m_Path);
		}

		~CrashFolder()
		{
			std::error_code ignored;
			std::filesystem::remove_all(m_Path, ignored);
		}

		CrashFolder(const CrashFolder&) = delete;
		CrashFolder& operator=(const CrashFolder&) = delete;

		std::vector<std::filesystem::path> ListFiles() const
		{
			std::vector<std::filesystem::path> files;

			for (const std::filesystem::directory_entry& entry : std::filesystem::directory_iterator(m_Path))
			{
				files.push_back(entry.path());
			}

			return files;
		}
	};

	std::vector<char> ReadWholeFile(const std::filesystem::path& path)
	{
		std::ifstream stream(path, std::ios::binary);
		std::ostringstream buffer;
		buffer << stream.rdbuf();
		const std::string text = buffer.str();

		return std::vector<char>(text.begin(), text.end());
	}

	constexpr const char* CHILD_PATH = ENGINE_CRASH_CHILD_PATH;
#endif

#if CRASH_TESTS_RUN && PLATFORM_IS_WINDOWS
	constexpr DWORD CHILD_TIMEOUT_MILLISECONDS = 120 * 1000;
	constexpr DWORD EXIT_CODE_ACCESS_VIOLATION = 0xC0000005;
	constexpr DWORD EXIT_CODE_DIVIDE_BY_ZERO = 0xC0000094;
	constexpr DWORD EXIT_CODE_STACK_OVERFLOW = 0xC00000FD;
	constexpr DWORD EXIT_CODE_ABORT = 0xE0000A01; // ABORT_EXCEPTION_CODE in CrashHandler.cpp
	constexpr u32 MINIDUMP_SIGNATURE = 0x504D444D; // "MDMP"
	constexpr u32 MINIDUMP_STREAM_MODULE_LIST = 4;
	constexpr u32 MINIDUMP_STREAM_EXCEPTION = 6;
	// thread id, alignment, then the exception record
	constexpr u32 MINIDUMP_EXCEPTION_CODE_OFFSET = 8;

	// Runs the child with no console window. Returns its exit code, or a sentinel when it did not end in time.
	DWORD RunChild(const std::filesystem::path& folder, const char* scenario)
	{
		std::wstring commandLine = L"\"" + std::filesystem::path(CHILD_PATH).wstring() + L"\" \"" + folder.wstring() + L"\" " +
			std::filesystem::path(scenario).wstring();

		STARTUPINFOW startup = {};
		startup.cb = sizeof(startup);
		PROCESS_INFORMATION process = {};
		const BOOL isStarted = CreateProcessW
		(
			nullptr,
			commandLine.data(),
			nullptr,
			nullptr,
			FALSE,
			CREATE_NO_WINDOW,
			nullptr,
			nullptr,
			&startup,
			&process
		);

		REQUIRE(isStarted);
		CloseHandle(process.hThread);
		const DWORD waitResult = WaitForSingleObject(process.hProcess, CHILD_TIMEOUT_MILLISECONDS);

		if (waitResult == WAIT_TIMEOUT)
		{
			TerminateProcess(process.hProcess, 1);
			WaitForSingleObject(process.hProcess, INFINITE);
			CloseHandle(process.hProcess);
		}

		REQUIRE_MESSAGE(waitResult == WAIT_OBJECT_0, "the child did not end: a dialog is waiting, or the handler hung");

		DWORD exitCode = 0;
		GetExitCodeProcess(process.hProcess, &exitCode);
		CloseHandle(process.hProcess);

		return exitCode;
	}

	u32 ReadU32(const std::vector<char>& bytes, u64 offset)
	{
		REQUIRE(offset + sizeof(u32) <= bytes.size());
		u32 value = 0;
		std::memcpy(&value, bytes.data() + offset, sizeof(value));

		return value;
	}

	void CheckMinidump(const std::filesystem::path& path, DWORD expectedCode)
	{
		CHECK(path.extension() == ".dmp");
		const std::vector<char> bytes = ReadWholeFile(path);
		REQUIRE(bytes.size() > 32);
		CHECK(ReadU32(bytes, 0) == MINIDUMP_SIGNATURE);
		const u32 streamCount = ReadU32(bytes, 8);
		const u32 directory = ReadU32(bytes, 12);
		CAPTURE(bytes.size());
		CAPTURE(streamCount);
		bool hasException = false;
		bool hasModules = false;

		for (u32 i = 0; i < streamCount; ++i)
		{
			const u64 entry = static_cast<u64>(directory) + static_cast<u64>(i) * 12;
			const u32 streamType = ReadU32(bytes, entry);
			const u32 streamOffset = ReadU32(bytes, entry + 8);

			if (streamType == MINIDUMP_STREAM_EXCEPTION)
			{
				hasException = true;
				CHECK(ReadU32(bytes, static_cast<u64>(streamOffset) + MINIDUMP_EXCEPTION_CODE_OFFSET) == expectedCode);
			}
			else if (streamType == MINIDUMP_STREAM_MODULE_LIST)
			{
				hasModules = true;
				CHECK(ReadU32(bytes, streamOffset) > 0);
			}
		}

		CHECK(hasException);
		CHECK(hasModules);
	}

	void CheckCrash(const char* folderName, const char* scenario, DWORD expectedCode)
	{
		CrashFolder folder(folderName);
		CHECK(RunChild(folder.m_Path, scenario) == expectedCode);
		const std::vector<std::filesystem::path> files = folder.ListFiles();
		REQUIRE(files.size() == 1);
		CheckMinidump(files[0], expectedCode);
	}
#elif CRASH_TESTS_RUN
	constexpr int WAIT_LIMIT_ATTEMPTS = 12000;
	constexpr std::chrono::milliseconds WAIT_INTERVAL{ 10 };

	// Runs the child and returns the signal that ended it, or 0 when it exited normally.
	int RunChild(const std::filesystem::path& folder, const char* scenario, int& exitCode)
	{
		const pid_t child = fork();
		REQUIRE(child >= 0);

		if (child == 0)
		{
			const std::string folderText = folder.string();
			execl(CHILD_PATH, CHILD_PATH, folderText.c_str(), scenario, static_cast<char*>(nullptr));
			_exit(127);
		}

		int status = 0;

		for (int i = 0; i < WAIT_LIMIT_ATTEMPTS; ++i)
		{
			const pid_t result = waitpid(child, &status, WNOHANG);

			if (result == child)
			{
				exitCode = WIFEXITED(status) ? WEXITSTATUS(status) : -1;

				return WIFSIGNALED(status) ? WTERMSIG(status) : 0;
			}

			std::this_thread::sleep_for(WAIT_INTERVAL);
		}

		kill(child, SIGKILL);
		waitpid(child, &status, 0);
		FAIL("the child did not end");

		return 0;
	}

	bool HasLineStarting(const std::string& text, const std::string& prefix)
	{
		return text.rfind(prefix, 0) == 0 || text.find("\n" + prefix) != std::string::npos;
	}

	void CheckCrash(const char* folderName, const char* scenario, int expectedSignal, const char* expectedName)
	{
		CrashFolder folder(folderName);
		int exitCode = 0;
		CHECK(RunChild(folder.m_Path, scenario, exitCode) == expectedSignal);
		const std::vector<std::filesystem::path> files = folder.ListFiles();
		REQUIRE(files.size() == 1);
		CHECK(files[0].extension() == ".txt");

		const std::vector<char> bytes = ReadWholeFile(files[0]);
		const std::string report(bytes.begin(), bytes.end());
		CHECK(report.rfind("PRISMLAB_CRASH_REPORT 1\n", 0) == 0);
		CHECK(HasLineStarting(report, "signal " + std::to_string(expectedSignal) + "\n"));
		CHECK(HasLineStarting(report, std::string("signal_name ") + expectedName + "\n"));
		// abort() signals its own thread (SI_TKILL, a negative code): the report must show a minus sign, not a huge
		// number
		CHECK((expectedSignal != SIGABRT || HasLineStarting(report, "code -")));
		CHECK(HasLineStarting(report, "pc 0x"));
		CHECK_FALSE(HasLineStarting(report, "pc 0x0000000000000000\n"));
		CHECK(HasLineStarting(report, "frame 0 0x"));
		// the module list names the program
		CHECK(report.find("EnginePlatformCrashChild") != std::string::npos);

		CHECK(report.find(" build_id ") != std::string::npos);
		CHECK(report.size() >= 4);
		CHECK(report.substr(report.size() - 4) == "end\n");
	}
#endif
} // namespace

TEST_CASE("crash handler: bad arguments and a missing folder are reported")
{
	platform::CrashHandler handler;
	platform::CrashHandlerDesc desc;
	CHECK(platform::InstallCrashHandler(desc, handler) == platform::PlatformStatus::INVALID_ARGUMENT);

#if PLATFORM_IS_WINDOWS || PLATFORM_HAS_LINUX_KERNEL
	const std::string missing = (std::filesystem::temp_directory_path() / "prismlab_crash_no_such_folder").generic_string();

	desc.m_OutputDirectory = missing.c_str();
	CHECK(platform::InstallCrashHandler(desc, handler) == platform::PlatformStatus::NOT_FOUND);
	CHECK(handler.m_State == nullptr);
#endif
}

TEST_CASE("crash handler: installing twice is refused and uninstalling frees the slot")
{
#if PLATFORM_IS_WINDOWS || PLATFORM_HAS_LINUX_KERNEL
	const InstallFolder folder("prismlab_crash_install");
	platform::CrashHandlerDesc desc;
	desc.m_OutputDirectory = folder.m_Text.c_str();

	platform::CrashHandler first;
	REQUIRE(platform::InstallCrashHandler(desc, first) == platform::PlatformStatus::OK);

	platform::CrashHandler second;
	CHECK(platform::InstallCrashHandler(desc, second) == platform::PlatformStatus::UNAVAILABLE);
	CHECK(second.m_State == nullptr);

	// the same thread again is fine
	CHECK(platform::RegisterThreadForCrashHandling(first) == platform::PlatformStatus::OK);
	platform::UninstallCrashHandler(first);
	CHECK(first.m_State == nullptr);

	REQUIRE(platform::InstallCrashHandler(desc, first) == platform::PlatformStatus::OK);
	platform::UninstallCrashHandler(first);
#endif
}

#if PLATFORM_IS_WINDOWS && defined(_MSC_VER)
TEST_CASE("crash handler: uninstalling restores the Windows CRT handlers")
{
	const _invalid_parameter_handler originalInvalid = _set_invalid_parameter_handler(&TestInvalidParameterHandler);

	const _purecall_handler originalPure = _set_purecall_handler(&TestPureCallHandler);
	const auto originalSignal = signal(SIGABRT, &TestAbortSignalHandler);
	// A mask of zero changes nothing and returns the current flags.
	const u32 originalAbortBehavior = _set_abort_behavior(0, 0);
	_set_abort_behavior(_WRITE_ABORT_MSG, _WRITE_ABORT_MSG | _CALL_REPORTFAULT);
	const InstallFolder folder("prismlab_crash_restore");
	platform::CrashHandlerDesc desc;
	desc.m_OutputDirectory = folder.m_Text.c_str();
	platform::CrashHandler handler;
	REQUIRE(platform::InstallCrashHandler(desc, handler) == platform::PlatformStatus::OK);
	platform::UninstallCrashHandler(handler);
	CHECK(_set_invalid_parameter_handler(&TestInvalidParameterHandler) == &TestInvalidParameterHandler);

	CHECK(_set_purecall_handler(&TestPureCallHandler) == &TestPureCallHandler);
	CHECK(signal(SIGABRT, &TestAbortSignalHandler) == &TestAbortSignalHandler);
	const u32 restoredAbortBehavior = _set_abort_behavior(0, 0);
	CHECK((restoredAbortBehavior & (_WRITE_ABORT_MSG | _CALL_REPORTFAULT)) == _WRITE_ABORT_MSG);
	_set_invalid_parameter_handler(originalInvalid);
	_set_purecall_handler(originalPure);
	signal(SIGABRT, originalSignal);
	_set_abort_behavior(originalAbortBehavior, _WRITE_ABORT_MSG | _CALL_REPORTFAULT);
}
#endif

#if PLATFORM_HAS_LINUX_KERNEL
TEST_CASE("crash handler: a thread gets its own alternate stack back")
{
	stack_t previousBeforeTest = {};
	REQUIRE(sigaltstack(nullptr, &previousBeforeTest) == 0);
	std::vector<u8> storage(64 * 1024);
	stack_t original = {};
	original.ss_sp = storage.data();
	original.ss_size = storage.size();
	REQUIRE(sigaltstack(&original, nullptr) == 0);
	const InstallFolder folder("prismlab_crash_stack");
	platform::CrashHandlerDesc desc;
	desc.m_OutputDirectory = folder.m_Text.c_str();
	platform::CrashHandler handler;
	REQUIRE(platform::InstallCrashHandler(desc, handler) == platform::PlatformStatus::OK);
	platform::UnregisterThreadFromCrashHandling(handler);
	stack_t restored = {};
	REQUIRE(sigaltstack(nullptr, &restored) == 0);
	CHECK(restored.ss_sp == original.ss_sp);
	CHECK(restored.ss_size == original.ss_size);
	CHECK((restored.ss_flags & SS_DISABLE) == 0);
	platform::UninstallCrashHandler(handler);
	REQUIRE(sigaltstack(&previousBeforeTest, nullptr) == 0);
}
#endif

#if PLATFORM_HAS_LINUX_KERNEL
namespace
{
	// A thread-specific-data destructor: it runs after the thread's thread_local destructors, the last look a test gets.
	void RecordAlternateStack(void* record)
	{
		sigaltstack(nullptr, static_cast<stack_t*>(record));
	}
} // namespace

TEST_CASE("crash handler: a thread that ends while registered leaves with what it had before")
{
	const InstallFolder folder("prismlab_crash_thread_exit");
	platform::CrashHandlerDesc desc;
	desc.m_OutputDirectory = folder.m_Text.c_str();
	platform::CrashHandler handler;
	REQUIRE(platform::InstallCrashHandler(desc, handler) == platform::PlatformStatus::OK);
	pthread_key_t key{};
	REQUIRE(pthread_key_create(&key, &RecordAlternateStack) == 0);

	stack_t before = {};
	stack_t atExit = {};
	std::thread worker
	(
		[&]
		{
			// no stack of its own here: a sanitizer's teardown unmaps the installed one, so it must stay the runtime's
			CHECK(sigaltstack(nullptr, &before) == 0);
			CHECK(platform::RegisterThreadForCrashHandling(handler) == platform::PlatformStatus::OK);
			CHECK(pthread_setspecific(key, &atExit) == 0);
		}
	);

	worker.join();
	CHECK(atExit.ss_sp == before.ss_sp);
	CHECK((atExit.ss_flags & SS_DISABLE) == (before.ss_flags & SS_DISABLE));
	platform::UninstallCrashHandler(handler);
	CHECK(pthread_key_delete(key) == 0);
}
#endif

#if PLATFORM_HAS_LINUX_KERNEL
namespace
{
	// Counts blocks handed out and not yet returned, so a test can tell whether uninstall freed the alternate signal stacks.
	struct CountingHeap
	{
		int m_Outstanding = 0;
	};

	void* CountingAllocate(void* context, u64 size, u64)
	{
		++static_cast<CountingHeap*>(context)->m_Outstanding;

		return std::calloc(1, static_cast<size_t>(size));
	}

	bool CountingResize(void*, void*, u64, u64, u64)
	{
		return false;
	}

	void CountingFree(void* context, void* memory, u64, u64)
	{
		--static_cast<CountingHeap*>(context)->m_Outstanding;
		std::free(memory);
	}

	const core::AllocatorFunctions COUNTING_FUNCTIONS =
	{
		CountingAllocate,
		CountingResize,
		CountingFree,
		nullptr,
	};
} // namespace
#endif

TEST_CASE("crash handler: uninstall keeps the signal stacks another thread still has registered")
{
#if PLATFORM_HAS_LINUX_KERNEL
	const InstallFolder folder("prismlab_crash_live");

	for (const bool hasLiveWorker : { false, true })
	{
		CountingHeap heap;
		platform::CrashHandlerDesc desc;
		desc.m_OutputDirectory = folder.m_Text.c_str();
		desc.m_Allocator = { &heap, &COUNTING_FUNCTIONS };
		platform::CrashHandler handler;
		REQUIRE(platform::InstallCrashHandler(desc, handler) == platform::PlatformStatus::OK);

		std::atomic<bool> isRegistered{ false };
		std::atomic<bool> mayExit{ false };
		std::thread worker;

		if (hasLiveWorker)
		{
			worker = std::thread
			(
				[&]
				{
					CHECK(platform::RegisterThreadForCrashHandling(handler) == platform::PlatformStatus::OK);

					isRegistered.store(true);

					while (!mayExit.load())
					{
						std::this_thread::sleep_for(std::chrono::milliseconds(1));
					}
				}
			);

			while (!isRegistered.load())
			{
				std::this_thread::sleep_for(std::chrono::milliseconds(1));
			}
		}

		platform::UninstallCrashHandler(handler);
		// Freeing the stack of a live worker would let a late signal write into freed memory, so exactly one block (the stacks)
		// stays.
		CHECK(heap.m_Outstanding == (hasLiveWorker ? 1 : 0));
		mayExit.store(true);

		if (worker.joinable())
		{
			worker.join();
		}
	}
#endif
}

TEST_CASE("crash handler: a clean exit leaves no file")
{
#if CRASH_TESTS_RUN
	CrashFolder folder("prismlab_crash_clean");
#if PLATFORM_IS_WINDOWS
	CHECK(RunChild(folder.m_Path, "exit") == 0);
#else
	int exitCode = -1;
	CHECK(RunChild(folder.m_Path, "exit", exitCode) == 0);
	CHECK(exitCode == 0);
#endif
	CHECK(folder.ListFiles().empty());
#else
	MESSAGE("skipped: crash child tests are unavailable on this platform");
	engine::test::MarkTestSkipped();
#endif
}

TEST_CASE("crash handler: a crash writes a complete file, headless")
{
// Not in a Windows sanitizer build: AddressSanitizer takes the child's crash and ends it with exit code 1 before our
// handler runs.
#if CRASH_TESTS_RUN && PLATFORM_IS_WINDOWS && !defined(PRISMLAB_SANITIZE_BUILD)
	SUBCASE("bad pointer")
	{
		CheckCrash("prismlab_crash_access", "access", EXIT_CODE_ACCESS_VIOLATION);
	}

	SUBCASE("integer division by zero")
	{
		CheckCrash("prismlab_crash_divide", "divide", EXIT_CODE_DIVIDE_BY_ZERO);
	}

	SUBCASE("abort")
	{
		CheckCrash("prismlab_crash_abort", "abort", EXIT_CODE_ABORT);
	}

	SUBCASE("stack overflow")
	{
		CheckCrash("prismlab_crash_stack", "stack", EXIT_CODE_STACK_OVERFLOW);
	}

	SUBCASE("on another thread")
	{
		CheckCrash("prismlab_crash_thread", "thread", EXIT_CODE_ACCESS_VIOLATION);
	}
#elif CRASH_TESTS_RUN && !PLATFORM_IS_WINDOWS
	SUBCASE("bad pointer")
	{
		CheckCrash("prismlab_crash_access", "access", SIGSEGV, "SIGSEGV");
	}

	SUBCASE("integer division by zero")
	{
		CheckCrash("prismlab_crash_divide", "divide", SIGFPE, "SIGFPE");
	}

	SUBCASE("abort")
	{
		CheckCrash("prismlab_crash_abort", "abort", SIGABRT, "SIGABRT");
	}

	SUBCASE("stack overflow")
	{
		CheckCrash("prismlab_crash_stack", "stack", SIGSEGV, "SIGSEGV");
	}

	SUBCASE("on another thread")
	{
		CheckCrash("prismlab_crash_thread", "thread", SIGSEGV, "SIGSEGV");
	}

	SUBCASE("breakpoint")
	{
		CheckCrash("prismlab_crash_trap", "trap", SIGTRAP, "SIGTRAP");
	}
#else
	MESSAGE("skipped: crash handler tests are unavailable on this platform or sanitizer build");
	engine::test::MarkTestSkipped();
#endif
}
