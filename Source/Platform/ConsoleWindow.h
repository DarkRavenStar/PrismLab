// Source/Platform/ConsoleWindow.h
// The console window Windows opens beside a program that is started by a double-click.
//
// Why:
//   - Closing that window ends the process at once.
//   - So a program with a window of its own never gets to ask about unsaved changes.
//   - The program can open one again when its user asks for it (SystemConsole).
//
// USAGE: platform::ReleaseOwnConsole();   // first thing in main() of a program with a window, before any other thread runs
//        platform::SystemConsole console = platform::ReadSystemConsole();   // right after it
//        if (!platform::ShowSystemConsole(console)) { ... }

#pragma once

namespace platform
{
	// Closes the console when this process is the only one using it; what is printed afterwards goes nowhere. A console shared
	// with a shell or a test runner stays, with all output, and so does every console while a debugger is attached. Streams
	// redirected to a file or a pipe keep working. Does nothing on other systems.
	void ReleaseOwnConsole();

	// The console window a program can open and close while it runs. Windows has one; other systems show none.
	struct SystemConsole
	{
		bool m_IsAvailable = false; // false as well when the console is the terminal the program was started from
		bool m_IsShown = false;
	};

	// What this process has now.
	[[nodiscard]] SystemConsole ReadSystemConsole();

	// Opens a console window and prints into it; streams redirected to a file or a pipe stay as they are. Closing a console
	// ends its processes: the classic console window gets no close button, a terminal app that hosts it keeps its own. False
	// when there is none to open.
	[[nodiscard]] bool ShowSystemConsole(SystemConsole& console);

	// Closes the console; what is printed afterwards goes nowhere. False when none is shown.
	[[nodiscard]] bool HideSystemConsole(SystemConsole& console);
} // namespace platform
