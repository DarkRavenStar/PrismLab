// Main.cpp - codeformat command line. See README.md for every usage.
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
#include "FileIo.h"
#include "ParallelFor.h"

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
    std::vector<std::string> m_PassLists;           // every --passes, in order; applied over the .codeformat
    std::vector<codeformat::LineRange> m_Ranges;    // every --lines
    std::string assumeFilename = "stdin.cpp";
    std::string m_ClangFormatExecutable; // empty: do not run clang-format first
    bool m_WritesInPlace = false;
    bool m_IsCheckOnly = false;
    bool useStdin = false;
    bool m_IsServerMode = false;
    bool m_IsReportMode = false;  // --report: per pass, how many edits and lines it would change
    bool useConfigFile = true;
    std::string configFile;  // --config=FILE; empty: the nearest .codeformat above each file
    unsigned m_JobCount = 0;
};

using toolscommon::ReadFileContents;
using toolscommon::ReadStream;
using toolscommon::WriteFileContents;

std::string g_clangFormatStyle;  // --clang-format-style=FILE: use this .clang-format instead of searching from the file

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
    const std::string name = "codeformat_" + std::to_string(toolscommon::CurrentProcessId()) + "_" +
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
    const bool needsQuotes = arg.empty() || arg.find_first_of(" \t\n\v\"") != std::string::npos;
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

