// Source/Platform/ProcessArguments.h
// The program's command line arguments as UTF-8, the encoding every path in the engine has.
// Why: on Windows the `argv` of main() is in the ANSI code page, so a file name with a letter outside ASCII reaches the program
// as bytes that are no UTF-8 (and a letter outside the code page as '?'). Programs started through SDL_main get UTF-8 already;
// a plain console program reads its arguments here.
// USAGE: const std::vector<std::string> arguments = platform::ReadUTF8Arguments(argc, argv);

#pragma once

#include <string>
#include <vector>

namespace platform
{
	// The arguments main() was started with, the program name first. `argc` and `argv` are main()'s own; they are returned
	// unchanged where the system already passes UTF-8.
	[[nodiscard]] std::vector<std::string> ReadUTF8Arguments(int argc, const char* const* argv);
} // namespace platform
