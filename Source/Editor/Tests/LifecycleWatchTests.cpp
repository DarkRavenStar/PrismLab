// Source/Editor/Tests/LifecycleWatchTests.cpp
// The saves made for SDL's lifecycle events (Editor/LifecycleWatch.h), without a window. A pushed event reaches the event
// watches as a reported one does. SDL never queues a reported one, so these tests count only what the watch saves.

#include <array>
#include <atomic>
#include <thread>

#if defined(_WIN32)
#include <windows.h>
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

#if defined(_WIN32)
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
#endif