// Runs clang-format directly via CreateProcessA with anonymous stdin/stdout pipes and an explicit
// PROC_THREAD_ATTRIBUTE_HANDLE_LIST: zero temp files, zero cmd.exe shell overhead, zero cross-thread handle leaks.
bool RunClangFormat(
    const std::string& executablePath,
    const std::string& fileName,
    const std::string& input,
    const codeformat::LineRange* lines,
    std::string& output
)
{
    output.clear();
    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;

    HANDLE stdinRead = nullptr;
    HANDLE stdinWrite = nullptr;
    HANDLE stdoutRead = nullptr;
    HANDLE stdoutWrite = nullptr;
    if (!CreatePipe(&stdinRead, &stdinWrite, &sa, 0) || !CreatePipe(&stdoutRead, &stdoutWrite, &sa, 0))
    {
        if (stdinRead) CloseHandle(stdinRead);
        if (stdinWrite) CloseHandle(stdinWrite);
        if (stdoutRead) CloseHandle(stdoutRead);
        if (stdoutWrite) CloseHandle(stdoutWrite);
        return false;
    }
    SetHandleInformation(stdinWrite, HANDLE_FLAG_INHERIT, 0);
    SetHandleInformation(stdoutRead, HANDLE_FLAG_INHERIT, 0);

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
    std::vector<char> cmdLine(cmd.begin(), cmd.end());
    cmdLine.push_back('\0');

    SIZE_T attrListSize = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &attrListSize);
    std::vector<unsigned char> attrBuffer(attrListSize);
    auto* attrList = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attrBuffer.data());
    HANDLE inheritedHandles[2] = { stdinRead, stdoutWrite };
    bool attrReady = InitializeProcThreadAttributeList(attrList, 1, 0, &attrListSize) != FALSE &&
                     UpdateProcThreadAttribute(
                         attrList,
                         0,
                         PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
                         inheritedHandles,
                         sizeof(inheritedHandles),
                         nullptr,
                         nullptr
                     ) != FALSE;

    STARTUPINFOEXA si{};
    si.StartupInfo.cb = sizeof(si);
    si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    si.StartupInfo.hStdInput = stdinRead;
    si.StartupInfo.hStdOutput = stdoutWrite;
    si.StartupInfo.hStdError = GetStdHandle(STD_ERROR_HANDLE);
    si.lpAttributeList = attrReady ? attrList : nullptr;

    PROCESS_INFORMATION pi{};
    const DWORD flags = CREATE_NO_WINDOW | (attrReady ? EXTENDED_STARTUPINFO_PRESENT : 0);
    const BOOL started = CreateProcessA(
        nullptr,
        cmdLine.data(),
        nullptr,
        nullptr,
        TRUE,
        flags,
        nullptr,
        nullptr,
        &si.StartupInfo,
        &pi
    );

    if (attrReady)
    {
        DeleteProcThreadAttributeList(attrList);
    }
    CloseHandle(stdinRead);
    CloseHandle(stdoutWrite);

    if (!started)
    {
        CloseHandle(stdinWrite);
        CloseHandle(stdoutRead);
        return false;
    }

    // Feed stdin on a helper thread while reading stdout so large files cannot deadlock the pipe buffer.
    bool writeOk = true;
    std::thread writer(
        [&]()
        {
            const char* ptr = input.data();
            std::size_t remaining = input.size();
            while (remaining > 0)
            {
                const DWORD chunk = static_cast<DWORD>(std::min<std::size_t>(remaining, 65536));
                DWORD written = 0;
                if (!WriteFile(stdinWrite, ptr, chunk, &written, nullptr) || written == 0)
                {
                    writeOk = false;
                    break;
                }
                ptr += written;
                remaining -= written;
            }
            CloseHandle(stdinWrite);
        }
    );

    char buffer[65536];
    DWORD bytesRead = 0;
    while (ReadFile(stdoutRead, buffer, sizeof(buffer), &bytesRead, nullptr) && bytesRead > 0)
    {
        output.append(buffer, bytesRead);
    }
    CloseHandle(stdoutRead);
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
bool RunClangFormat(
    const std::string& executablePath,
    const std::string& fileName,
    const std::string& input,
    const codeformat::LineRange* lines,
    std::string& output
)
{
    const std::string temp = TempFilePath();
    std::FILE* tempFile = std::fopen(temp.c_str(), "wb");
    if (tempFile == nullptr || !toolscommon::WriteAndClose(tempFile, input))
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
    const bool hasOpenLine = !text.empty() && text.back() != '\n';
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
        if (!merged.empty() && range.first <= static_cast<std::uint64_t>(merged.back().last) + 1)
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
bool RunClangFormatOnRanges(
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
            continue;  // past the end of the text: nothing for clang-format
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
    std::puts("usage: codeformat [options] <files...>\n"
              "       codeformat [options] --stdin [--assume-filename=NAME]   (formatted text on stdout)\n"
              "  -i                    rewrite files in place\n"
              "  --check               write names of files that would change, exit 1 if any\n"
              "  --lines=A:B           only edit lines A..B (1-based, inclusive); repeatable\n"
              "  --passes=a,b          run only these passes (see --list-passes)\n"
              "  --clang-format[=EXE]  run clang-format first (default exe: clang-format), then codeformat\n"
              "  --clang-format-style=F  use that .clang-format file for the clang-format run\n"
              "  --config=F, --no-config  .codeformat file (default: the nearest above each file; above\n"
              "                        --assume-filename for --stdin; above the current folder for --server)\n"
              "  --report              per pass: files, edits and lines it would change (no output files)\n"
              "  --server              persistent mode for editors, framed requests on stdin (see RunServer)\n"
              "  --jobs=N              worker threads for several files (default: hardware threads)\n"
              "  --list-passes, --help");
}

void ListPasses()
{
    for (std::size_t i = 0; i < codeformat::PassCount(); ++i)
    {
        std::printf("%-16s %s\n", codeformat::PassAt(i).m_Name, codeformat::PassAt(i).m_Summary);
    }
    // An option of the pipeline, not a pass: it needs the original text, so --passes has no switch for it.
    std::printf("%-16s %s\n", "keep-author-breaks",
                "option (KeepAuthorBreaks: true in .codeformat), not a pass: operator chains, method chains, ternaries, one-line lambdas and braced lists of plain values the author laid out line by line keep their breaks");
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

// The paren pass runs from the flag m_ParenOwnLine; the mode says how it treats declarations. Keep the two telling the
// same story whichever of --passes, the old form or the YAML key set the flag last.
void SyncParenOwnLineMode(codeformat::FormatOptions& options)
{
    if (!options.m_ParenOwnLine)
    {
        options.m_ParenOwnLineMode = codeformat::ParenOwnLineMode::OFF;
    }
    else if (options.m_ParenOwnLineMode == codeformat::ParenOwnLineMode::OFF)
    {
        options.m_ParenOwnLineMode = codeformat::ParenOwnLineMode::CALLS_AND_DECLARATIONS;  // the pass's own default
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
        return true;  // an empty list switches every pass off (clang-format only)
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
            std::fprintf(stderr, "codeformat: unknown pass '%s'\n", name.c_str());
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
    if (result.ec != std::errc() || result.ptr != end)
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

bool LoadYamlConfigEntry(const codeformat::ConfigEntry& entry, codeformat::FormatOptions& options, YamlLoadState& state, std::string& error)
{
    if (!entry.childKey.empty() && entry.key != "ExpandInitializer" && entry.key != "BlankLineGroups")
    {
        error = "nested values are not supported for '" + entry.key + "'";
        return false;
    }
    if (entry.key == "Version")
    {
        codeformat::u32 version = 0;
        if (!entry.childKey.empty() || !ReadConfigInteger(entry, version, error))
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
    if (entry.key == "ClangFormat")
    {
        std::string path;
        return entry.childKey.empty() && ReadConfigString(entry, path, error);
    }
    if (entry.key == "MaxRounds")
    {
        if (!entry.childKey.empty() || !ReadConfigInteger(entry, options.m_MaxRounds, error))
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
    if (entry.key == "ParenOwnLine")
    {
        std::string mode;
        if (!entry.childKey.empty() || !ReadConfigString(entry, mode, error))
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
        else
        {
            error = "ParenOwnLine must be Calls, CallsAndDeclarations or Off";
            return false;
        }
        return true;
    }
    if (entry.key == "ParenOwnLineMinArguments")
    {
        return entry.childKey.empty() && ReadConfigInteger(entry, options.m_ParenOwnLineMinArguments, error);
    }
    if (entry.key == "TrailingComma")
    {
        return entry.childKey.empty() && ReadConfigBoolean(entry, options.m_TrailingComma, error);
    }
    if (entry.key == "BraceOwnLine")
    {
        return entry.childKey.empty() && ReadConfigBoolean(entry, options.m_BraceOwnLine, error);
    }
    if (entry.key == "BlankBetweenBlocks")
    {
        return entry.childKey.empty() && ReadConfigBoolean(entry, options.m_BlankBetweenBlocks, error);
    }
    if (entry.key == "RequiresBraceOwnLine")
    {
        return entry.childKey.empty() && ReadConfigBoolean(entry, options.m_RequiresBraceOwnLine, error);
    }
    if (entry.key == "OneOperandPerLine")
    {
        if (!entry.childKey.empty() || entry.value.kind != codeformat::ConfigValueKind::LIST)
        {
            error = "expects a flow list";
            return false;
        }
        options.m_OneOperandPerLine = entry.value.list;
        return true;
    }
    if (entry.key == "AssignmentRhsOwnLine")
    {
        return entry.childKey.empty() && ReadConfigBoolean(entry, options.m_AssignmentRhsOwnLine, error);
    }
    if (entry.key == "TemplateArgsOwnLine")
    {
        return entry.childKey.empty() && ReadConfigBoolean(entry, options.m_TemplateArgsOwnLine, error);
    }
    if (entry.key == "TrailingCommentAbove")
    {
        return entry.childKey.empty() && ReadConfigBoolean(entry, options.m_TrailingCommentAbove, error);
    }
    if (entry.key == "ColumnLimit" || entry.key == "TabWidth")
    {
        codeformat::u32& target = entry.key == "ColumnLimit" ? options.m_ColumnLimit : options.m_TabWidth;
        if (!entry.childKey.empty() || !ReadConfigInteger(entry, target, error))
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
    if (entry.key == "TokenPasteSpaces")
    {
        return entry.childKey.empty() && ReadConfigBoolean(entry, options.m_TokenPasteSpaces, error);
    }
    if (entry.key == "ConstructorEmptyBody")
    {
        return entry.childKey.empty() && ReadConfigBoolean(entry, options.m_ConstructorEmptyBody, error);
    }
    if (entry.key == "KeepAuthorBreaks")
    {
        return entry.childKey.empty() && ReadConfigBoolean(entry, options.m_KeepAuthorBreaks, error);
    }
    if (entry.key == "ExpandInitializer")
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
    if (entry.key == "BlankLineGroups")
    {
        if (entry.childKey != "AroundMultiLineStatements")
        {
            error = "BlankLineGroups supports AroundMultiLineStatements";
            return false;
        }
        return ReadConfigBoolean(entry, options.m_BlankLineGroupsAroundMultiLineStatements, error);
    }
    error = "unknown key '" + entry.key + "'";
    return false;
}

// How a config file load ended. An unreadable file found by searching is skipped (it always was); an invalid one stops.
enum class ConfigLoadResult : codeformat::u8
{
    LOADED,
    UNREADABLE,
    INVALID,
};

// YAML is the current form. The parser still recognizes the legacy form so existing repositories migrate one release at a time.
// The legacy form behaves exactly as before the YAML reader: unknown keys and unknown passes only warn.
ConfigLoadResult LoadConfigFile(const std::filesystem::path& path, codeformat::FormatOptions& options, std::string& error)
{
    std::ifstream in(path, std::ios::binary);
    if (!in)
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
        std::fprintf(stderr, "codeformat: .codeformat uses the old key = value form; see templates/.codeformat for the YAML form\n");
        for (const codeformat::ConfigEntry& entry : parsed.entries)
        {
            if (entry.key == "passes")
            {
                SelectPasses(entry.value.text, options);  // an unknown name is reported there and skipped, as before
            }
            else if (entry.key == "expand_min_fields")
            {
                options.m_ExpandMinFieldCount = static_cast<codeformat::u32>(std::strtoul(entry.value.text.c_str(), nullptr, 10));
            }
            else if (entry.key == "matrix_size")
            {
                options.matrixSize = static_cast<codeformat::u32>(std::strtoul(entry.value.text.c_str(), nullptr, 10));
            }
            else
            {
                std::fprintf(stderr, "codeformat: %s: unknown key '%s'\n", path.string().c_str(), entry.key.c_str());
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
    return config.configFile.empty() ? FindConfigFile(folder) : std::filesystem::path(config.configFile);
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
        // A .codeformat found by searching that cannot be read is skipped, as it always was; --config=FILE must be readable.
        if (loaded == ConfigLoadResult::INVALID || (loaded == ConfigLoadResult::UNREADABLE && !config.configFile.empty()))
        {
            std::fprintf(stderr, "codeformat: %s: %s\n", path.string().c_str(), error.c_str());
            return false;
        }
    }
    for (const std::string& passList : config.m_PassLists)
    {
        SelectPasses(passList, options);  // the names were checked when the command line was read
    }
    options.ranges = config.m_Ranges;
    return true;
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
    std::vector<std::size_t> m_OptionIndexes;  // per file: its entry in m_Options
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
    if (first.ec != std::errc() || first.ptr == end || *first.ptr != ':')
    {
        return false;
    }
    const auto last = std::from_chars(first.ptr + 1, end, range.last);
    return last.ec == std::errc() && last.ptr == end && range.first >= 1 && range.first <= range.last;
}

// Returns 0 to continue, otherwise the exit code to stop with.
int ParseCommandLine(int argc, char** argv, Config& config)
{
    for (int i = 1; i < argc; ++i)
    {
        const std::string arg = argv[i];
        std::string value;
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
        else if (arg == "--help" || arg == "-h")
        {
            PrintUsage();
            return 100 + EXIT_OK;
        }
        else if (arg == "--list-passes")
        {
            ListPasses();
            return 100 + EXIT_OK;
        }
        else if (TryGetOptionValue(arg, "--assume-filename=", value))
        {
            config.assumeFilename = value;
        }
        else if (TryGetOptionValue(arg, "--lines=", value))
        {
            codeformat::LineRange range;
            if (!ParseLineRange(value, range))
            {
                std::fprintf(stderr, "codeformat: --lines expects A:B\n");
                return 100 + EXIT_ERROR;
            }
            config.m_Ranges.push_back(range);
        }
        else if (TryGetOptionValue(arg, "--passes=", value))
        {
            codeformat::FormatOptions checked;
            if (!SelectPasses(value, checked))
            {
                return 100 + EXIT_ERROR;
            }
            config.m_PassLists.push_back(value);
        }
        else if (TryGetOptionValue(arg, "--config=", value))
        {
            config.configFile = value;
        }
        else if (arg == "--no-config")
        {
            config.useConfigFile = false;
        }
        else if (arg == "--report")
        {
            config.m_IsReportMode = true;
        }
        else if (TryGetOptionValue(arg, "--clang-format-style=", value))
        {
            g_clangFormatStyle = value;
        }
        else if (arg == "--clang-format")
        {
            config.m_ClangFormatExecutable = "clang-format";
        }
        else if (TryGetOptionValue(arg, "--clang-format=", value))
        {
            config.m_ClangFormatExecutable = value;
        }
        else if (TryGetOptionValue(arg, "--jobs=", value))
        {
            config.m_JobCount = static_cast<unsigned>(std::strtoul(value.c_str(), nullptr, 10));
        }
        else if (arg.size() > 1 && arg[0] == '-')
        {
            std::fprintf(stderr, "codeformat: unknown option '%s'\n", arg.c_str());
            return 100 + EXIT_ERROR;
        }
        else
        {
            config.m_Files.push_back(arg);
        }
    }
    return 0;
}

// Formats `text` as the whole pipeline does: optional clang-format, then codeformat. Returns false on a tool failure.
// `out` holds the final text when the result is true; `changed` says whether it differs from `text`.
bool FormatPipeline(
    const Config& config,
    const codeformat::FormatOptions& options,
    const std::string& name,
    const std::string& text,
    codeformat::Workspace& work,
    std::string& out,
    std::string& clangFormatted,
    bool& changedFlags
)
{
    // KeepAuthorBreaks: note the author's layout before anything changes the text, put it back after the last round.
    const bool keepBreaks = options.m_KeepAuthorBreaks && options.ranges.empty();
    codeformat::AuthorBreaks authorBreaks;
    if (keepBreaks)
    {
        codeformat::RecordAuthorBreaks(text, options, authorBreaks);
    }
    codeformat::FormatOptions movedOptions = options;  // its line ranges follow the lines clang-format moves
    const std::string* current = &text;
    if (!config.m_ClangFormatExecutable.empty())
    {
        const std::string& executable = config.m_ClangFormatExecutable;
        const bool isFormatted =
            options.ranges.empty()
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
    const bool needsRounds =
        !config.m_ClangFormatExecutable.empty() && options.ranges.empty() &&
        (options.m_BraceOwnLine || options.m_RequiresBraceOwnLine || options.m_AssignmentRhsOwnLine || options.m_TemplateArgsOwnLine || options.m_ExpandInitializer || options.m_BlankBetweenBlocks || options.m_MoveAnonymousNamespace);
    for (codeformat::u32 round = 1; needsRounds && changedFlags && round < options.m_MaxRounds; ++round)
    {
        std::string next;
        if (!RunClangFormat(config.m_ClangFormatExecutable, name, out, nullptr, clangFormatted))
        {
            return false;
        }
        std::string formatted;
        next = codeformat::Format(clangFormatted, options, work, formatted) ? std::move(formatted) : clangFormatted;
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
    return true;
}

// Persistent mode. One request = header line F <nameLen> <textLen> <firstLine> <lastLine>; (lines 1-based, 0 0 = whole
// file), then `nameLen` bytes of file name, then `textLen` bytes of text. Answer: R <len> <changed>; then `len` bytes of
// formatted text, or E <len>; then a message. The workspace is reused, so a request allocates nothing once warm.
// An optional fifth number <origLen> says that `origLen` more bytes follow the text: the text as the author wrote it,
// before clang-format. With KeepAuthorBreaks on, the answer then has the author's line breaks put back.
// `P` (alone on its line) asks for the settings of the pipeline: R <len> 0; then `MaxRounds <n>` (from .codeformat) and,
// when KeepAuthorBreaks is on, `KeepAuthorBreaks 1`; an editor sends the fifth number only after seeing that line, so a
// server older than P (which answers P with E) never receives a request it would misread.
//
// Document requests keep the text and tokens between calls (an edit re-lexes only the damaged tokens; a range request
// scans only around its lines and answers with edits, not the whole text):
//   O <idLen> <textLen>              id, text   open or replace a document            -> K 0
//   C <idLen> <offset> <remove> <n>  id, insert apply a byte-offset edit              -> K 0   (E if the id is unknown)
//   G <idLen> <first> <last>         id         edits formatting those lines          -> X <len> + per edit
//                                               `<offset> <remove> <textLen>` line and the text bytes
// A header that cannot be read is answered with E and ends the server: the bytes after it cannot be told from headers.
using Documents = std::map<std::string, codeformat::Document>;

bool ReadExact(std::string& into, unsigned long size)
{
    into.resize(size);
    return size == 0 || std::fread(into.data(), 1, size, stdin) == size;
}

void Reply(const char* header, const std::string& payload)
{
    std::printf("%s %zu\n", header, payload.size());
    std::fwrite(payload.data(), 1, payload.size(), stdout);
    std::fflush(stdout);
}

// False when the server cannot go on: the request's bytes did not arrive, or its header cannot be read.
bool HandleDocumentRequest(
    const codeformat::FormatOptions& serverOptions,
    const char* header,
    Documents& documents,
    codeformat::Workspace& work,
    codeformat::EditTable& edits
)
{
    unsigned long idLength = 0;
    unsigned long a = 0;
    unsigned long b = 0;
    unsigned long thirdNumber = 0;
    std::string id;
    std::string body;
    const char requestType = header[0];
    if (requestType == 'O'   ? std::sscanf(header, "O %lu %lu", &idLength, &a) != 2
        : requestType == 'C' ? std::sscanf(header, "C %lu %lu %lu %lu", &idLength, &a, &b, &thirdNumber) != 4
                             : std::sscanf(header, "G %lu %lu %lu", &idLength, &a, &b) != 3)
    {
        Reply("E", "bad request");
        return false;
    }
    if (!ReadExact(id, idLength) || !ReadExact(body, requestType == 'O' ? a : requestType == 'C' ? thirdNumber : 0))
    {
        return false;
    }
    if (requestType == 'O')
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
    if (requestType == 'C')
    {
        it->second.ApplyEdit(static_cast<codeformat::u32>(a), static_cast<codeformat::u32>(b), body);
        Reply("K", "");
        return true;
    }
    codeformat::FormatOptions options = serverOptions;
    options.ranges.clear();
    options.ranges.push_back({ static_cast<codeformat::u32>(a), static_cast<codeformat::u32>(b) });
    it->second.FormatRange(options, work, edits);
    std::string payload;
    for (codeformat::u32 e = 0; e < edits.Count(); ++e)
    {
        payload += std::to_string(edits.offset[e]) + " " + std::to_string(edits.m_RemoveLengths[e]) + " " +
                   std::to_string(edits.m_TextLengths[e]) + "\n";
        payload.append(edits.m_TextPool, edits.m_TextOffsets[e], edits.m_TextLengths[e]);
    }
    Reply("X", payload);
    return true;
}

int RunServer(const codeformat::FormatOptions& serverOptions)
{
    Documents documents;
    codeformat::EditTable scratchEdits;
    codeformat::Workspace work;
    std::string name;
    std::string text;
    std::string original;
    std::string restored;
    std::string out;
    char header[128];
    while (std::fgets(header, sizeof(header), stdin))
    {
        if (header[0] == 'P')
        {
            // The pipeline settings an editor must follow to give the command line's result: one `Name value` per line.
            std::string answer = "MaxRounds " + std::to_string(serverOptions.m_MaxRounds) + "\n";
            if (serverOptions.m_KeepAuthorBreaks)
            {
                answer += "KeepAuthorBreaks 1\n";  // the editor sends the original text only after this line
            }
            std::printf("R %zu 0\n%s", answer.size(), answer.c_str());
            std::fflush(stdout);
            continue;
        }
        if (header[0] == 'O' || header[0] == 'C' || header[0] == 'G')
        {
            if (!HandleDocumentRequest(serverOptions, header, documents, work, scratchEdits))
            {
                return EXIT_ERROR;
            }
            continue;
        }
        unsigned long nameLength = 0;
        unsigned long textLength = 0;
        unsigned long first = 0;
        unsigned long last = 0;
        unsigned long originalLength = 0;
        const int fieldCount = std::sscanf(header, "F %lu %lu %lu %lu %lu", &nameLength, &textLength, &first, &last, &originalLength);
        if (fieldCount != 4 && fieldCount != 5)
        {
            Reply("E", "bad request");
            return EXIT_ERROR;
        }
        name.resize(nameLength);
        text.resize(textLength);
        if ((nameLength > 0 && std::fread(name.data(), 1, nameLength, stdin) != nameLength) ||
            (textLength > 0 && std::fread(text.data(), 1, textLength, stdin) != textLength) ||
            !ReadExact(original, originalLength))
        {
            return EXIT_ERROR;
        }
        codeformat::FormatOptions options = serverOptions;
        options.ranges.clear();
        if (first != 0 || last != 0)
        {
            options.ranges.push_back({ static_cast<codeformat::u32>(first), static_cast<codeformat::u32>(last) });
        }
        bool changed = codeformat::Format(text, options, work, out);
        const std::string* answer = changed ? &out : &text;
        if (options.m_KeepAuthorBreaks && options.ranges.empty() && !original.empty())
        {
            codeformat::AuthorBreaks authorBreaks;
            codeformat::RecordAuthorBreaks(original, options, authorBreaks);
            if (codeformat::RestoreAuthorBreaks(*answer, authorBreaks, restored))
            {
                answer = &restored;
                changed = restored != text;
            }
        }
        const std::string& result = *answer;
        std::printf("R %zu %d\n", result.size(), changed ? 1 : 0);
        std::fwrite(result.data(), 1, result.size(), stdout);
        std::fflush(stdout);
    }
    return EXIT_OK;
}
}  // namespace

// --report: for every enabled pass, on its own (after clang-format when --clang-format is given): in how many files it
// would change something, how many edits that is and on how many distinct lines. Tab separated, one row per pass.
int RunReport(const Config& config)
{
    struct Row
    {
        std::size_t files = 0;
        std::size_t edits = 0;
        std::size_t lines = 0;
    };
    FileOptions fileOptions;
    if (!LoadFileOptions(config, fileOptions))
    {
        return EXIT_ERROR;
    }
    if (config.m_Files.empty())  // no file: list the passes the current folder's settings enable
    {
        fileOptions.m_Options.emplace_back();
        const std::filesystem::path path = ConfigPathFor(config, std::filesystem::current_path());
        if (!LoadOptions(config, path, fileOptions.m_Options.back()))
        {
            return EXIT_ERROR;
        }
    }
    std::vector<Row> rows(codeformat::PassCount());
    codeformat::Workspace work;
    std::string text;
    std::string scratch;
    std::string out;
    std::size_t scannedFileCount = 0;
    int exitCode = EXIT_OK;
    for (std::size_t file = 0; file < config.m_Files.size(); ++file)
    {
        const std::string& path = config.m_Files[file];
        codeformat::FormatOptions options = fileOptions.m_Options[fileOptions.m_OptionIndexes[file]];
        if (!ReadFileContents(path, text))
        {
            std::fprintf(stderr, "codeformat: cannot read %s\n", path.c_str());
            exitCode = EXIT_ERROR;
            continue;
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
                std::fprintf(stderr, "codeformat: clang-format failed on %s\n", path.c_str());
                exitCode = EXIT_ERROR;
                continue;
            }
            current = &scratch;
        }
        ++scannedFileCount;
        for (std::size_t i = 0; i < codeformat::PassCount(); ++i)
        {
            if (!(options.*(codeformat::PassAt(i).m_EnabledFlag)))
            {
                continue;
            }
            codeformat::FormatOptions only = options;
            for (std::size_t k = 0; k < codeformat::PassCount(); ++k)
            {
                only.*(codeformat::PassAt(k).m_EnabledFlag) = k == i;
            }
            codeformat::Format(*current, only, work, out);
            if (work.m_Edits.Count() > 0)
            {
                const std::set<codeformat::u32> lines(work.m_Edits.line.begin(), work.m_Edits.line.end());
                rows[i].files += 1;
                rows[i].edits += work.m_Edits.Count();
                rows[i].lines += lines.size();
            }
        }
    }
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
            std::printf
            (
                "%s\t%zu\t%zu\t%zu\n",
                codeformat::PassAt(i).m_Name,
                rows[i].files,
                rows[i].edits,
                rows[i].lines
            );
        }
    }
    std::printf("scanned\t%zu\t\t\n", scannedFileCount);
    return exitCode;
}

int main(int argc, char** argv)
{
#ifdef _WIN32
    _setmode(_fileno(stdout), _O_BINARY);
    _setmode(_fileno(stdin), _O_BINARY);
#endif
    Config config;
    if (const int code = ParseCommandLine(argc, argv, config))
    {
        return code - 100;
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
        if (!ReadStream(stdin, text) ||
            !FormatPipeline(config, options, config.assumeFilename, text, work, out, scratch, changed))
        {
            std::fprintf(stderr, "codeformat: failed to read stdin or run clang-format\n");
            return EXIT_ERROR;
        }
        if (config.m_IsCheckOnly)
        {
            return changed ? EXIT_CHANGES : EXIT_OK;
        }
        std::fwrite(out.data(), 1, out.size(), stdout);
        return EXIT_OK;
    }

    if (config.m_Files.empty())
    {
        PrintUsage();
        return EXIT_ERROR;
    }
    if (!config.m_WritesInPlace && !config.m_IsCheckOnly && config.m_Files.size() > 1)
    {
        std::fprintf(stderr, "codeformat: several files need -i or --check\n");
        return EXIT_ERROR;
    }

    FileOptions fileOptions;
    if (!LoadFileOptions(config, fileOptions))
    {
        return EXIT_ERROR;
    }

    const std::size_t fileCount = config.m_Files.size();
    std::vector<unsigned char> changed(fileCount, 0);
    std::vector<unsigned char> failed(fileCount, 0);
    std::atomic<bool> anyFailure{ false };
    const unsigned workers = toolscommon::ResolveWorkerCount(config.m_JobCount, fileCount);
    std::vector<codeformat::Workspace> workspaces(workers);
    std::vector<std::string> outputs(fileCount);

    toolscommon::ParallelFor
    (
        fileCount,
        workers,
        [&](std::size_t index, unsigned worker)
        {
            std::string text;
            std::string scratch;
            bool didChange = false;
            if (!ReadFileContents(config.m_Files[index], text) || !FormatPipeline
                                                                  (
                                                                      config,
                                                                      fileOptions.m_Options[fileOptions.m_OptionIndexes[index]],
                                                                      config.m_Files[index],
                                                                      text,
                                                                      workspaces[worker],
                                                                      outputs[index],
                                                                      scratch,
                                                                      didChange
                                                                  ))
            {
                failed[index] = 1;
                anyFailure = true;
                return;
            }
            changed[index] = didChange ? 1 : 0;
            if (didChange && config.m_WritesInPlace && !config.m_IsCheckOnly)
            {
                if (!WriteFileContents(config.m_Files[index], outputs[index]))
                {
                    failed[index] = 1;
                    anyFailure = true;
                }
                outputs[index].clear();
            }
        }
    );

    int exitCode = EXIT_OK;
    for (std::size_t i = 0; i < fileCount; ++i)
    {
        if (failed[i])
        {
            std::fprintf(stderr, "codeformat: cannot process '%s'\n", config.m_Files[i].c_str());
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
