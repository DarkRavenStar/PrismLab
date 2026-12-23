// Source/Editor/Tests/LifecycleWatchTests.cpp
// The saves made for SDL's lifecycle events (Editor/LifecycleWatch.h), without a window. A pushed event reaches the event
// watches as a reported one does. SDL never queues a reported one, so these tests count only what the watch saves.

#include <array>
#include <atomic>
#include <filesystem>
#include <string>
#include <thread>

#include "Platform/PlatformConfig.h"

#if defined(_WIN32)
#include <windows.h>
#elif PLATFORM_IS_LINUX
#include <signal.h>
#endif

#include "SDL3/SDL.h"
#include "doctest/doctest.h"

#include "Editor/LifecycleWatch.h"

namespace
{
	constexpr std::array<u32, 4> SAVING_EVENTS =
	{
		SDL_EVENT_WILL_ENTER_BACKGROUND,
		SDL_EVENT_DID_ENTER_BACKGROUND,
		SDL_EVENT_TERMINATING,
		SDL_EVENT_LOW_MEMORY,
	};

	struct SaveRecord
	{
		std::atomic<u32> m_SaveCount = 0;
		std::atomic<u32> m_SavesOffTheMainThread = 0;
	};

	void RecordSave(editor::LifecycleEvent event, void* userData)
	{
		MARK_UNUSED(event);
		SaveRecord& record = *static_cast<SaveRecord*>(userData);
		const bool isOnMainThread = SDL_IsMainThread();

		if (!isOnMainThread)
		{
			++record.m_SavesOffTheMainThread;
		}

		++record.m_SaveCount;
	}

	// SDL's event queue with a lifecycle watch on it; the test's thread is the main thread.
	struct WatchedEvents
	{
		SaveRecord m_Record;
		editor_host::LifecycleWatch m_Watch;

		WatchedEvents()
		{
			REQUIRE(SDL_InitSubSystem(SDL_INIT_EVENTS));
			REQUIRE(editor_host::StartLifecycleWatch(m_Watch, RecordSave, &m_Record));
		}

		~WatchedEvents()
		{
			editor_host::StopLifecycleWatch(m_Watch);
			SDL_QuitSubSystem(SDL_INIT_EVENTS);
		}

		WatchedEvents(const WatchedEvents&) = delete;
		WatchedEvents& operator=(const WatchedEvents&) = delete;
	};

	void PushEvent(u32 type)
	{
		SDL_Event event = {};
		event.type = type;
		MARK_UNUSED(SDL_PushEvent(&event));
	}

#if defined(_WIN32)
	constexpr DWORD CHILD_TIMEOUT_MILLISECONDS = 60 * 1000;

	// Starts prismlab_editor_lifecycle_child with a hidden console of its own, on a desktop of its own, so that nothing of it is
	// on the user's screen. Returns its exit code: 0 is from its save (LifecycleChild.cpp).
	DWORD RunLifecycleChild(const std::wstring& mode)
	{
		std::wstring commandLine = L"\"" + std::filesystem::path(PRISMLAB_LIFECYCLE_CHILD_PATH).wstring() + L"\" " + mode;
		std::wstring desktopName = L"prismlab_lifecycle_test_" + std::to_wstring(GetCurrentProcessId());
		const HDESK desktop = CreateDesktopW(desktopName.c_str(), nullptr, nullptr, 0, GENERIC_ALL, nullptr);
		REQUIRE(desktop != nullptr);
		STARTUPINFOW startup = {};
		startup.cb = sizeof(startup);
		startup.lpDesktop = desktopName.data();
		startup.dwFlags = STARTF_USESHOWWINDOW;
		startup.wShowWindow = SW_HIDE; // also keeps Windows from handing the console to a terminal app
		PROCESS_INFORMATION process = {};
		const BOOL isStarted = CreateProcessW
		(
			nullptr,
			commandLine.data(),
			nullptr,
			nullptr,
			FALSE,
			CREATE_NEW_CONSOLE,
			nullptr,
			nullptr,
			&startup,
			&process
		);

		REQUIRE(isStarted);
		const DWORD waitResult = WaitForSingleObject(process.hProcess, CHILD_TIMEOUT_MILLISECONDS);
		DWORD exitCode = 0;
		GetExitCodeProcess(process.hProcess, &exitCode);
		TerminateProcess(process.hProcess, 1); // does nothing to a process that ended
		CloseHandle(process.hThread);
		CloseHandle(process.hProcess);
		CloseDesktop(desktop);
		CHECK(waitResult == WAIT_OBJECT_0);

		return exitCode;
	}
#endif
} // namespace

