// Source/Editor/LifecycleWatch.cpp
// The SDL event watch of the lifecycle saves (see LifecycleWatch.h).

#include "Editor/LifecycleWatch.h"

#include "Platform/PlatformConfig.h" // IWYU pragma: keep, PLATFORM_IS_LINUX

#if defined(_WIN32)
#include <windows.h>
#elif PLATFORM_IS_LINUX
#include <signal.h>
#endif

#include "SDL3/SDL.h"

#include "Core/Log.h"

namespace
{
	// The longest a reporting thread waits for the main thread's save. It holds SDL's event lock meanwhile, so the wait has
	// to end: a main thread that sends an event of its own stops at that lock until the wait is over.
	constexpr Sint32 SAVE_WAIT_MILLISECONDS = 2000;
	// The process ends as soon as a report of its end returns, and Windows gives a closed console 5 seconds.
	constexpr Sint32 TERMINATING_SAVE_WAIT_MILLISECONDS = 4500;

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

		const bool isEnding = lifecycleEvent == editor::LifecycleEvent::TERMINATING;
		const Sint32 waitMilliseconds = isEnding ? TERMINATING_SAVE_WAIT_MILLISECONDS : SAVE_WAIT_MILLISECONDS;

		if (!SDL_WaitSemaphoreTimeout(watch.m_Saved, waitMilliseconds))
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

	// The window of the shell that started the editor is closed: Windows calls this on a thread of its own and ends the process
	// when it returns, or about five seconds later.
	BOOL WINAPI ReportConsoleClosed(DWORD controlType)
	{
		if (controlType == CTRL_CLOSE_EVENT)
		{
			MARK_UNUSED(editor_host::AnswerConsoleControl(controlType));
		}

		return FALSE; // the next handler of the process decides, as without this one
	}

	// The same for a console the editor opened itself.
	BOOL WINAPI HandleConsoleControl(DWORD controlType)
	{
		return editor_host::AnswerConsoleControl(controlType) ? TRUE : FALSE;
	}

	void RemoveConsoleHandler(editor_host::LifecycleWatch& watch)
	{
		if (watch.m_ConsoleHandler == nullptr)
		{
			return;
		}

		// fails for a handler that Windows forgot with its console, which leaves nothing to remove
		SetConsoleCtrlHandler(reinterpret_cast<PHANDLER_ROUTINE>(watch.m_ConsoleHandler), FALSE);
		watch.m_ConsoleHandler = nullptr;
	}
#elif PLATFORM_IS_LINUX
	// The terminal that started the program is closed. SDL turns SIGTERM into a quit and leaves SIGHUP alone, which would end
	// the process at once.
	void ReportHangupAsTermination(int signalNumber)
	{
		MARK_UNUSED(signalNumber);
		MARK_UNUSED(raise(SIGTERM));
	}

	// `from` is replaced by `to`; any other handler stays: `nohup` starts a program with SIGHUP ignored.
	void ReplaceHangupHandler(void (*from)(int), void (*to)(int))
	{
		struct sigaction action = {};
		const bool isRead = sigaction(SIGHUP, nullptr, &action) == 0;

		if (isRead && action.sa_handler == from)
		{
			action.sa_handler = to;
			MARK_UNUSED(sigaction(SIGHUP, &action, nullptr));
		}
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

		if (SetConsoleCtrlHandler(ReportConsoleClosed, TRUE) != FALSE)
		{
			watch.m_ConsoleHandler = reinterpret_cast<void*>(ReportConsoleClosed);
		}
		else
		{
			CORE_LOG_WARNING("no autosave when the window of the shell closes: error %lu", GetLastError());
		}
#elif PLATFORM_IS_LINUX
		ReplaceHangupHandler(SIG_DFL, ReportHangupAsTermination);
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

		RemoveConsoleHandler(watch);
#elif PLATFORM_IS_LINUX
		ReplaceHangupHandler(ReportHangupAsTermination, SIG_DFL);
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

#if defined(_WIN32)
	bool AnswerConsoleControl(u32 controlType)
	{
		const bool isInterrupt = controlType == CTRL_C_EVENT || controlType == CTRL_BREAK_EVENT;

		if (isInterrupt)
		{
			return true;
		}

		// the console goes and takes the process with it: the save of a session end
		SDL_Event event = {};
		event.type = SDL_EVENT_TERMINATING;
		MARK_UNUSED(SDL_PushEvent(&event));

		return false;
	}
#endif

	void GuardSystemConsole(LifecycleWatch& watch)
	{
#if defined(_WIN32)
		RemoveConsoleHandler(watch); // one answer for each console: the shell's handler would save a second time

		if (SetConsoleCtrlHandler(HandleConsoleControl, TRUE) != FALSE)
		{
			watch.m_ConsoleHandler = reinterpret_cast<void*>(HandleConsoleControl);
		}
		else
		{
			CORE_LOG_WARNING("no autosave when the console is closed: error %lu", GetLastError());
		}
#else
		MARK_UNUSED(watch);
#endif
	}
} // namespace editor_host
