// Main.cpp - codeformat command line. --help lists the options.
#include <algorithm>
#include <atomic>
#include <charconv>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <limits>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <system_error>
#include <thread>
#include <vector>

#include "CodeFormat.h"
#include "ConfigFile.h"
#include "FileIO.h"
#include "ParallelFor.h"
#include "SourceHash.h"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <fcntl.h>
#include <io.h>
#else
#define CODEFORMAT_POPEN popen
#define CODEFORMAT_PCLOSE pclose
#endif

namespace
{
	constexpr int EXIT_OK = 0;
	constexpr int EXIT_CHANGES = 1; // --check found a file that needs formatting
	constexpr int EXIT_ERROR = 2;

	struct Config
	{
		std::vector<std::string> m_Files;
		// every --passes, in order; applied over the .codeformat
		std::vector<std::string> m_PassLists;
		std::vector<codeformat::LineRange> m_Ranges;    // every --lines
		std::string assumeFilename = "stdin.cpp";
		std::string m_ClangFormatExecutable; // empty: do not run clang-format first
		bool m_WritesInPlace = false;
		bool m_IsCheckOnly = false;
		bool useStdin = false;
		bool m_IsServerMode = false;
		bool m_IsReportMode = false; // --report: per pass, how many edits and lines it would change
		bool useConfigFile = true;
		std::string configFile; // --config=FILE; empty: the nearest .codeformat above each file
		unsigned m_JobCount = 0;
	};

	using toolscommon::ReadFileContents;
	using toolscommon::ReadStream;
	using toolscommon::WriteFileContents;

	// --clang-format-style=FILE: use this .clang-format instead of searching from the file
	std::string g_clangFormatStyle;

	// A new name in the temporary folder, different for every call of every process.
	std::string TempFilePath()
	{
		static std::atomic<unsigned> counter{ 0 };
		std::error_code error;
		std::filesystem::path folder = std::filesystem::temp_directory_path(error);

		if (error)
		{
			folder = ".";
		}

		const std::string name = "codeformat_" + std::to_string(toolscommon::CurrentProcessID()) + "_" +
			std::to_string(counter.fetch_add(1)) + ".tmp";

		return (folder / name).string();
	}

	// `text` as one argument for the shell popen starts: cmd.exe on Windows, sh elsewhere.
	std::string ShellQuote(const std::string& text)
	{
#ifdef _WIN32
		return "\"" + text + "\"";
#else
		std::string quoted = "'";

		for (const char c : text)
		{
			if (c == '\'')
			{
				quoted += "'\\''";  // close the quotes, an escaped quote, open them again
			}
			else
			{
				quoted += c;
			}
		}

		return quoted + "'";
#endif
	}

#ifdef _WIN32
	// Quotes one argument for Win32 CreateProcessA command-line parsing (CommandLineToArgvW rules).
	std::string Win32QuoteArg(const std::string& arg)
	{
		const bool isEmpty = arg.empty();
		const bool hasSpecialCharacter = arg.find_first_of(" \t\n\v\"") != std::string::npos;
		const bool needsQuotes = isEmpty || hasSpecialCharacter;

		if (!needsQuotes)
		{
			return arg;
		}

		std::string out = "\"";
		std::size_t backslashes = 0;

		for (const char c : arg)
		{
			if (c == '\\')
			{
				++backslashes;
			}
			else if (c == '"')
			{
				out.append(backslashes * 2 + 1, '\\');
				out.push_back('"');
				backslashes = 0;
			}
			else
			{
				out.append(backslashes, '\\');
				out.push_back(c);
				backslashes = 0;
			}
		}

		out.append(backslashes * 2, '\\');
		out.push_back('"');

		return out;
	}

	// Size of the chunks moved through the clang-format pipes.
	constexpr std::size_t PIPE_CHUNK_BYTES = 65536;

	// The four ends of the two anonymous pipes that connect codeformat to clang-format's stdin and stdout.
	struct ClangFormatPipes
	{
		HANDLE m_StdinRead = nullptr;
		HANDLE m_StdinWrite = nullptr;
		HANDLE m_StdoutRead = nullptr;
		HANDLE m_StdoutWrite = nullptr;
	};

	void CloseHandleIfOpen(HANDLE handle)
	{
		if (handle)
		{
			CloseHandle(handle);
		}
	}

	// Creates both pipes, ours not inheritable; on failure every handle made so far is closed.
	bool CreateClangFormatPipes(ClangFormatPipes& pipes)
	{
		SECURITY_ATTRIBUTES sa{};
		sa.nLength = sizeof(sa);
		sa.bInheritHandle = TRUE;

		bool hasPipes = CreatePipe(&pipes.m_StdinRead, &pipes.m_StdinWrite, &sa, 0) != FALSE;

		if (hasPipes)
		{
			hasPipes = CreatePipe(&pipes.m_StdoutRead, &pipes.m_StdoutWrite, &sa, 0) != FALSE;
		}

		if (!hasPipes)
		{
			CloseHandleIfOpen(pipes.m_StdinRead);
			CloseHandleIfOpen(pipes.m_StdinWrite);
			CloseHandleIfOpen(pipes.m_StdoutRead);
			CloseHandleIfOpen(pipes.m_StdoutWrite);

			return false;
		}

		SetHandleInformation(pipes.m_StdinWrite, HANDLE_FLAG_INHERIT, 0);
		SetHandleInformation(pipes.m_StdoutRead, HANDLE_FLAG_INHERIT, 0);

		return true;
	}

	// The clang-format command line for one run; `lines` limits it to those lines, null formats the whole text.
	std::string BuildClangFormatCommandLine
	(
		const std::string& executablePath,
		const std::string& fileName,
		const codeformat::LineRange* lines
	)
	{
		std::string cmd = Win32QuoteArg(executablePath);

		if (!g_clangFormatStyle.empty())
		{
			cmd += " " + Win32QuoteArg("--style=file:" + g_clangFormatStyle);
		}

		cmd += " " + Win32QuoteArg("--assume-filename=" + fileName);

		if (lines != nullptr)
		{
			cmd += " --lines=" + std::to_string(lines->first) + ":" + std::to_string(lines->last);
		}

		return cmd;
	}

	// Starts clang-format with only its two pipe ends inherited (an explicit PROC_THREAD_ATTRIBUTE_HANDLE_LIST). The
	// child's ends are closed here either way; when the start fails, ours are closed too.
	bool StartClangFormat(const std::string& cmd, const ClangFormatPipes& pipes, PROCESS_INFORMATION& pi)
	{
		std::vector<char> cmdLine(cmd.begin(), cmd.end());
		cmdLine.push_back('\0');

		SIZE_T attrListSize = 0;
		InitializeProcThreadAttributeList(nullptr, 1, 0, &attrListSize);
		std::vector<unsigned char> attrBuffer(attrListSize);
		auto* attrList = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attrBuffer.data());
		HANDLE inheritedHandles[2] = { pipes.m_StdinRead, pipes.m_StdoutWrite };
		bool attrReady = InitializeProcThreadAttributeList(attrList, 1, 0, &attrListSize) != FALSE;

		if (attrReady)
		{
			attrReady = UpdateProcThreadAttribute
			(
				attrList,
				0,
				PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
				inheritedHandles,
				sizeof(inheritedHandles),
				nullptr,
				nullptr
			) != FALSE;
		}

		STARTUPINFOEXA si{};
		si.StartupInfo.cb = sizeof(si);
		si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
		si.StartupInfo.hStdInput = pipes.m_StdinRead;
		si.StartupInfo.hStdOutput = pipes.m_StdoutWrite;
		si.StartupInfo.hStdError = GetStdHandle(STD_ERROR_HANDLE);
		si.lpAttributeList = attrReady ? attrList : nullptr;

		const DWORD flags = CREATE_NO_WINDOW | (attrReady ? EXTENDED_STARTUPINFO_PRESENT : 0);
		const BOOL started =
			CreateProcessA(nullptr, cmdLine.data(), nullptr, nullptr, TRUE, flags, nullptr, nullptr, &si.StartupInfo, &pi);

		if (attrReady)
		{
			DeleteProcThreadAttributeList(attrList);
		}

		CloseHandle(pipes.m_StdinRead);
		CloseHandle(pipes.m_StdoutWrite);

		if (!started)
		{
			CloseHandle(pipes.m_StdinWrite);
			CloseHandle(pipes.m_StdoutRead);

			return false;
		}