TEST_CASE("a lifecycle event on the main thread saves before the push returns")
{
	WatchedEvents events;

	for (const u32 type : SAVING_EVENTS)
	{
		PushEvent(type);
	}

	CHECK(events.m_Record.m_SaveCount == SAVING_EVENTS.size());

	// no warning of a kill: nothing is written
	PushEvent(SDL_EVENT_DID_ENTER_FOREGROUND);
	PushEvent(SDL_EVENT_USER);
	CHECK(events.m_Record.m_SaveCount == SAVING_EVENTS.size());
}

TEST_CASE("a lifecycle event of another thread is saved on the main thread before that thread goes on")
{
	WatchedEvents events;

	for (const u32 type : SAVING_EVENTS)
	{
		CAPTURE(type);
		const u32 savesBefore = events.m_Record.m_SaveCount;
		std::atomic<u32> savesWhenReturned = 0;
		std::atomic<bool> isReturned = false;
		std::thread reporter
		(
			[&]
			{
				PushEvent(type);
				savesWhenReturned = events.m_Record.m_SaveCount.load();
				isReturned = true;
			}
		);

		// the frame loop of the main thread
		while (!isReturned)
		{
			SDL_PumpEvents();
			SDL_Delay(1);
		}

		reporter.join();
		CHECK(savesWhenReturned == savesBefore + 1);
	}

	CHECK(events.m_Record.m_SavesOffTheMainThread == 0);
}

TEST_CASE("a lifecycle event of another thread is kept while the main thread is busy")
{
	WatchedEvents events;
	std::thread reporter([] { PushEvent(SDL_EVENT_WILL_ENTER_BACKGROUND); });

	// an event of the main thread's own waits for SDL's event lock, which the reporting thread holds: neither may hang
	SDL_Delay(20);
	PushEvent(SDL_EVENT_USER);
	reporter.join();
	SDL_PumpEvents();

	CHECK(events.m_Record.m_SaveCount == 1);
	CHECK(events.m_Record.m_SavesOffTheMainThread == 0);
}

TEST_CASE("a quit that no closed window asked for saves at once")
{
	WatchedEvents events;

	// SIGTERM: the system ends the process a moment later, whatever the editor asks its user
	PushEvent(SDL_EVENT_QUIT);
	CHECK(events.m_Record.m_SaveCount == 1);

	// a closed window: the editor asks about unsaved changes, and nothing warns of a kill
	PushEvent(SDL_EVENT_WINDOW_CLOSE_REQUESTED);
	PushEvent(SDL_EVENT_QUIT);
	CHECK(events.m_Record.m_SaveCount == 1);

	PushEvent(SDL_EVENT_QUIT);
	CHECK(events.m_Record.m_SaveCount == 2);
	CHECK(events.m_Record.m_SavesOffTheMainThread == 0);
}

#if PLATFORM_IS_LINUX
TEST_CASE("a closed terminal is reported as a quit of the system and saves")
{
	// a run under nohup ignores the signal, and the watch leaves that as it is
	struct sigaction before = {};
	struct sigaction ordinary = {};
	ordinary.sa_handler = SIG_DFL;
	REQUIRE(sigaction(SIGHUP, &ordinary, &before) == 0);
	// doctest handles SIGTERM while a test runs, and SDL takes only a signal nobody handles, as in the editor
	REQUIRE(sigaction(SIGTERM, &ordinary, nullptr) == 0);

	WatchedEvents events;
	struct sigaction hangup = {};
	REQUIRE(sigaction(SIGHUP, nullptr, &hangup) == 0);
	REQUIRE(hangup.sa_handler != SIG_DFL); // else the next line ends this program, as it ends the editor
	REQUIRE(raise(SIGHUP) == 0);
	SDL_PumpEvents();
	CHECK(events.m_Record.m_SaveCount == 1);
}
#endif

#if defined(_WIN32)
TEST_CASE("the closed window of the shell saves before the process ends")
{
	WatchedEvents events;
	const PHANDLER_ROUTINE handler = reinterpret_cast<PHANDLER_ROUTINE>(events.m_Watch.m_ConsoleHandler);
	REQUIRE(handler != nullptr);

	// Windows calls the handler on a thread of its own.
	std::atomic<u32> savesWhenReturned = 0;
	std::atomic<bool> isReturned = false;
	std::thread closing
	(
		[&]
		{
			handler(CTRL_C_EVENT); // SDL reports this one itself
			handler(CTRL_CLOSE_EVENT);
			savesWhenReturned = events.m_Record.m_SaveCount.load();
			isReturned = true;
		}
	);

	while (!isReturned)
	{
		SDL_PumpEvents();
		SDL_Delay(1);
	}

	closing.join();
	CHECK(savesWhenReturned == 1);
	CHECK(events.m_Record.m_SavesOffTheMainThread == 0);

	// Windows knows it: only a handler that is installed can be taken away.
	CHECK(SetConsoleCtrlHandler(handler, FALSE) != FALSE);
}

