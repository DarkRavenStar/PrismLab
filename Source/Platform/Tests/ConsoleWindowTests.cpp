// Source/Platform/Tests/ConsoleWindowTests.cpp
// Starts engine_platform_console_child with a hidden console of its own, as a double-click in Explorer would (Windows only).
// The child runs on a desktop of its own, so a console it opens is never on the user's screen.

#include "Platform/PlatformConfig.h"

#if PLATFORM_IS_WINDOWS
#include <filesystem>
#include <string>

#include <windows.h>

#include "doctest/doctest.h"

#include "TestFolders.h"

namespace
{
	constexpr DWORD CONSOLE_CHILD_TIMEOUT_MILLISECONDS = 60 * 1000;

	// The exit code of the child (the codes are in ConsoleChild.cpp).
	DWORD RunConsoleChild(const std::wstring& mode)
	{
		const std::filesystem::path folder = platform_test::MakeUniqueTemporaryFolder("console_window");
		std::filesystem::create_directories(folder);
		std::wstring commandLine = L"\"" + std::filesystem::path(ENGINE_CONSOLE_CHILD_PATH).wstring() + L"\" " + mode +
			L" \"" +
			folder.wstring() + L"\"";
		std::wstring desktopName = L"engine_console_test_" + std::to_wstring(GetCurrentProcessId());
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
		const DWORD waitResult = WaitForSingleObject(process.hProcess, CONSOLE_CHILD_TIMEOUT_MILLISECONDS);
		DWORD exitCode = 0;
		GetExitCodeProcess(process.hProcess, &exitCode);
		TerminateProcess(process.hProcess, 1); // does nothing to a process that ended
		CloseHandle(process.hThread);
		CloseHandle(process.hProcess);
		CloseDesktop(desktop);
		std::error_code error;
		std::filesystem::remove_all(folder, error);
		CHECK(waitResult == WAIT_OBJECT_0);

		return exitCode;
	}
} // namespace

TEST_CASE("AReleasedConsoleLeavesNoHandleThatAFileCouldTakeOver")
{
	CHECK(RunConsoleChild(L"release") == 0);
}

TEST_CASE("ASystemConsoleCanBeShownAndHiddenAgain")
{
	CHECK(RunConsoleChild(L"toggle") == 0);
}

TEST_CASE("AStreamRedirectedToAFileKeepsGoingThereWithASystemConsole")
{
	CHECK(RunConsoleChild(L"redirected") == 0);
}

TEST_CASE("TheConsoleOfTheTerminalIsNeitherShownNorHidden")
{
	CHECK(RunConsoleChild(L"terminal") == 0);
}
#endif