		return true;
	}

	// Writes all of `input` to the pipe in chunks, then closes it. False when a write failed.
	bool WriteAllAndClosePipe(HANDLE pipe, const std::string& input)
	{
		bool writeOk = true;
		const char* ptr = input.data();
		std::size_t remaining = input.size();

		while (remaining > 0)
		{
			const DWORD chunk = static_cast<DWORD>(std::min<std::size_t>(remaining, PIPE_CHUNK_BYTES));

			DWORD written = 0;

			const BOOL isWritten = WriteFile(pipe, ptr, chunk, &written, nullptr);

			if (!isWritten || written == 0)
			{
				writeOk = false;
				break;
			}

			ptr += written;
			remaining -= written;
		}

		CloseHandle(pipe);

		return writeOk;
	}

	// Appends everything the pipe delivers to `output`, until it closes.
	void ReadAllFromPipe(HANDLE pipe, std::string& output)
	{
		char buffer[PIPE_CHUNK_BYTES];
		DWORD bytesRead = 0;

		for (;;)
		{
			const BOOL isRead = ReadFile(pipe, buffer, sizeof(buffer), &bytesRead, nullptr);

			if (!isRead || bytesRead == 0)
			{
				break;
			}

			output.append(buffer, bytesRead);
		}
	}

	// Runs clang-format through CreateProcessA with pipes for stdin and stdout: no temporary file and no cmd.exe. An explicit
	// PROC_THREAD_ATTRIBUTE_HANDLE_LIST keeps the pipe handles of other threads out of the child process.
	bool RunClangFormat
	(
		const std::string& executablePath,
		const std::string& fileName,
		const std::string& input,
		const codeformat::LineRange* lines,
		std::string& output
	)
	{
		output.clear();
		ClangFormatPipes pipes;

		if (!CreateClangFormatPipes(pipes))
		{
			return false;
		}

		PROCESS_INFORMATION pi{};

		if (!StartClangFormat(BuildClangFormatCommandLine(executablePath, fileName, lines), pipes, pi))
		{
			return false;
		}

		// Feed stdin on a helper thread while reading stdout so large files cannot deadlock the pipe buffer.
		bool writeOk = true;
		std::thread writer([&]() { writeOk = WriteAllAndClosePipe(pipes.m_StdinWrite, input); });

		ReadAllFromPipe(pipes.m_StdoutRead, output);
		CloseHandle(pipes.m_StdoutRead);
		writer.join();

		WaitForSingleObject(pi.hProcess, INFINITE);
		DWORD exitCode = 1;
		GetExitCodeProcess(pi.hProcess, &exitCode);
		CloseHandle(pi.hThread);
		CloseHandle(pi.hProcess);

		return writeOk && exitCode == 0;
	}
#else
	// Runs `clang-format --assume-filename=<name> < input` and captures stdout. Uses a temp file for the input. `lines`
	// limits the run to those lines; null formats the whole text.
	bool RunClangFormat
	(
		const std::string& executablePath,
		const std::string& fileName,
		const std::string& input,
		const codeformat::LineRange* lines,
		std::string& output
	)
	{
		const std::string temp = TempFilePath();
		std::FILE* tempFile = std::fopen(temp.c_str(), "wb");

		if (tempFile == nullptr)
		{
			std::remove(temp.c_str());

			return false;
		}

		const bool isWritten = toolscommon::WriteAndClose(tempFile, input);

		if (!isWritten)
		{
			std::remove(temp.c_str());

			return false;
		}

		std::string command = ShellQuote(executablePath);

		if (!g_clangFormatStyle.empty())
		{
			command += " --style=file:" + ShellQuote(g_clangFormatStyle);
		}

		command += " --assume-filename=" + ShellQuote(fileName);

		if (lines != nullptr)
		{
			command += " --lines=" + std::to_string(lines->first) + ":" + std::to_string(lines->last);
		}

		command += " < " + ShellQuote(temp);
		output.clear();
		std::FILE* pipe = CODEFORMAT_POPEN(command.c_str(), "r");
		bool ok = pipe != nullptr;

		if (pipe)
		{
			ok = ReadStream(pipe, output);
			ok = (CODEFORMAT_PCLOSE(pipe) == 0) && ok;
		}

		std::remove(temp.c_str());

		return ok;
	}