TEST_CASE("the end of the Windows session saves before the system is answered")
{
	WatchedEvents events;
	// never shown: Windows asks every top-level window of the process, shown or not
	const HWND window = CreateWindowExW
	(
		0,
		L"STATIC",
		L"PrismLab session end test",
		WS_OVERLAPPED,
		0,
		0,
		1,
		1,
		nullptr,
		nullptr,
		nullptr,
		nullptr
	);

	REQUIRE(window != nullptr);

	const LRESULT canEnd = SendMessageW(window, WM_QUERYENDSESSION, 0, ENDSESSION_LOGOFF);
	CHECK(canEnd == TRUE);
	CHECK(events.m_Record.m_SaveCount == 1);
	CHECK(events.m_Record.m_SavesOffTheMainThread == 0);

	MARK_UNUSED(SendMessageW(window, WM_NULL, 0, 0));
	CHECK(events.m_Record.m_SaveCount == 1);
	DestroyWindow(window);
}

TEST_CASE("closing a console the editor opened saves before Windows ends the process")
{
	WatchedEvents events;
	bool isCloseTaken = true;
	std::atomic<bool> isReturned = false;
	u32 savesWhenReturned = 0;

	// Ctrl+C in that console must not end the editor without a question
	CHECK(editor_host::AnswerConsoleControl(CTRL_C_EVENT));
	CHECK(editor_host::AnswerConsoleControl(CTRL_BREAK_EVENT));
	CHECK(events.m_Record.m_SaveCount == 0);

	// Windows reports a closed console on a thread of its own
	std::thread reporter
	(
		[&]
		{
			isCloseTaken = editor_host::AnswerConsoleControl(CTRL_CLOSE_EVENT);
			savesWhenReturned = events.m_Record.m_SaveCount.load();
			isReturned = true;
		}
	);

	while (!isReturned)
	{
		SDL_PumpEvents();
		SDL_Delay(1);
	}

	reporter.join();
	CHECK_FALSE(isCloseTaken);
	CHECK(savesWhenReturned == 1);
	CHECK(events.m_Record.m_SavesOffTheMainThread == 0);
}

TEST_CASE("a console the editor opens is answered once, and by nobody after the watch stops")
{
	PHANDLER_ROUTINE openedHandler = nullptr;

	{
		WatchedEvents events;
		const PHANDLER_ROUTINE shellHandler = reinterpret_cast<PHANDLER_ROUTINE>(events.m_Watch.m_ConsoleHandler);
		REQUIRE(shellHandler != nullptr);

		// opened, closed and opened again
		editor_host::GuardSystemConsole(events.m_Watch);
		editor_host::GuardSystemConsole(events.m_Watch);
		openedHandler = reinterpret_cast<PHANDLER_ROUTINE>(events.m_Watch.m_ConsoleHandler);
		REQUIRE(openedHandler != nullptr);
		CHECK(openedHandler != shellHandler);

		// Windows no longer knows it, so there is nothing to take away.
		CHECK(SetConsoleCtrlHandler(shellHandler, FALSE) == FALSE);
	}

	// A handler that is left would answer Ctrl+C, and send an event to an SDL that has ended.
	CHECK(SetConsoleCtrlHandler(openedHandler, FALSE) == FALSE);
}

TEST_CASE("closing the console waits for a main thread that is busy with a long load")
{
	// longer than other reports wait, shorter than the 5 seconds Windows gives a closed console
	constexpr u32 BUSY_MILLISECONDS = 2600;
	WatchedEvents events;
	std::atomic<bool> isReturned = false;
	u32 savesWhenReturned = 0;
	std::thread reporter
	(
		[&]
		{
			MARK_UNUSED(editor_host::AnswerConsoleControl(CTRL_CLOSE_EVENT));
			savesWhenReturned = events.m_Record.m_SaveCount.load();
			isReturned = true;
		}
	);

	SDL_Delay(BUSY_MILLISECONDS);

	while (!isReturned)
	{
		SDL_PumpEvents();
		SDL_Delay(1);
	}

	reporter.join();
	CHECK(savesWhenReturned == 1);
}

TEST_CASE("closing the terminal the program was started from saves before Windows ends it")
{
	CHECK(RunLifecycleChild(L"close") == 0);
}

TEST_CASE("Ctrl+C in the terminal the program was started from is still a quit")
{
	CHECK(RunLifecycleChild(L"interrupt") == 0);
}
#endif
