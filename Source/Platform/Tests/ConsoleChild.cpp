// Source/Platform/Tests/ConsoleChild.cpp
// A small program with a console of its own; Tests/ConsoleWindowTests.cpp starts it (Windows only).
//
// Modes:
//   - release: lets go of the console, creates files as an editor would, prints.
//     It checks that no file received the printed text.
//   - toggle: lets go of the console, opens and closes a system console twice and reads back what was printed into it.
//   - terminal: starts `shared` in its console.
//   - shared: a console shared with another process is neither shown nor hidden.
//   - redirected: stdout sent to a file keeps going there while a system console is shown and after it is closed.
//
// Usage:
//   EnginePlatformConsoleChild <release | toggle | redirected | terminal | shared> <output folder>

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <string_view>
#include <vector>

#include <windows.h>

#include "Core/BasicTypes.h"
#include "Core/Log.h"
#include "Platform/ConsoleWindow.h"
#include "Platform/ProcessArguments.h"

namespace
{
	constexpr int EXIT_CLEAN = 0;
	constexpr int EXIT_BAD_ARGUMENTS = 40;
	constexpr int EXIT_CONSOLE_IS_LEFT = 41;
	constexpr int EXIT_FILE_NOT_CREATED = 42;
	constexpr int EXIT_FILE_HAS_OUR_OUTPUT = 43;
	constexpr int EXIT_NOT_AVAILABLE = 44;
	constexpr int EXIT_NOT_SHOWN = 45;
	constexpr int EXIT_PRINT_NOT_IN_CONSOLE = 46;
	constexpr int EXIT_NOT_HIDDEN = 47;
	constexpr int EXIT_SHARED_CONSOLE_TAKEN = 48;
	constexpr int EXIT_NOT_STARTED = 49;
	constexpr int EXIT_REDIRECT_LOST = 50;
	constexpr u32 FILE_COUNT = 16; // more than the handles a released console leaves free
	constexpr u32 TOGGLE_COUNT = 2; // the second round shows that the first left nothing behind
	constexpr u32 SCREEN_CHARACTERS = 4096; // more than the lines a round prints
	constexpr DWORD SHARED_TIMEOUT_MILLISECONDS = 30 * 1000;

	int CheckThatFilesStayEmpty(const std::filesystem::path& folder)
	{
		HANDLE files[FILE_COUNT] = {};

		for (u32 i = 0; i < FILE_COUNT; ++i)
		{
			const std::filesystem::path path = folder / std::to_wstring(i);
			files[i] = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);

			if (files[i] == INVALID_HANDLE_VALUE)
			{
				return EXIT_FILE_NOT_CREATED;
			}
		}

		std::printf("a line for the console\n");
		std::fflush(stdout);
		std::fprintf(stderr, "a line for the console\n");
		CORE_LOG_WARNING("a log line for the console");

		bool isEmpty = true;

		for (const HANDLE file : files)
		{
			LARGE_INTEGER size = {};
			isEmpty = isEmpty && GetFileSizeEx(file, &size) && size.QuadPart == 0;
			CloseHandle(file);
		}