#endif

	codeformat::u32 CountLines(const std::string& text)
	{
		const auto breakCount = std::count(text.begin(), text.end(), '\n');
		const char lastCharacter = text.empty() ? '\n' : text.back();
		const bool hasOpenLine = lastCharacter != '\n';

		return static_cast<codeformat::u32>(breakCount) + (hasOpenLine ? 1 : 0);
	}

	codeformat::u32 ShiftLine(codeformat::u32 line, std::int64_t delta)
	{
		constexpr std::int64_t LAST_LINE_NUMBER = std::numeric_limits<codeformat::u32>::max();

		return static_cast<codeformat::u32>(std::clamp<std::int64_t>(line + delta, 1, LAST_LINE_NUMBER));
	}

	// Sorted by first line, with overlapping and touching ranges joined.
	std::vector<codeformat::LineRange> MergeRanges(std::vector<codeformat::LineRange> ranges)
	{
		std::sort
		(
			ranges.begin(),
			ranges.end(),
			[](const codeformat::LineRange& a, const codeformat::LineRange& b)
			{
				return a.first < b.first;
			}
		);

		std::vector<codeformat::LineRange> merged;

		for (const codeformat::LineRange& range : ranges)
		{
			const bool hasMerged = !merged.empty();
			const codeformat::u32 mergedLast = hasMerged ? merged.back().last : 0;

			if (hasMerged && range.first <= static_cast<std::uint64_t>(mergedLast) + 1)
			{
				merged.back().last = std::max(merged.back().last, range.last);
			}
			else
			{
				merged.push_back(range);
			}
		}

		return merged;
	}

	// clang-format on the requested lines only. One run per range, from the last one up, so the numbers of the ranges still
	// to do stay valid; `ranges` comes back naming the same code in the formatted text.
	bool RunClangFormatOnRanges
	(
		const std::string& executablePath,
		const std::string& fileName,
		const std::string& input,
		std::vector<codeformat::LineRange>& ranges,
		std::string& output
	)
	{
		ranges = MergeRanges(std::move(ranges));
		output = input;
		std::string formatted;

		for (std::size_t i = ranges.size(); i-- > 0;)
		{
			const codeformat::u32 lineCount = CountLines(output);

			if (ranges[i].first > lineCount)
			{
				continue; // past the end of the text: nothing for clang-format
			}

			codeformat::LineRange requested = ranges[i];
			requested.last = std::min(requested.last, lineCount);

			if (!RunClangFormat(executablePath, fileName, output, &requested, formatted))
			{
				return false;
			}

			const std::int64_t delta = static_cast<std::int64_t>(CountLines(formatted)) - lineCount;
			output.swap(formatted);
			ranges[i].last = ShiftLine(requested.last, delta);
			ranges[i].first = std::min(ranges[i].first, ranges[i].last);

			for (std::size_t later = i + 1; later < ranges.size(); ++later)
			{
				ranges[later].first = ShiftLine(ranges[later].first, delta);
				ranges[later].last = ShiftLine(ranges[later].last, delta);
			}
		}

		return true;
	}

	void PrintUsage()
	{
		std::puts("usage: CodeFormat [options] <files...>\n"
				  "       CodeFormat [options] --stdin [--assume-filename=NAME]   (formatted text on stdout)\n"
				  "  -i                    rewrite files in place\n"
				  "  --check               write names of files that would change, exit 1 if any\n"
				  "  --lines=A:B           only edit lines A..B (1-based, inclusive); repeatable\n"
				  "  --passes=a,b          run only these passes (see --list-passes)\n"
				  "  --clang-format[=EXE]  run clang-format first (default exe: clang-format), then CodeFormat\n"
				  "  --clang-format-style=F  use that .clang-format file for the clang-format run\n"
				  "  --config=F, --no-config  .codeformat file (default: the nearest above each file; above\n"
				  "                        --assume-filename for --stdin; above the current folder for --server)\n"
				  "  --report              per pass: files, edits and lines it would change (no output files)\n"
				  "  --server              persistent mode for editors, framed requests on stdin (see RunServer)\n"
				  "  --jobs=N              worker threads for several files (default: hardware threads)\n"
				  "  --list-passes, --help, --source-hash (the hash of the sources this program was built from)");
	}

	void ListPasses()
	{
		for (std::size_t i = 0; i < codeformat::PassCount(); ++i)
		{
			std::printf("%-16s %s\n", codeformat::PassAt(i).m_Name, codeformat::PassAt(i).m_Summary);
		}

		// An option of the pipeline, not a pass: it needs the original text, so --passes has no switch for it.
		std::printf
		(
			"%-16s %s\n",
			"keep-author-breaks",
			"option (KeepAuthorBreaks: true in .codeformat), not a pass: operator chains, method chains, ternaries, one-line lambdas and braced lists of plain values the author laid out line by line keep their breaks"
		);
	}

	bool TryGetOptionValue(const std::string& s, const char* prefix, std::string& value)
	{
		const std::size_t n = std::strlen(prefix);

		if (s.compare(0, n, prefix) != 0)
		{
			return false;
		}

		value = s.substr(n);

		return true;
	}

	// The paren pass runs when m_ParenOwnLine is on; the mode says how it treats declarations. Makes the mode agree with the
	// flag, which --passes, the key = value form or the YAML key may have set last.
	void SyncParenOwnLineMode(codeformat::FormatOptions& options)
	{
		if (!options.m_ParenOwnLine)
		{
			options.m_ParenOwnLineMode = codeformat::ParenOwnLineMode::OFF;
		}
		else if (options.m_ParenOwnLineMode == codeformat::ParenOwnLineMode::OFF)
		{
			// the pass's own default
			options.m_ParenOwnLineMode = codeformat::ParenOwnLineMode::CALLS_AND_DECLARATIONS;
		}
	}

	bool SelectPassFlags(const std::string& list, codeformat::FormatOptions& options)
	{
		for (std::size_t i = 0; i < codeformat::PassCount(); ++i)
		{
			options.*(codeformat::PassAt(i).m_EnabledFlag) = false;
		}

		if (list.find_first_not_of(' ') == std::string::npos)
		{
			return true; // an empty list switches every pass off (clang-format only)
		}

		std::size_t begin = 0;

		while (begin <= list.size())
		{
			std::size_t end = list.find(',', begin);
			end = end == std::string::npos ? list.size() : end;
			std::string name = list.substr(begin, end - begin);
			name.erase(0, name.find_first_not_of(' '));
			name.erase(name.find_last_not_of(' ') + 1);
			bool found = false;

			for (std::size_t i = 0; i < codeformat::PassCount(); ++i)
			{
				if (name == codeformat::PassAt(i).m_Name)
				{
					options.*(codeformat::PassAt(i).m_EnabledFlag) = true;
					found = true;
				}
			}

			if (!found)
			{
				std::fprintf(stderr, "CodeFormat: unknown pass '%s'\n", name.c_str());

				return false;
			}

			begin = end + 1;
		}

		return true;
	}

	bool SelectPasses(const std::string& list, codeformat::FormatOptions& options)
	{
		const bool isValid = SelectPassFlags(list, options);
		SyncParenOwnLineMode(options);

		return isValid;
	}

	bool ReadConfigBoolean(const codeformat::ConfigEntry& entry, bool& option, std::string& error)
	{
		if (entry.value.kind != codeformat::ConfigValueKind::BOOLEAN)
		{
			error = "expects true or false";

			return false;
		}

		option = entry.value.text == "true";

		return true;
	}

	bool ReadConfigInteger(const codeformat::ConfigEntry& entry, codeformat::u32& option, std::string& error)
	{
		if (entry.value.kind != codeformat::ConfigValueKind::INTEGER)
		{
			error = "expects an integer";

			return false;
		}

		const char* begin = entry.value.text.data();
		const char* end = begin + entry.value.text.size();
		const auto result = std::from_chars(begin, end, option);

		const bool isParsed = result.ec == std::errc();

		if (!isParsed || result.ptr != end)
		{
			error = "integer is out of range";

			return false;
		}

		return true;
	}

	bool ReadConfigString(const codeformat::ConfigEntry& entry, std::string& value, std::string& error)
	{
		if (entry.value.kind != codeformat::ConfigValueKind::STRING)
		{
			error = "expects a string";

			return false;
		}

		value = entry.value.text;

		return true;
	}

	// What one pass over the entries cannot settle by itself: `ExpandInitializer: Enabled` wins over the section's presence,
	// whichever line comes first.
	struct YamlLoadState
	{
		bool m_HasExpandEnabled = false;
		bool m_ExpandEnabled = false;
	};

	// The boolean `Key: true|false` entries: the key and the option it sets.
	struct BooleanConfigKey
	{
		const char* m_Key;
		bool codeformat::FormatOptions::* m_Option;
	};

	constexpr BooleanConfigKey BOOLEAN_CONFIG_KEYS[] =
	{
		{ "TrailingComma", &codeformat::FormatOptions::m_TrailingComma },
		{ "BraceOwnLine", &codeformat::FormatOptions::m_BraceOwnLine },
		{ "WrappedList", &codeformat::FormatOptions::m_WrappedList },
		{ "BlankBetweenBlocks", &codeformat::FormatOptions::m_BlankBetweenBlocks },
		{ "BlankBeforeBlocks", &codeformat::FormatOptions::m_BlankBeforeBlocks },
		{ "BlankAfterFileHeader", &codeformat::FormatOptions::m_BlankAfterFileHeader },
		{ "BlankBetweenMetaProperties", &codeformat::FormatOptions::m_BlankBetweenMetaProperties },
		{ "BlankBetweenDeclarations", &codeformat::FormatOptions::m_BlankBetweenDeclarations },
		{ "BlankBeforeFinalReturn", &codeformat::FormatOptions::m_BlankBeforeFinalReturn },
		{ "RequiresBraceOwnLine", &codeformat::FormatOptions::m_RequiresBraceOwnLine },
		{ "AssignmentRhsOwnLine", &codeformat::FormatOptions::m_AssignmentRhsOwnLine },
		{ "TemplateArgsOwnLine", &codeformat::FormatOptions::m_TemplateArgsOwnLine },
		{ "TrailingCommentAbove", &codeformat::FormatOptions::m_TrailingCommentAbove },
		{ "TokenPasteSpaces", &codeformat::FormatOptions::m_TokenPasteSpaces },
		{ "ConstructorEmptyBody", &codeformat::FormatOptions::m_ConstructorEmptyBody },
		{ "KeepAuthorBreaks", &codeformat::FormatOptions::m_KeepAuthorBreaks },
		{ "FinalLayout", &codeformat::FormatOptions::m_FinalLayout },
	};

	// `Version: 1` is the only version there is.
	bool LoadVersionEntry(const codeformat::ConfigEntry& entry, std::string& error)
	{
		codeformat::u32 version = 0;

		if (!ReadConfigInteger(entry, version, error))
		{
			return false;
		}

		if (version != 1)
		{
			error = "supports only Version: 1";

			return false;
		}

		return true;
	}

	bool LoadMaxRoundsEntry(const codeformat::ConfigEntry& entry, codeformat::FormatOptions& options, std::string& error)
	{
		if (!ReadConfigInteger(entry, options.m_MaxRounds, error))
		{
			return false;
		}

		if (options.m_MaxRounds == 0)
		{
			error = "MaxRounds must be at least 1";

			return false;
		}

		return true;
	}

	// ColumnLimit and TabWidth: a whole number of at least 1.
	bool LoadPositiveIntegerEntry(const codeformat::ConfigEntry& entry, codeformat::u32& target, std::string& error)
	{
		if (!ReadConfigInteger(entry, target, error))
		{
			return false;
		}

		if (target == 0)
		{
			error = entry.key + " must be at least 1";

			return false;
		}

		return true;
	}

	bool LoadParenOwnLineEntry(const codeformat::ConfigEntry& entry, codeformat::FormatOptions& options, std::string& error)
	{
		std::string mode;

		if (!ReadConfigString(entry, mode, error))
		{
			return false;
		}

		if (mode == "Off")
		{
			options.m_ParenOwnLine = false;
			options.m_ParenOwnLineMode = codeformat::ParenOwnLineMode::OFF;
		}
		else if (mode == "Calls")
		{
			options.m_ParenOwnLine = true;
			options.m_ParenOwnLineMode = codeformat::ParenOwnLineMode::CALLS;
		}
		else if (mode == "CallsAndDeclarations")
		{
			options.m_ParenOwnLine = true;
			options.m_ParenOwnLineMode = codeformat::ParenOwnLineMode::CALLS_AND_DECLARATIONS;
		}
		else if (mode == "All")
		{
			options.m_ParenOwnLine = true;
			options.m_ParenOwnLineMode = codeformat::ParenOwnLineMode::ALL;
		}
		else
		{
			error = "ParenOwnLine must be Calls, CallsAndDeclarations, All or Off";

			return false;
		}

		return true;
	}

	bool LoadExcludeEntry(const codeformat::ConfigEntry& entry, codeformat::FormatOptions& options, std::string& error)
	{
		if (entry.value.kind == codeformat::ConfigValueKind::LIST)
		{
			options.m_Exclude = entry.value.list;

			return true;
		}

		if (entry.value.kind == codeformat::ConfigValueKind::STRING)
		{
			// a single folder may be written without brackets
			options.m_Exclude =
			{
				entry.value.text,
			};

			return true;
		}

		error = "expects a flow list of folder names";

		return false;
	}

	// `ExpandInitializer: Enabled | MinFields | MatrixSize | NestedLists`.
	bool LoadExpandInitializerEntry
	(
		const codeformat::ConfigEntry& entry,
		codeformat::FormatOptions& options,
		YamlLoadState& state,
		std::string& error
	)
	{
		// A section with MinFields or MatrixSize switches the pass on; `Enabled: false` switches it off.
		if (entry.childKey == "Enabled")
		{
			state.m_HasExpandEnabled = true;

			return ReadConfigBoolean(entry, state.m_ExpandEnabled, error);
		}

		if (entry.childKey == "MinFields")
		{
			options.m_ExpandInitializer = ReadConfigInteger(entry, options.m_ExpandMinFieldCount, error);

			return options.m_ExpandInitializer;
		}

		if (entry.childKey == "MatrixSize")
		{
			options.m_ExpandInitializer = ReadConfigInteger(entry, options.matrixSize, error);

			return options.m_ExpandInitializer;
		}

		if (entry.childKey == "NestedLists")
		{
			// Like MinFields: asking for the nested-list rule switches the pass on; `Enabled: false` still wins.
			if (!ReadConfigBoolean(entry, options.m_ExpandNestedLists, error))
			{
				return false;
			}

			options.m_ExpandInitializer = options.m_ExpandInitializer || options.m_ExpandNestedLists;

			return true;
		}

		error = "ExpandInitializer supports Enabled, MinFields, MatrixSize and NestedLists";

		return false;
	}

	// The entries that are no plain boolean: sets `handled` when the key is one of them and returns whether it loaded.
	bool LoadSpecialConfigEntry
	(
		const codeformat::ConfigEntry& entry,
		codeformat::FormatOptions& options,
		YamlLoadState& state,
		std::string& error,
		bool& handled
	)
	{
		handled = true;

		if (entry.key == "Version")
		{
			return LoadVersionEntry(entry, error);
		}

		if (entry.key == "ClangFormat")
		{
			std::string path;

			return ReadConfigString(entry, path, error);
		}

		if (entry.key == "MaxRounds")
		{
			return LoadMaxRoundsEntry(entry, options, error);
		}

		if (entry.key == "ParenOwnLine")
		{
			return LoadParenOwnLineEntry(entry, options, error);
		}

		if (entry.key == "ParenOwnLineMinArguments")
		{
			return ReadConfigInteger(entry, options.m_ParenOwnLineMinArguments, error);
		}

		if (entry.key == "ColumnLimit")
		{
			return LoadPositiveIntegerEntry(entry, options.m_ColumnLimit, error);
		}

		if (entry.key == "TabWidth")
		{
			return LoadPositiveIntegerEntry(entry, options.m_TabWidth, error);
		}

		if (entry.key == "Exclude")
		{
			return LoadExcludeEntry(entry, options, error);
		}

		if (entry.key == "ExpandInitializer")
		{
			return LoadExpandInitializerEntry(entry, options, state, error);
		}

		handled = false;

		return false;
	}

	bool LoadYamlConfigEntry
	(
		const codeformat::ConfigEntry& entry,
		codeformat::FormatOptions& options,
		YamlLoadState& state,
		std::string& error
	)
	{
		const bool hasChildKey = !entry.childKey.empty();

		if (hasChildKey && entry.key != "ExpandInitializer" && entry.key != "BlankLineGroups")
		{
			error = "nested values are not supported for '" + entry.key + "'";

			return false;
		}

		for (const BooleanConfigKey& booleanKey : BOOLEAN_CONFIG_KEYS)
		{
			if (entry.key == booleanKey.m_Key)
			{
				return ReadConfigBoolean(entry, options.*(booleanKey.m_Option), error);
			}
		}

		if (entry.key == "OneOperandPerLine")
		{
			if (entry.value.kind != codeformat::ConfigValueKind::LIST)
			{
				error = "expects a flow list";

				return false;
			}

			options.m_OneOperandPerLine = entry.value.list;

			return true;
		}

		if (entry.key == "BlankLineGroups")
		{
			if (entry.childKey != "AroundMultiLineStatements")
			{
				error = "BlankLineGroups supports AroundMultiLineStatements";

				return false;
			}

			return ReadConfigBoolean(entry, options.m_BlankLineGroupsAroundMultiLineStatements, error);
		}

		bool handled = false;
		const bool loaded = LoadSpecialConfigEntry(entry, options, state, error, handled);

		if (handled)
		{
			return loaded;
		}

		error = "unknown key '" + entry.key + "'";

		return false;
	}

	// How a config file load ended. An unreadable file found by searching is skipped; an invalid one stops.
	enum class ConfigLoadResult : codeformat::u8
	{
		LOADED,
		UNREADABLE,
		INVALID,
	};

	// Reads the YAML form, and the legacy `key = value` form for repositories that still have one.
	// In the legacy form unknown keys and unknown passes only warn.
	ConfigLoadResult LoadConfigFile(const std::filesystem::path& path, codeformat::FormatOptions& options, std::string& error)
	{
		std::ifstream in(path, std::ios::binary);

		// Linux opens a folder as a stream and only the first read throws, so ask before reading. A pipe stays readable.
		std::error_code ignored;
		const bool isUnreadable = !in || std::filesystem::is_directory(path, ignored);

		if (isUnreadable)
		{
			error = "cannot read";

			return ConfigLoadResult::UNREADABLE;
		}

		const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());

		codeformat::ParsedConfigFile parsed;

		if (!codeformat::ParseConfigFile(text, parsed, error))
		{
			return ConfigLoadResult::INVALID;
		}

		if (parsed.m_UsesLegacyForm)
		{
			std::fprintf
			(
				stderr,
				"CodeFormat: .codeformat uses the old key = value form; see Templates/.codeformat for the YAML form\n"
			);

			for (const codeformat::ConfigEntry& entry : parsed.entries)
			{
				if (entry.key == "passes")
				{
					// an unknown name is reported there and skipped
					SelectPasses(entry.value.text, options);
				}
				else if (entry.key == "expand_min_fields")
				{
					options.m_ExpandMinFieldCount =
						static_cast<codeformat::u32>(std::strtoul(entry.value.text.c_str(), nullptr, 10));
				}
				else if (entry.key == "matrix_size")
				{
					const std::string& valueText = entry.value.text;
					options.matrixSize = static_cast<codeformat::u32>(std::strtoul(valueText.c_str(), nullptr, 10));
				}
				else
				{
					std::fprintf(stderr, "CodeFormat: %s: unknown key '%s'\n", path.string().c_str(), entry.key.c_str());
				}
			}

			return ConfigLoadResult::LOADED;
		}

		YamlLoadState state;

		for (const codeformat::ConfigEntry& entry : parsed.entries)
		{
			if (!LoadYamlConfigEntry(entry, options, state, error))
			{
				error = "line " + std::to_string(entry.line) + ": " + error;

				return ConfigLoadResult::INVALID;
			}
		}

		if (state.m_HasExpandEnabled)
		{
			options.m_ExpandInitializer = state.m_ExpandEnabled;
		}

		return ConfigLoadResult::LOADED;
	}

	// The nearest .codeformat in `start` or a parent folder; empty when there is none.
	std::filesystem::path FindConfigFile(std::filesystem::path start)
	{
		std::error_code ignored;

		for (start = std::filesystem::absolute(start, ignored); !start.empty(); start = start.parent_path())
		{
			const std::filesystem::path candidate = start / ".codeformat";

			if (std::filesystem::exists(candidate, ignored))
			{
				return candidate;
			}

			if (start == start.parent_path())
			{
				break;
			}
		}

		return {};
	}

	// The .codeformat for the files of `folder`; empty with --no-config or when there is none.
	std::filesystem::path ConfigPathFor(const Config& config, const std::filesystem::path& folder)
	{
		if (!config.useConfigFile)
		{
			return {};
		}

		return config.configFile.empty()
			? FindConfigFile(folder)
			: std::filesystem::path(config.configFile);
	}

	// The defaults, then the config file at `path` (empty: none), then what the command line says. False, with a message
	// printed, when the file cannot be used.
	bool LoadOptions(const Config& config, const std::filesystem::path& path, codeformat::FormatOptions& options)
	{
		options = codeformat::FormatOptions{};

		if (!path.empty())
		{
			std::string error;
			const ConfigLoadResult loaded = LoadConfigFile(path, options, error);

			// A .codeformat found by searching that cannot be read is skipped; --config=FILE must be readable.
			const bool hasConfigFile = !config.configFile.empty();

			if (loaded == ConfigLoadResult::INVALID || (loaded == ConfigLoadResult::UNREADABLE && hasConfigFile))
			{
				std::fprintf(stderr, "CodeFormat: %s: %s\n", path.string().c_str(), error.c_str());

				return false;
			}
		}

		for (const std::string& passList : config.m_PassLists)
		{
			// the names were checked when the command line was read
			SelectPasses(passList, options);
		}

		options.ranges = config.m_Ranges;

		if (!path.empty())
		{
			std::error_code ignored;
			options.m_ConfigFolder = std::filesystem::absolute(path, ignored).lexically_normal().parent_path().string();
		}

		return true;
	}

	// Headers get the passes that only make sense there (blank-between-declarations): .h, .hpp, .hh, .hxx, .inl and .hlsli.
	bool IsHeaderFileName(const std::string& name)
	{
		const std::string extension = std::filesystem::path(name).extension().string();

		return extension == ".h" ||
			extension == ".hpp" ||
			extension == ".hh" ||
			extension == ".hxx" ||
			extension == ".inl" ||
			extension == ".hlsli";
	}

	// True when `name` lies below the .codeformat folder in a path segment listed under `Exclude:`; such files are never
	// changed. A path outside that folder, or options without a .codeformat, never match.
	bool IsFileExcluded(const codeformat::FormatOptions& options, const std::string& name)
	{
		const bool hasExclude = !options.m_Exclude.empty();
		const bool hasConfigFolder = !options.m_ConfigFolder.empty();

		if (!hasExclude || !hasConfigFolder)
		{
			return false;
		}

		std::error_code ignored;
		const std::filesystem::path relative =
			std::filesystem::absolute(name, ignored)
			.lexically_normal()
			.lexically_relative(options.m_ConfigFolder);

		if (relative.empty())
		{
			return false;
		}

		const std::filesystem::path firstPart = *relative.begin();

		if (firstPart == "..")
		{
			return false;
		}

		return codeformat::IsExcludedPath(relative.generic_string(), options.m_Exclude);
	}

	// The folder of `file` as an absolute path: the search for its .codeformat starts there.
	std::filesystem::path FolderOf(const std::string& file)
	{
		std::error_code ignored;

		return std::filesystem::absolute(file, ignored).lexically_normal().parent_path();
	}

	// The options of every file on the command line, one set per distinct .codeformat.
	struct FileOptions
	{
		std::vector<codeformat::FormatOptions> m_Options;
		std::vector<std::size_t> m_OptionIndexes; // per file: its entry in m_Options
	};

	bool LoadFileOptions(const Config& config, FileOptions& fileOptions)
	{
		std::map<std::filesystem::path, std::size_t> indexByConfig;

		for (const std::string& file : config.m_Files)
		{
			const std::filesystem::path path = ConfigPathFor(config, FolderOf(file));
			const auto [at, isNew] = indexByConfig.emplace(path, fileOptions.m_Options.size());

			if (isNew)
			{
				fileOptions.m_Options.emplace_back();

				if (!LoadOptions(config, path, fileOptions.m_Options.back()))
				{
					return false;
				}
			}

			fileOptions.m_OptionIndexes.push_back(at->second);
		}

		return true;
	}

	// `A:B` with 1 <= A <= B, both whole numbers that fit a line number.
	bool ParseLineRange(const std::string& value, codeformat::LineRange& range)
	{
		const char* const end = value.data() + value.size();
		const auto first = std::from_chars(value.data(), end, range.first);

		const bool isFirstParsed = first.ec == std::errc();

		if (!isFirstParsed || first.ptr == end || *first.ptr != ':')
		{
			return false;
		}

		const auto last = std::from_chars(first.ptr + 1, end, range.last);

		const bool isLastParsed = last.ec == std::errc();

		return isLastParsed && last.ptr == end && range.first >= 1 && range.first <= range.last;
	}

	// ParseCommandLine and ApplyOption return 100 + exit code to stop the program, and 0 to go on.
	constexpr int STOP_CODE_BASE = 100;

	// Options that need no value. False when `arg` is none of them.
	bool ApplyFlag(const std::string& arg, Config& config)
	{
		if (arg == "-i")
		{
			config.m_WritesInPlace = true;
		}
		else if (arg == "--check")
		{
			config.m_IsCheckOnly = true;
		}
		else if (arg == "--server")
		{
			config.m_IsServerMode = true;
		}
		else if (arg == "--stdin" || arg == "-")
		{
			config.useStdin = true;
		}
		else if (arg == "--no-config")
		{
			config.useConfigFile = false;
		}
		else if (arg == "--report")
		{
			config.m_IsReportMode = true;
		}
		else if (arg == "--clang-format")
		{
			config.m_ClangFormatExecutable = "clang-format";
		}
		else
		{
			return false;
		}

		return true;
	}

	// The --lines=A:B option; returns the stop code (0 to go on).
	int ApplyLinesOption(const std::string& value, Config& config)
	{
		codeformat::LineRange range;

		if (!ParseLineRange(value, range))
		{
			std::fprintf(stderr, "CodeFormat: --lines expects A:B\n");

			return STOP_CODE_BASE + EXIT_ERROR;
		}

		config.m_Ranges.push_back(range);

		return 0;
	}

	// The --passes=a,b option; returns the stop code (0 to go on).
	int ApplyPassesOption(const std::string& value, Config& config)
	{
		codeformat::FormatOptions checked;

		if (!SelectPasses(value, checked))
		{
			return STOP_CODE_BASE + EXIT_ERROR;
		}

		config.m_PassLists.push_back(value);

		return 0;
	}

	// Options with a value, and --help / --list-passes. NOT_AN_OPTION when `arg` is none of them, else the stop code
	// (0 to go on).
	int ApplyOption(const std::string& arg, Config& config)
	{
		constexpr int NOT_AN_OPTION = -1;
		std::string value;

		if (arg == "--help" || arg == "-h")
		{
			PrintUsage();

			return STOP_CODE_BASE + EXIT_OK;
		}

		if (arg == "--source-hash")
		{
			std::puts(TOOL_SOURCE_HASH);

			return STOP_CODE_BASE + EXIT_OK;
		}

		if (arg == "--list-passes")
		{
			ListPasses();

			return STOP_CODE_BASE + EXIT_OK;
		}

		if (TryGetOptionValue(arg, "--lines=", value))
		{
			return ApplyLinesOption(value, config);
		}

		if (TryGetOptionValue(arg, "--passes=", value))
		{
			return ApplyPassesOption(value, config);
		}

		if (TryGetOptionValue(arg, "--assume-filename=", value))
		{
			config.assumeFilename = value;
		}
		else if (TryGetOptionValue(arg, "--config=", value))
		{
			config.configFile = value;
		}
		else if (TryGetOptionValue(arg, "--clang-format-style=", value))
		{
			g_clangFormatStyle = value;
		}
		else if (TryGetOptionValue(arg, "--clang-format=", value))
		{
			config.m_ClangFormatExecutable = value;
		}
		else if (TryGetOptionValue(arg, "--jobs=", value))
		{
			config.m_JobCount = static_cast<unsigned>(std::strtoul(value.c_str(), nullptr, 10));
		}
		else
		{
			return NOT_AN_OPTION;
		}

		return 0;
	}

	// Returns 0 to continue, otherwise 100 + the exit code to stop with.
	int ParseCommandLine(int argc, char** argv, Config& config)
	{
		for (int i = 1; i < argc; ++i)
		{
			const std::string arg = argv[i];

			if (ApplyFlag(arg, config))
			{
				continue;
			}

			const int optionCode = ApplyOption(arg, config);

			if (optionCode > 0)
			{
				return optionCode;
			}

			if (optionCode == 0)
			{
				continue;
			}

			const std::size_t argLength = arg.size();

			if (argLength > 1 && arg[0] == '-')
			{
				std::fprintf(stderr, "CodeFormat: unknown option '%s'\n", arg.c_str());

				return STOP_CODE_BASE + EXIT_ERROR;
			}

			config.m_Files.push_back(arg);
		}

		return 0;
	}

	// True when a layout pass is on that can make clang-format lay the text out differently again: only with clang-format
	// and without line ranges.
	bool NeedsFormatRounds(const Config& config, const codeformat::FormatOptions& options)
	{
		const bool hasClangFormat = !config.m_ClangFormatExecutable.empty();
		const bool hasNoRanges = options.ranges.empty();
		const bool isBracePassOn = options.m_BraceOwnLine || options.m_RequiresBraceOwnLine || options.m_AssignmentRhsOwnLine;
		const bool isListPassOn = options.m_TemplateArgsOwnLine || options.m_ExpandInitializer || options.m_BlankBetweenBlocks;
		const bool isLayoutPassOn = isBracePassOn || isListPassOn || options.m_MoveAnonymousNamespace;

		return hasClangFormat && hasNoRanges && isLayoutPassOn;
	}

	// Formats `text` as the whole pipeline does: optional clang-format, then codeformat. Returns false on a tool failure.
	// `out` holds the final text when the result is true; `changed` says whether it differs from `text`.
	bool FormatPipeline
	(
		const Config& config,
		const codeformat::FormatOptions& baseOptions,
		const std::string& name,
		const std::string& text,
		codeformat::Workspace& work,
		std::string& out,
		std::string& clangFormatted,
		bool& changedFlags
	)
	{
		if (IsFileExcluded(baseOptions, name))
		{
			out = text;
			changedFlags = false;

			return true;
		}

		codeformat::FormatOptions options = baseOptions;
		options.m_IsHeaderFile = IsHeaderFileName(name);
		// KeepAuthorBreaks: note the author's layout before anything changes the text, put it back after the last round.
		const bool hasNoRanges = options.ranges.empty();
		const bool keepBreaks = options.m_KeepAuthorBreaks && hasNoRanges;
		codeformat::AuthorBreaks authorBreaks;

		if (keepBreaks)
		{
			codeformat::RecordAuthorBreaks(text, options, authorBreaks);
		}

		// its line ranges follow the lines clang-format moves
		codeformat::FormatOptions movedOptions = options;
		const std::string* current = &text;

		if (!config.m_ClangFormatExecutable.empty())
		{
			const std::string& executable = config.m_ClangFormatExecutable;
			const bool isFormatted = options.ranges.empty()
				? RunClangFormat(executable, name, text, nullptr, clangFormatted)
				: RunClangFormatOnRanges(executable, name, text, movedOptions.ranges, clangFormatted);

			if (!isFormatted)
			{
				return false;
			}

			current = &clangFormatted;
		}

		std::string codeformatOut;
		const bool codeformatChanged = codeformat::Format(*current, movedOptions, work, codeformatOut);

		out = codeformatChanged ? std::move(codeformatOut) : *current;
		changedFlags = out != text;
		// The standard's layout passes can produce text that clang-format would lay out differently again (it joins `= {`
		// and `Call(x, {` back up), so run the pair again until nothing changes. Cheap: files that are already stable stop
		// after the first round, and nothing loops unless one of those passes is on.
		const bool needsRounds = NeedsFormatRounds(config, options);

		for (codeformat::u32 round = 1; needsRounds && changedFlags && round < options.m_MaxRounds; ++round)
		{
			std::string next;

			if (!RunClangFormat(config.m_ClangFormatExecutable, name, out, nullptr, clangFormatted))
			{
				return false;
			}

			std::string formatted;
			next = codeformat::Format(clangFormatted, options, work, formatted)
				? std::move(formatted)
				: clangFormatted;

			if (next == out)
			{
				break;
			}

			out = std::move(next);
		}

		if (keepBreaks)
		{
			// After the rounds: another clang-format run would join the restored breaks again.
			std::string restored;

			if (codeformat::RestoreAuthorBreaks(out, authorBreaks, restored))
			{
				out = std::move(restored);
			}

			changedFlags = out != text;
		}

		if (options.m_FinalLayout && hasNoRanges)
		{
			std::string laidOut;

			if (codeformat::ApplyFinalLayout(out, options, laidOut))
			{
				out = std::move(laidOut);
			}

			changedFlags = out != text;
		}

		return true;
	}

	// Persistent mode.
	//
	// One request:
	//   - A header line F <nameLen> <textLen> <firstLine> <lastLine>. Lines are 1-based, 0 0 = whole file.
	//   - Then `nameLen` bytes of file name, then `textLen` bytes of text.
	//
	// Answer:
	//   - R <len> <changed>, then `len` bytes of formatted text.
	//   - Or E <len>, then a message.
	//   - The workspace is reused, so a request allocates nothing once warm.
	//
	// The author's line breaks:
	//   - An optional fifth number <origLen> says that `origLen` more bytes follow the text.
	//   - Those bytes are the text as the author wrote it, before clang-format.
	//   - With KeepAuthorBreaks on, the answer then has the author's line breaks put back.
	//
	// Settings request:
	//   - `P` (alone on its line) asks for the settings of the pipeline.
	//   - The answer is R <len> 0, then `MaxRounds <n>` (from .codeformat).
	//   - When KeepAuthorBreaks is on, `KeepAuthorBreaks 1` follows.
	//
	// Older servers:
	//   - An editor sends the fifth number only after seeing the `KeepAuthorBreaks 1` line.
	//   - So a server older than P, which answers P with E, never receives a request it would misread.
	//
	// Document requests:
	//   - They keep the text and tokens between calls.
	//   - An edit re-lexes only the damaged tokens.
	//   - A range request scans only around its lines and answers with edits, not the whole text.
	//
	// Open or replace a document:
	//   - O <idLen> <textLen>, followed by: id, text
	//   - Answer: K 0
	//
	// Apply a byte-offset edit:
	//   - C <idLen> <offset> <remove> <n>, followed by: id, insert
	//   - Answer: K 0, or E if the id is unknown.
	//
	// Get the edits formatting those lines:
	//   - G <idLen> <first> <last>, followed by: id
	//   - Answer: X <len> + per edit `<offset> <remove> <textLen>` line and the text bytes.
	//
	// Errors:
	//   - A header that cannot be read is answered with E and ends the server.
	//   - Why: the bytes after it cannot be told from headers.
	using Documents = std::map<std::string, codeformat::Document>;

	// Room for the longest header line a request carries.
	constexpr std::size_t SERVER_HEADER_BYTES = 128;

	// Upper bound of one edit's `<offset> <remove> <textLen>` line: three 10-digit numbers, two blanks and a newline.
	constexpr std::size_t MAX_EDIT_HEADER_BYTES = 33;

	bool ReadExact(std::string& into, unsigned long size)
	{
		into.resize(size);

		if (size == 0)
		{
			return true;
		}

		return std::fread(into.data(), 1, size, stdin) == size;
	}

	void Reply(const char* header, const std::string& payload)
	{
		std::printf("%s %zu\n", header, payload.size());
		std::fwrite(payload.data(), 1, payload.size(), stdout);
		std::fflush(stdout);
	}

	// What a document request header (an O, C or G line) says.
	struct DocumentRequestHeader
	{
		char m_Type = 0;
		unsigned long m_IdLength = 0;
		unsigned long m_First = 0; // O: text length; C: byte offset; G: first line
		unsigned long m_Second = 0; // C: bytes to remove; G: last line
		unsigned long m_BodyLength = 0; // bytes of text that follow the id
	};

	// False when the header does not carry the numbers its type needs.
	bool ParseDocumentRequestHeader(const char* header, DocumentRequestHeader& request)
	{
		unsigned long thirdNumber = 0;
		int parsedCount = 0;
		int expectedCount = 0;
		request.m_Type = header[0];

		if (request.m_Type == 'O')
		{
			parsedCount = std::sscanf(header, "O %lu %lu", &request.m_IdLength, &request.m_First);
			expectedCount = 2;
			request.m_BodyLength = request.m_First;
		}
		else if (request.m_Type == 'C')
		{
			parsedCount = std::sscanf
			(
				header,
				"C %lu %lu %lu %lu",
				&request.m_IdLength,
				&request.m_First,
				&request.m_Second,
				&thirdNumber
			);

			expectedCount = 4;
			request.m_BodyLength = thirdNumber;
		}
		else
		{
			parsedCount = std::sscanf(header, "G %lu %lu %lu", &request.m_IdLength, &request.m_First, &request.m_Second);

			expectedCount = 3;
		}

		return parsedCount == expectedCount;
	}

	// One `<offset> <remove> <textLen>` line and the text bytes per edit.
	std::string SerializeEdits(const codeformat::EditTable& edits)
	{
		std::string payload;
		payload.reserve(edits.m_TextPool.size() + edits.Count() * MAX_EDIT_HEADER_BYTES);

		for (codeformat::u32 e = 0; e < edits.Count(); ++e)
		{
			payload += std::to_string(edits.offset[e]) + " " + std::to_string(edits.m_RemoveLengths[e]) + " " +
				std::to_string(edits.m_TextLengths[e]) + "\n";
			payload.append(edits.m_TextPool, edits.m_TextOffsets[e], edits.m_TextLengths[e]);
		}

		return payload;
	}

	// False when the server cannot go on: the request's bytes did not arrive, or its header cannot be read.
	bool HandleDocumentRequest
	(
		const codeformat::FormatOptions& serverOptions,
		const char* header,
		Documents& documents,
		codeformat::Workspace& work,
		codeformat::EditTable& edits
	)
	{
		DocumentRequestHeader request;

		if (!ParseDocumentRequestHeader(header, request))
		{
			Reply("E", "bad request");

			return false;
		}

		std::string id;
		std::string body;

		const bool hasId = ReadExact(id, request.m_IdLength);

		if (!hasId)
		{
			return false;
		}

		const bool hasBody = ReadExact(body, request.m_BodyLength);

		if (!hasBody)
		{
			return false;
		}

		if (request.m_Type == 'O')
		{
			documents[id].SetText(std::move(body));
			Reply("K", "");

			return true;
		}

		const auto it = documents.find(id);

		if (it == documents.end())
		{
			Reply("E", "unknown document");

			return true;
		}

		if (request.m_Type == 'C')
		{
			it->second
				.ApplyEdit(static_cast<codeformat::u32>(request.m_First), static_cast<codeformat::u32>(request.m_Second), body);

			Reply("K", "");

			return true;
		}

		if (IsFileExcluded(serverOptions, id))
		{
			Reply("X", ""); // excluded: no edits

			return true;
		}

		codeformat::FormatOptions options = serverOptions;
		options.ranges.clear();
		options.ranges.push_back
		(
			{
				static_cast<codeformat::u32>(request.m_First),
				static_cast<codeformat::u32>(request.m_Second),
			}
		);

		it->second.FormatRange(options, work, edits);
		Reply("X", SerializeEdits(edits));

		return true;
	}

	// The pipeline settings an editor must follow to give the command line's result: one `Name value` per line.
	void ReplyPipelineSettings(const codeformat::FormatOptions& serverOptions)
	{
		std::string answer = "MaxRounds " + std::to_string(serverOptions.m_MaxRounds) + "\n";

		if (serverOptions.m_KeepAuthorBreaks)
		{
			// the editor sends the original text only after this line
			answer += "KeepAuthorBreaks 1\n";
		}

		std::printf("R %zu 0\n%s", answer.size(), answer.c_str());
		std::fflush(stdout);
	}

	// Buffers every format request reuses, so a warm server allocates nothing.
	struct ServerBuffers
	{
		std::string m_Name;
		std::string m_Text;
		std::string m_Original;
		std::string m_Restored;
		std::string m_LaidOut;
		std::string m_Out;
	};

	// Formats the text of one `F` request (header already read); false when the server cannot go on.
	bool HandleFormatRequest
	(
		const codeformat::FormatOptions& serverOptions,
		const char* header,
		codeformat::Workspace& work,
		ServerBuffers& buffers
	)
	{
		unsigned long nameLength = 0;
		unsigned long textLength = 0;
		unsigned long first = 0;
		unsigned long last = 0;
		unsigned long originalLength = 0;
		const int fieldCount =
			std::sscanf(header, "F %lu %lu %lu %lu %lu", &nameLength, &textLength, &first, &last, &originalLength);

		if (fieldCount != 4 && fieldCount != 5)
		{
			Reply("E", "bad request");

			return false;
		}

		std::string& name = buffers.m_Name;
		std::string& text = buffers.m_Text;
		name.resize(nameLength);
		text.resize(textLength);

		bool hasRequest = true;

		if (nameLength > 0)
		{
			hasRequest = std::fread(name.data(), 1, nameLength, stdin) == nameLength;
		}

		if (hasRequest && textLength > 0)
		{
			hasRequest = std::fread(text.data(), 1, textLength, stdin) == textLength;
		}

		if (hasRequest)
		{
			hasRequest = ReadExact(buffers.m_Original, originalLength);
		}

		if (!hasRequest)
		{
			return false;
		}

		if (IsFileExcluded(serverOptions, name))
		{
			std::printf("R %zu 0\n", text.size()); // excluded: the text comes back unchanged
			std::fwrite(text.data(), 1, text.size(), stdout);
			std::fflush(stdout);

			return true;
		}

		codeformat::FormatOptions options = serverOptions;
		options.m_IsHeaderFile = IsHeaderFileName(name);
		options.ranges.clear();

		if (first != 0 || last != 0)
		{
			options.ranges.push_back
			(
				{
					static_cast<codeformat::u32>(first),
					static_cast<codeformat::u32>(last),
				}
			);
		}

		bool changed = codeformat::Format(text, options, work, buffers.m_Out);
		const std::string* answer = changed ? &buffers.m_Out : &text;

		const bool hasNoRanges = options.ranges.empty();
		const bool hasOriginal = !buffers.m_Original.empty();

		if (options.m_KeepAuthorBreaks && hasNoRanges && hasOriginal)
		{
			codeformat::AuthorBreaks authorBreaks;
			codeformat::RecordAuthorBreaks(buffers.m_Original, options, authorBreaks);

			if (codeformat::RestoreAuthorBreaks(*answer, authorBreaks, buffers.m_Restored))
			{
				answer = &buffers.m_Restored;
				changed = buffers.m_Restored != text;
			}
		}

		// Like the kept breaks: only in the editor's last round, the one that sends the original text.
		if (options.m_FinalLayout && hasNoRanges && hasOriginal)
		{
			if (codeformat::ApplyFinalLayout(*answer, options, buffers.m_LaidOut))
			{
				answer = &buffers.m_LaidOut;
				changed = buffers.m_LaidOut != text;
			}
		}

		const std::string& result = *answer;
		std::printf("R %zu %d\n", result.size(), changed ? 1 : 0);
		std::fwrite(result.data(), 1, result.size(), stdout);
		std::fflush(stdout);

		return true;
	}

	int RunServer(const codeformat::FormatOptions& serverOptions)
	{
		Documents documents;
		codeformat::EditTable scratchEdits;
		codeformat::Workspace work;
		ServerBuffers buffers;
		char header[SERVER_HEADER_BYTES];

		while (std::fgets(header, sizeof(header), stdin))
		{
			if (header[0] == 'P')
			{
				ReplyPipelineSettings(serverOptions);

				continue;
			}

			const bool isDocumentRequest = header[0] == 'O' || header[0] == 'C' || header[0] == 'G';
			const bool canGoOn = isDocumentRequest
				? HandleDocumentRequest(serverOptions, header, documents, work, scratchEdits)
				: HandleFormatRequest(serverOptions, header, work, buffers);

			if (!canGoOn)
			{
				return EXIT_ERROR;
			}
		}

		return EXIT_OK;
	}

	// One row of --report: what one pass would change.
	struct PassReportRow
	{
		std::size_t files = 0;
		std::size_t edits = 0;
		std::size_t lines = 0;
	};

	// How --report fared with one file.
	enum class ReportFileResult : codeformat::u8
	{
		SKIPPED,
		FAILED,
		SCANNED,
	};

	// Runs every enabled pass alone over `text` and adds what it would change to `rows`.
	void CountPassEdits
	(
		const std::string& text,
		const codeformat::FormatOptions& options,
		codeformat::Workspace& work,
		std::string& out,
		std::vector<PassReportRow>& rows
	)
	{
		codeformat::FormatOptions only = options;
		std::vector<codeformat::u32> distinctLines;

		for (std::size_t i = 0; i < codeformat::PassCount(); ++i)
		{
			if (!(options.*(codeformat::PassAt(i).m_EnabledFlag)))
			{
				continue;
			}

			for (std::size_t k = 0; k < codeformat::PassCount(); ++k)
			{
				only.*(codeformat::PassAt(k).m_EnabledFlag) = k == i;
			}

			codeformat::Format(text, only, work, out);
			const codeformat::EditTable& edits = work.m_Edits;

			if (edits.Count() == 0)
			{
				continue;
			}

			distinctLines.assign(edits.line.begin(), edits.line.end());
			std::sort(distinctLines.begin(), distinctLines.end());
			distinctLines.erase(std::unique(distinctLines.begin(), distinctLines.end()), distinctLines.end());

			rows[i].files += 1;
			rows[i].edits += edits.Count();
			rows[i].lines += distinctLines.size();
		}
	}

	// --report for one file: read it, run clang-format when asked, count what each pass would change.
	ReportFileResult ReportFile
	(
		const Config& config,
		const FileOptions& fileOptions,
		std::size_t file,
		codeformat::Workspace& work,
		std::string& text,
		std::string& scratch,
		std::string& out,
		std::vector<PassReportRow>& rows
	)
	{
		const std::string& path = config.m_Files[file];
		codeformat::FormatOptions options = fileOptions.m_Options[fileOptions.m_OptionIndexes[file]];
		options.m_IsHeaderFile = IsHeaderFileName(path);

		if (IsFileExcluded(options, path))
		{
			return ReportFileResult::SKIPPED;
		}

		if (!ReadFileContents(path, text))
		{
			std::fprintf(stderr, "CodeFormat: cannot read %s\n", path.c_str());

			return ReportFileResult::FAILED;
		}

		const std::string* current = &text;

		if (!config.m_ClangFormatExecutable.empty())
		{
			const std::string& executable = config.m_ClangFormatExecutable;
			const bool isFormatted = options.ranges.empty()
				? RunClangFormat(executable, path, text, nullptr, scratch)
				: RunClangFormatOnRanges(executable, path, text, options.ranges, scratch);

			if (!isFormatted)
			{
				std::fprintf(stderr, "CodeFormat: clang-format failed on %s\n", path.c_str());

				return ReportFileResult::FAILED;
			}

			current = &scratch;
		}

		CountPassEdits(*current, options, work, out, rows);

		return ReportFileResult::SCANNED;
	}

	// The report table: a row for every pass that is on in at least one of the option sets, then the scanned count.
	void PrintPassReport(const std::vector<PassReportRow>& rows, const FileOptions& fileOptions, std::size_t scannedFileCount)
	{
		std::printf("pass\tfiles\tedits\tlines\n");

		for (std::size_t i = 0; i < rows.size(); ++i)
		{
			const bool isEnabled = std::any_of
			(
				fileOptions.m_Options.begin(),
				fileOptions.m_Options.end(),
				[i](const codeformat::FormatOptions& options)
				{
					return options.*(codeformat::PassAt(i).m_EnabledFlag);
				}
			);

			if (isEnabled)
			{
				std::printf("%s\t%zu\t%zu\t%zu\n", codeformat::PassAt(i).m_Name, rows[i].files, rows[i].edits, rows[i].lines);
			}
		}

		std::printf("scanned\t%zu\t\t\n", scannedFileCount);
	}

	// --report: for every enabled pass, on its own (after clang-format when --clang-format is given): in how many files it
	// would change something, how many edits that is and on how many distinct lines. Tab separated, one row per pass.
	int RunReport(const Config& config)
	{
		FileOptions fileOptions;

		if (!LoadFileOptions(config, fileOptions))
		{
			return EXIT_ERROR;
		}

		if (config.m_Files.empty()) // no file: list the passes the current folder's settings enable
		{
			fileOptions.m_Options.emplace_back();
			const std::filesystem::path path = ConfigPathFor(config, std::filesystem::current_path());

			if (!LoadOptions(config, path, fileOptions.m_Options.back()))
			{
				return EXIT_ERROR;
			}
		}

		std::vector<PassReportRow> rows(codeformat::PassCount());
		codeformat::Workspace work;
		std::string text;
		std::string scratch;
		std::string out;
		std::size_t scannedFileCount = 0;
		int exitCode = EXIT_OK;

		for (std::size_t file = 0; file < config.m_Files.size(); ++file)
		{
			const ReportFileResult result = ReportFile(config, fileOptions, file, work, text, scratch, out, rows);

			scannedFileCount += result == ReportFileResult::SCANNED ? 1 : 0;

			if (result == ReportFileResult::FAILED)
			{
				exitCode = EXIT_ERROR;
			}
		}

		PrintPassReport(rows, fileOptions, scannedFileCount);

		return exitCode;
	}

	// --stdin: formats the text from stdin as the file named by --assume-filename.
	int RunStdin(const Config& config)
	{
		std::string text;
		std::string out;
		std::string scratch;
		bool changed = false;
		codeformat::Workspace work;
		codeformat::FormatOptions options;

		if (!LoadOptions(config, ConfigPathFor(config, FolderOf(config.assumeFilename)), options))
		{
			return EXIT_ERROR;
		}

		const bool isRead = ReadStream(stdin, text);

		if (!isRead)
		{
			std::fprintf(stderr, "CodeFormat: failed to read stdin or run clang-format\n");

			return EXIT_ERROR;
		}

		const bool isFormatted = FormatPipeline(config, options, config.assumeFilename, text, work, out, scratch, changed);

		if (!isFormatted)
		{
			std::fprintf(stderr, "CodeFormat: failed to read stdin or run clang-format\n");

			return EXIT_ERROR;
		}

		if (config.m_IsCheckOnly)
		{
			return changed ? EXIT_CHANGES : EXIT_OK;
		}

		std::fwrite(out.data(), 1, out.size(), stdout);

		return EXIT_OK;
	}

	// Formats every file of the command line on the worker threads; `changed` and `failed` get one flag per file and
	// `outputs` the formatted text (written in place instead when -i is given).
	void FormatFilesInParallel
	(
		const Config& config,
		const FileOptions& fileOptions,
		std::vector<unsigned char>& changed,
		std::vector<unsigned char>& failed,
		std::vector<std::string>& outputs
	)
	{
		const std::size_t fileCount = config.m_Files.size();
		const unsigned workers = toolscommon::ResolveWorkerCount(config.m_JobCount, fileCount);
		std::vector<codeformat::Workspace> workspaces(workers);

		toolscommon::ParallelFor
		(
			fileCount,
			workers,
			[&](std::size_t index, unsigned worker)
			{
				std::string text;
				std::string scratch;
				bool didChange = false;

				const bool isRead = ReadFileContents(config.m_Files[index], text);

				if (!isRead)
				{
					failed[index] = 1;

					return;
				}

				const bool isFormatted = FormatPipeline
				(
					config,
					fileOptions.m_Options[fileOptions.m_OptionIndexes[index]],
					config.m_Files[index],
					text,
					workspaces[worker],
					outputs[index],
					scratch,
					didChange
				);

				if (!isFormatted)
				{
					failed[index] = 1;

					return;
				}

				changed[index] = didChange ? 1 : 0;

				if (didChange && config.m_WritesInPlace && !config.m_IsCheckOnly)
				{
					if (!WriteFileContents(config.m_Files[index], outputs[index]))
					{
						failed[index] = 1;
					}

					outputs[index].clear();
				}
			}
		);
	}

	// Reports the outcome per file in command-line order and returns the exit code.
	int ReportFileOutcomes
	(
		const Config& config,
		const std::vector<unsigned char>& changed,
		const std::vector<unsigned char>& failed,
		const std::vector<std::string>& outputs
	)
	{
		int exitCode = EXIT_OK;

		for (std::size_t i = 0; i < config.m_Files.size(); ++i)
		{
			if (failed[i])
			{
				std::fprintf(stderr, "CodeFormat: cannot process '%s'\n", config.m_Files[i].c_str());

				exitCode = EXIT_ERROR;
			}
			else if (config.m_IsCheckOnly && changed[i])
			{
				std::printf("%s\n", config.m_Files[i].c_str());
				exitCode = exitCode == EXIT_ERROR ? exitCode : EXIT_CHANGES;
			}
			else if (!config.m_WritesInPlace && !config.m_IsCheckOnly)
			{
				const std::string& data = outputs[i];
				std::fwrite(data.data(), 1, data.size(), stdout);
			}
		}

		return exitCode;
	}

	// The files on the command line, formatted in parallel.
	int RunFiles(const Config& config)
	{
		if (config.m_Files.empty())
		{
			PrintUsage();

			return EXIT_ERROR;
		}

		const std::size_t fileCount = config.m_Files.size();

		if (!config.m_WritesInPlace && !config.m_IsCheckOnly && fileCount > 1)
		{
			std::fprintf(stderr, "CodeFormat: several files need -i or --check\n");

			return EXIT_ERROR;
		}

		FileOptions fileOptions;

		if (!LoadFileOptions(config, fileOptions))
		{
			return EXIT_ERROR;
		}

		std::vector<unsigned char> changed(fileCount, 0);
		std::vector<unsigned char> failed(fileCount, 0);
		std::vector<std::string> outputs(fileCount);
		FormatFilesInParallel(config, fileOptions, changed, failed, outputs);

		return ReportFileOutcomes(config, changed, failed, outputs);
	}
} // namespace

int main(int argc, char** argv)
{
#ifdef _WIN32
	_setmode(_fileno(stdout), _O_BINARY);
	_setmode(_fileno(stdin), _O_BINARY);
#endif
	Config config;

	if (const int code = ParseCommandLine(argc, argv, config))
	{
		return code - STOP_CODE_BASE;
	}

	if (config.m_IsServerMode)
	{
		codeformat::FormatOptions options;

		if (!LoadOptions(config, ConfigPathFor(config, std::filesystem::current_path()), options))
		{
			return EXIT_ERROR;
		}

		return RunServer(options);
	}

	if (config.m_IsReportMode)
	{
		return RunReport(config);
	}

	if (config.useStdin)
	{
		return RunStdin(config);
	}

	return RunFiles(config);
}
