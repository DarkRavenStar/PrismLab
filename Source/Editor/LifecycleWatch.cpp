// Source/Editor/LifecycleWatch.cpp
// The SDL event watch of the lifecycle saves (see LifecycleWatch.h).

#include "Editor/LifecycleWatch.h"

#if defined(_WIN32)
#include <windows.h>
#endif

#include "SDL3/SDL.h"

#include "Core/Log.h"

namespace
{
	// The longest a reporting thread waits for the main thread's save. It holds SDL's event lock meanwhile, so the wait has
	// to end: a main thread that sends an event of its own stops at that lock until the wait is over.
	constexpr Sint32 SAVE_WAIT_MILLISECONDS = 2000;

	// Runs on the main thread, from SDL's event pump.
	void SDLCALL SaveQueuedEvent(void* userData)
	{
		editor_host::LifecycleWatch& watch = *static_cast<editor_host::LifecycleWatch*>(userData);
		const editor::LifecycleEvent lifecycleEvent = watch.m_PendingEvent.exchange(editor::LifecycleEvent::OTHER);

		if (lifecycleEvent == editor::LifecycleEvent::OTHER)
		{
			return; // an earlier run of this wrote it
		}

		watch.m_Save(lifecycleEvent, watch.m_UserData);
		SDL_SignalSemaphore(watch.m_Saved);
	}

	// Queues the save for the main thread and waits, so that it is written before the system is told the app is ready to be
	// suspended. A save that the wait gives up on stays queued.
	void SaveFromAnotherThread(editor_host::LifecycleWatch& watch, editor::LifecycleEvent lifecycleEvent)
	{
		// the signal of a save that an earlier wait gave up on
		while (SDL_TryWaitSemaphore(watch.m_Saved))
		{
		}

		watch.m_PendingEvent = lifecycleEvent;

		if (!SDL_RunOnMainThread(SaveQueuedEvent, &watch, false))
		{
			CORE_LOG_ERROR("lifecycle save not queued: %s", SDL_GetError());

			return;
		}

		if (!SDL_WaitSemaphoreTimeout(watch.m_Saved, SAVE_WAIT_MILLISECONDS))
		{
			CORE_LOG_WARNING("lifecycle save still waiting for the main thread");
		}
	}

	// A quit that no closed window asked for comes from the system (SIGTERM): the process is ended a moment later, whatever
	// the editor asks its user. SDL reports the closed window right before its quit.
	editor::LifecycleEvent ClassifyReportedEvent(editor_host::LifecycleWatch& watch, u32 sdlEventType)
	{
		const bool isWindowCloseRequested = sdlEventType == SDL_EVENT_WINDOW_CLOSE_REQUESTED;
		const bool wasWindowCloseRequested = watch.m_IsWindowCloseRequested.exchange(isWindowCloseRequested);

		if (sdlEventType == SDL_EVENT_QUIT && !wasWindowCloseRequested)
		{
			return editor::LifecycleEvent::TERMINATING;
		}

		return editor_host::ClassifyLifecycleEvent(sdlEventType);
	}

	bool SDLCALL SaveWhenLifecycleEventIsReported(void* userData, SDL_Event* event)
	{
		editor_host::LifecycleWatch& watch = *static_cast<editor_host::LifecycleWatch*>(userData);
		const editor::LifecycleEvent lifecycleEvent = ClassifyReportedEvent(watch, event->type);
		const editor::LifecycleActions actions = editor::LifecycleActionsFor(lifecycleEvent, false);
		const bool hasSave = actions.m_Steps[0] != editor::LifecycleStep::NONE;

		if (!hasSave)
		{
			return true;
		}

		const bool isOnMainThread = SDL_IsMainThread();

		if (isOnMainThread)
		{
			watch.m_Save(lifecycleEvent, watch.m_UserData);
		}
		else
		{
			SaveFromAnotherThread(watch, lifecycleEvent);
		}

		return true;
	}

#if defined(_WIN32)
	// Windows asks each window whether the session may end (shutdown, restart, sign-out) and ends the process soon after the
	// answer. The question is sent to the window and not queued, so neither SDL nor its message hook reports it. Here it
	// becomes SDL's own event for an app that is about to be killed; the push calls the watch before it returns.
	LRESULT CALLBACK ReportSessionEnd(int code, WPARAM isFromThisThread, LPARAM parameter)
	{
		const CWPSTRUCT& sent = *reinterpret_cast<const CWPSTRUCT*>(parameter);

		if (code == HC_ACTION && sent.message == WM_QUERYENDSESSION)
		{
			SDL_Event event = {};
			event.type = SDL_EVENT_TERMINATING;
			MARK_UNUSED(SDL_PushEvent(&event));
		}

		return CallNextHookEx(nullptr, code, isFromThisThread, parameter);
	}
#endif
} // namespace

namespace editor_host
{
	editor::LifecycleEvent ClassifyLifecycleEvent(u32 sdlEventType)
	{
		switch (sdlEventType)
		{
			case SDL_EVENT_WILL_ENTER_BACKGROUND: return editor::LifecycleEvent::WILL_ENTER_BACKGROUND;

			case SDL_EVENT_DID_ENTER_BACKGROUND: return editor::LifecycleEvent::DID_ENTER_BACKGROUND;

			case SDL_EVENT_DID_ENTER_FOREGROUND: return editor::LifecycleEvent::DID_ENTER_FOREGROUND;

			case SDL_EVENT_TERMINATING: return editor::LifecycleEvent::TERMINATING;

			case SDL_EVENT_LOW_MEMORY: return editor::LifecycleEvent::LOW_MEMORY;

			default: return editor::LifecycleEvent::OTHER;
		}
	}

	bool StartLifecycleWatch(LifecycleWatch& watch, LifecycleSaveFunction save, void* userData)
	{
		watch.m_Save = save;
		watch.m_UserData = userData;
		watch.m_Saved = SDL_CreateSemaphore(0);

		if (watch.m_Saved == nullptr)
		{
			return false;
		}

#if defined(_WIN32)
		// for the windows of this thread alone, so no other program is hooked
		watch.m_SessionEndHook = SetWindowsHookExW(WH_CALLWNDPROC, ReportSessionEnd, nullptr, GetCurrentThreadId());

		if (watch.m_SessionEndHook == nullptr)
		{
			CORE_LOG_WARNING("no autosave when the Windows session ends: error %lu", GetLastError());
		}
#endif

		return SDL_AddEventWatch(SaveWhenLifecycleEventIsReported, &watch);
	}

	void StopLifecycleWatch(LifecycleWatch& watch)
	{
#if defined(_WIN32)
		if (watch.m_SessionEndHook != nullptr)
		{
			UnhookWindowsHookEx(static_cast<HHOOK>(watch.m_SessionEndHook));
			watch.m_SessionEndHook = nullptr;
		}
#endif

		// returns once a report that is being handled is done with the watch
		SDL_RemoveEventWatch(SaveWhenLifecycleEventIsReported, &watch);

		// only then: on Android the pump blocks while the app is paused, and its reports never queue anything
		if (watch.m_PendingEvent != editor::LifecycleEvent::OTHER)
		{
			SDL_PumpEvents();
		}

		SDL_DestroySemaphore(watch.m_Saved);
		watch.m_Saved = nullptr;
	}
} // namespace editor_host
