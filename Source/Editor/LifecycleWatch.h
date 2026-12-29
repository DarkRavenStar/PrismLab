// Source/Editor/LifecycleWatch.h
// Saves when SDL reports a lifecycle event that says the app may be killed.
//
// Threads:
//   - SDL does not queue these events: it only calls the event watches, on the thread that reports them.
//   - That is the main thread on Android and iOS, and the ArkTS thread on OpenHarmony/HarmonyOS.
//   - SDL_PollEvent never returns them, so the save has to be made from the watch.
//
// Where the save runs:
//   - The save runs on the main thread, which owns the document.
//   - A report from another thread queues it there and waits for it.
//
// Desktop:
//   - The system ends the process at a shutdown or sign-out, too.
//   - Windows asks the windows first, others send SIGTERM, which SDL reports as a quit.
//   - The watch saves for both.
//   - On Windows it also saves when the window of the shell that started the editor is closed.
//
// Who calls it: EditorHostFrameLoop.cpp.
// Tests: Tests/LifecycleWatchTests.cpp.

#pragma once

#include <atomic>

#include "Core/BasicTypes.h"
#include "Editor/LifecycleActions.h"

struct SDL_Semaphore;

namespace editor_host
{
	// Writes what must not be lost when the app is killed. Called on the main thread, which owns the document.
	using LifecycleSaveFunction = void (*)(editor::LifecycleEvent event, void* userData);

	struct LifecycleWatch
	{
		LifecycleSaveFunction m_Save = nullptr;
		void* m_UserData = nullptr;
		// the handover of a report from another thread
		SDL_Semaphore* m_Saved = nullptr;
		std::atomic<editor::LifecycleEvent> m_PendingEvent = editor::LifecycleEvent::OTHER; // OTHER: nothing is queued
		// The last event SDL reported asked to close a window: the quit that follows is the user's.
		std::atomic<bool> m_IsWindowCloseRequested = false;
#if defined(_WIN32)
		void* m_SessionEndHook = nullptr; // HHOOK
		void* m_ConsoleHandler = nullptr; // PHANDLER_ROUTINE: the one that is installed
#endif
	};

	// The host's event for an SDL event type; OTHER for every type that is no lifecycle event.
	[[nodiscard]] editor::LifecycleEvent ClassifyLifecycleEvent(u32 sdlEventType);

	// Calls `save` for the events that warn of a kill. `watch` keeps its address until StopLifecycleWatch.
	[[nodiscard]] bool StartLifecycleWatch(LifecycleWatch& watch, LifecycleSaveFunction save, void* userData);

	// On the main thread. A save that is still queued runs before this returns.
	void StopLifecycleWatch(LifecycleWatch& watch);

#if defined(_WIN32)
	// The answer to a control event of a console this program opened (platform::ShowSystemConsole): Ctrl+C and Ctrl+Break are
	// taken and do nothing; for every other event, a closed window among them, the lifecycle watch saves and Windows ends the
	// process. Returns whether the event was taken.
	[[nodiscard]] bool AnswerConsoleControl(u32 controlType);
#endif

	// Answers the control events of an opened console that way until StopLifecycleWatch. Call after each one that is opened:
	// Windows forgets the answer with the console. Does nothing on other systems.
	void GuardSystemConsole(LifecycleWatch& watch);
} // namespace editor_host