		return isEmpty ? EXIT_CLEAN : EXIT_FILE_HAS_OUR_OUTPUT;
	}

	bool HasConsole()
	{
		DWORD processID = 0;

		return GetConsoleProcessList(&processID, 1) != 0;
	}

	bool IsOnScreenBuffer(const wchar_t* text)
	{
		const HANDLE screen = CreateFileW
		(
			L"CONOUT$",
			GENERIC_READ | GENERIC_WRITE,
			FILE_SHARE_READ | FILE_SHARE_WRITE,
			nullptr,
			OPEN_EXISTING,
			0,
			nullptr
		);

		std::wstring characters(SCREEN_CHARACTERS, L'\0');
		DWORD readCount = 0;
		const bool isRead = screen != INVALID_HANDLE_VALUE &&
			ReadConsoleOutputCharacterW(screen, characters.data(), SCREEN_CHARACTERS, COORD{ 0, 0 }, &readCount);

		CloseHandle(screen);

		return isRead && characters.find(text) != std::wstring::npos;
	}

	int ShowAndHide(const std::filesystem::path& folder)
	{
		platform::ReleaseOwnConsole();
		platform::SystemConsole console = platform::ReadSystemConsole();

		if (!console.m_IsAvailable || console.m_IsShown)
		{
			return EXIT_NOT_AVAILABLE;
		}

		for (u32 round = 0; round < TOGGLE_COUNT; ++round)
		{
			if (!platform::ShowSystemConsole(console) || !console.m_IsShown || !HasConsole())
			{
				return EXIT_NOT_SHOWN;
			}

			std::printf("printed to stdout\n");
			std::fflush(stdout);
			CORE_LOG_WARNING("logged to stderr");

			if (!IsOnScreenBuffer(L"printed to stdout") || !IsOnScreenBuffer(L"logged to stderr"))
			{
				return EXIT_PRINT_NOT_IN_CONSOLE;
			}

			if (!platform::HideSystemConsole(console) || console.m_IsShown || HasConsole())
			{
				return EXIT_NOT_HIDDEN;
			}

			const int filesResult = CheckThatFilesStayEmpty(folder);

			if (filesResult != EXIT_CLEAN)
			{
				return filesResult;
			}
		}

		return EXIT_CLEAN;
	}

	int KeepARedirectedStream(const std::filesystem::path& folder)
	{
		const std::filesystem::path path = folder / L"redirected.txt";
		std::FILE* file = nullptr;

		if (_wfreopen_s(&file, path.c_str(), L"w", stdout) != 0)
		{
			return EXIT_FILE_NOT_CREATED;
		}

		platform::ReleaseOwnConsole();
		platform::SystemConsole console = platform::ReadSystemConsole();

		if (!platform::ShowSystemConsole(console))
		{
			return EXIT_NOT_SHOWN;
		}

		std::printf("while the console is shown\n");
		std::fflush(stdout);

		if (!platform::HideSystemConsole(console))
		{
			return EXIT_NOT_HIDDEN;
		}

		std::printf("after it is closed\n");
		std::fclose(stdout); // _wfreopen_s shares the file with no reader while it is open

		std::ifstream written(path);
		const std::string text((std::istreambuf_iterator<char>(written)), std::istreambuf_iterator<char>());
		const bool hasFirstLine = text.find("while the console is shown") != std::string::npos;
		const bool hasSecondLine = text.find("after it is closed") != std::string::npos;

		return hasFirstLine && hasSecondLine ? EXIT_CLEAN : EXIT_REDIRECT_LOST;
	}

	int RunShared()
	{
		platform::ReleaseOwnConsole();
		platform::SystemConsole console = platform::ReadSystemConsole();
		const bool isTaken = console.m_IsAvailable ||
			platform::ShowSystemConsole(console) ||
			platform::HideSystemConsole(console) ||
			!HasConsole();

		return isTaken ? EXIT_SHARED_CONSOLE_TAKEN : EXIT_CLEAN;
	}

	// Starts `shared` in this process's console, as a shell starts a program.
	int RunFromATerminal(const std::wstring& folder)
	{
		wchar_t program[MAX_PATH] = {};
		GetModuleFileNameW(nullptr, program, MAX_PATH);
		std::wstring commandLine = L"\"" + std::wstring(program) + L"\" shared \"" + folder + L"\"";
		STARTUPINFOW startup = {};
		startup.cb = sizeof(startup);
		PROCESS_INFORMATION process = {};

		if (!CreateProcessW(nullptr, commandLine.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &startup, &process))
		{
			return EXIT_NOT_STARTED;
		}

		DWORD exitCode = EXIT_NOT_STARTED;

		if (WaitForSingleObject(process.hProcess, SHARED_TIMEOUT_MILLISECONDS) == WAIT_OBJECT_0)
		{
			GetExitCodeProcess(process.hProcess, &exitCode);
		}

		TerminateProcess(process.hProcess, 1); // does nothing to a process that ended
		CloseHandle(process.hThread);
		CloseHandle(process.hProcess);

		return static_cast<int>(exitCode);
	}
} // namespace

int main(int argumentCount, char** argumentValues)
{
	const std::vector<std::string> arguments = platform::ReadUTF8Arguments(argumentCount, argumentValues);

	if (arguments.size() != 3)
	{
		return EXIT_BAD_ARGUMENTS;
	}

	const std::string_view mode = arguments[1];
	const std::filesystem::path folder(std::u8string(arguments[2].begin(), arguments[2].end()));

	if (mode == "toggle")
	{
		return ShowAndHide(folder);
	}

	if (mode == "redirected")
	{
		return KeepARedirectedStream(folder);
	}

	if (mode == "terminal")
	{
		return RunFromATerminal(folder.wstring());
	}

	if (mode == "shared")
	{
		return RunShared();
	}

	platform::ReleaseOwnConsole();

	return HasConsole() ? EXIT_CONSOLE_IS_LEFT : CheckThatFilesStayEmpty(folder);
}
