// Source/Editor/Tests/LifecycleChild.cpp
// A program with a console of its own and a lifecycle watch.
//
// How it works:
//   - Tests/LifecycleWatchTests.cpp starts it (Windows only).
//   - This program makes its console send what a terminal sends the programs started from it.
//   - This program ends with EXIT_SAVED from the watch's save.
//   - A program that Windows ends without a save has the exit code Windows gives it.
//
// Usage:
//   PrismLabEditorLifecycleChild <close | interrupt>
//   - close: the window of the console is closed.
//   - interrupt: Ctrl+C.

#include <string_view>

#include <windows.h>

#include "SDL3/SDL.h"

#include "Core/BasicTypes.h"
#include "Editor/LifecycleWatch.h"

namespace
{
	constexpr UINT EXIT_SAVED = 0;
	constexpr int EXIT_BAD_ARGUMENTS = 40;
	constexpr int EXIT_NOT_STARTED = 41;
	constexpr int EXIT_NOT_SENT = 42;
	constexpr int EXIT_NOT_SAVED = 43;
	constexpr u64 SAVE_WAIT_MILLISECONDS = 20 * 1000; // longer than Windows gives a closed console

	void EndAsSaved(editor::LifecycleEvent event, void* userData)
	{
		MARK_UNUSED(event);
		MARK_UNUSED(userData);
		// at once: an exit would wait for the thread that waits for this save
		TerminateProcess(GetCurrentProcess(), EXIT_SAVED);
	}

	// Only into a console of this process alone: the event reaches every program in it.
	bool SendToOwnConsole(std::string_view mode)
	{
		DWORD processIDs[2] = {};

		if (GetConsoleProcessList(processIDs, 2) != 1)
		{
			return false;
		}

		if (mode == "close")
		{
			const HWND window = GetConsoleWindow();

			return window != nullptr && PostMessageW(window, WM_CLOSE, 0, 0) != FALSE;
		}

		// a parent that ignores Ctrl+C hands that on to its children
		SetConsoleCtrlHandler(nullptr, FALSE);

		return GenerateConsoleCtrlEvent(CTRL_C_EVENT, 0) != FALSE;
	}
} // namespace

int main(int argumentCount, char** argumentValues)
{
	if (argumentCount != 2)
	{
		return EXIT_BAD_ARGUMENTS;
	}

	// the order of the editor: SDL takes Ctrl+C as a quit first, the watch comes after
	if (!SDL_InitSubSystem(SDL_INIT_EVENTS))
	{
		return EXIT_NOT_STARTED;
	}

	editor_host::LifecycleWatch watch;

	if (!editor_host::StartLifecycleWatch(watch, EndAsSaved, nullptr))
	{
		return EXIT_NOT_STARTED;
	}

	if (!SendToOwnConsole(argumentValues[1]))
	{
		return EXIT_NOT_SENT;
	}

	const u64 end = SDL_GetTicks() + SAVE_WAIT_MILLISECONDS;

	// the frame loop of the main thread
	while (SDL_GetTicks() < end)
	{
		SDL_PumpEvents();
		SDL_Delay(1);
	}

	return EXIT_NOT_SAVED;
}
