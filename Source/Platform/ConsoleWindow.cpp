// Source/Platform/ConsoleWindow.cpp

#include "Platform/ConsoleWindow.h"

#include "Platform/PlatformConfig.h"

#if PLATFORM_IS_WINDOWS
#include <cstdio>

#include <windows.h>
#include <io.h>

#include "Core/Log.h"

namespace
{
	constexpr DWORD CONSOLE_PROCESS_CAPACITY = 2; // enough to tell "ours alone" from "shared"

	void SendConsoleStreamToNull(std::FILE* stream, const char* mode)
	{
		const int descriptor = _fileno(stream);

		if (descriptor < 0)
		{
			return; // the program was started without this stream
		}

		if (_isatty(descriptor) != 0)
		{
			MARK_UNUSED(std::freopen("NUL", mode, stream));
		}
	}

	void SetStreamHandleProtection(std::FILE* stream, DWORD protection)
	{
		const int descriptor = _fileno(stream);

		if (descriptor >= 0)
		{
			const HANDLE handle = reinterpret_cast<HANDLE>(_get_osfhandle(descriptor));
			SetHandleInformation(handle, HANDLE_FLAG_PROTECT_FROM_CLOSE, protection);
		}
	}

	// Lets go of the console: what went there goes to NUL afterwards.
	void ReleaseConsole()
	{
		SendConsoleStreamToNull(stdin, "r");
		SendConsoleStreamToNull(stdout, "w");
		SendConsoleStreamToNull(stderr, "w");

		// FreeConsole closes the first three handles by their numbers, which the streams above have taken over. Without the
		// protection the C runtime would keep closed handles, and the next file to get such a number would receive our output.
		std::FILE* const streams[] = { stdin, stdout, stderr };

		for (std::FILE* const stream : streams)
		{
			SetStreamHandleProtection(stream, HANDLE_FLAG_PROTECT_FROM_CLOSE);
		}

		FreeConsole();

		for (std::FILE* const stream : streams)
		{
			SetStreamHandleProtection(stream, 0);
		}
	}

	// A stream the program was started without, or one that ReleaseConsole sent to NUL, prints to the console from now on. A
	// stream redirected to a file or a pipe stays as it is.
	void SendStreamToConsole(std::FILE* stream)
	{
		const int descriptor = _fileno(stream);

		const bool isMissingOrDevice = descriptor < 0 || _isatty(descriptor) != 0;

		if (isMissingOrDevice)
		{
			MARK_UNUSED(std::freopen("CONOUT$", "w", stream));
		}
	}

	// Closing a console ends every process in it, without a question about unsaved work: the window gets no close button.
	void RemoveConsoleCloseButton()
	{
		const HWND window = GetConsoleWindow();

		if (window != nullptr)
		{
			DeleteMenu(GetSystemMenu(window, FALSE), SC_CLOSE, MF_BYCOMMAND);
		}
	}
} // namespace
#endif

namespace platform
{
	void ReleaseOwnConsole()
	{
#if PLATFORM_IS_WINDOWS
		// A debugger may give the program a console of its own, and the developer reads the log there.
		if (IsDebuggerPresent())
		{
			return;
		}

		DWORD processIDs[CONSOLE_PROCESS_CAPACITY] = {};

		if (GetConsoleProcessList(processIDs, CONSOLE_PROCESS_CAPACITY) != 1)
		{
			return;
		}

		ReleaseConsole();
#endif
	}

	SystemConsole ReadSystemConsole()
	{
		SystemConsole console = {};
#if PLATFORM_IS_WINDOWS
		// none, or this process's own; a console shared with a shell belongs to that terminal
		DWORD processIDs[CONSOLE_PROCESS_CAPACITY] = {};
		const DWORD processCount = GetConsoleProcessList(processIDs, CONSOLE_PROCESS_CAPACITY);
		console.m_IsAvailable = processCount <= 1;
		console.m_IsShown = processCount == 1;
#endif

		return console;
	}

	bool ShowSystemConsole(SystemConsole& console)
	{
		const bool canShow = console.m_IsAvailable && !console.m_IsShown;

		if (!canShow)
		{
			return false;
		}

#if PLATFORM_IS_WINDOWS
		if (!AllocConsole())
		{
			CORE_LOG_WARNING("no console: error %lu", GetLastError());

			return false;
		}

		RemoveConsoleCloseButton();
		SetConsoleOutputCP(CP_UTF8);
		SendStreamToConsole(stdout);
		SendStreamToConsole(stderr);
		console.m_IsShown = true;
#endif

		return console.m_IsShown;
	}

	bool HideSystemConsole(SystemConsole& console)
	{
		const bool canHide = console.m_IsAvailable && console.m_IsShown;

		if (!canHide)
		{
			return false;
		}

#if PLATFORM_IS_WINDOWS
		ReleaseConsole();
		console.m_IsShown = false;
#endif

		return !console.m_IsShown;
	}
} // namespace platform
