// main.cpp - codeformat command line. See README.md for every usage.
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <set>
#include <map>
#include <string>
#include <vector>

#include "annotate.hpp"
#include "codeformat.hpp"
#include "pool.hpp"

#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#define CODEFORMAT_POPEN _popen
#define CODEFORMAT_PCLOSE _pclose
#else
#define CODEFORMAT_POPEN popen
#define CODEFORMAT_PCLOSE pclose
#endif

namespace
{
constexpr int EXIT_OK = 0;
constexpr int EXIT_CHANGES = 1; // --check found a file that needs formatting
constexpr int EXIT_ERROR = 2;
constexpr std::size_t READ_CHUNK = 1 << 16;

struct Config
{
    codeformat::Options options;
    std::vector<std::string> files;
    std::string assumeFilename = "stdin.cpp";
    std::string clangFormat; // empty: do not run clang-format first
    bool inPlace = false;
    bool check = false;
    bool useStdin = false;
    bool server = false;
    bool report = false;  // --report: per pass, how many edits and lines it would change
    bool useConfigFile = true;
    std::string configFile;  // --config=FILE; empty: the nearest .codeformat above the current folder
    unsigned jobs = 0;
};

bool ReadStream(std::FILE* file, std::string& out)
{
    out.clear();
    char buffer[READ_CHUNK];
    std::size_t got = 0;
    while ((got = std::fread(buffer, 1, sizeof(buffer), file)) > 0)
    {
        out.append(buffer, got);
    }
    return !std::ferror(file);
}

bool ReadFile(const std::string& path, std::string& out)
{
    std::FILE* file = std::fopen(path.c_str(), "rb");
    if (!file)
    {
        return false;
    }
    const bool ok = ReadStream(file, out);
    std::fclose(file);
    return ok;
}

bool WriteFile(const std::string& path, const std::string& data)
{
    std::FILE* file = std::fopen(path.c_str(), "wb");
    if (!file)
    {
        return false;
    }
    const bool ok = std::fwrite(data.data(), 1, data.size(), file) == data.size();
    return std::fclose(file) == 0 && ok;
}

std::string g_clangFormatStyle;  // --clang-format-style=FILE: use this .clang-format instead of searching from the file

// Runs `clang-format --assume-filename=<name> < input` and captures stdout. Uses a temp file for the input.
bool RunClangFormat(const std::string& exe, const std::string& name, const std::string& input, std::string& output)
{
    static std::atomic<unsigned> counter{ 0 };
    const char* tempDir = std::getenv("TEMP");
    std::string temp = std::string(tempDir ? tempDir : ".") + "/codeformat_" + std::to_string(counter.fetch_add(1)) +
                       "_" + std::to_string(reinterpret_cast<std::uintptr_t>(&counter) & 0xFFFF) + ".tmp";
    if (!WriteFile(temp, input))
    {
        return false;
    }
    const std::string style = g_clangFormatStyle.empty() ? std::string() : " --style=file:\"" + g_clangFormatStyle + "\"";
    const std::string command =
        "\"\"" + exe + "\"" + style + " --assume-filename=\"" + name + "\" < \"" + temp + "\"\"";
    std::FILE* pipe = CODEFORMAT_POPEN(command.c_str(), "rb");
    bool ok = pipe != nullptr;
    if (pipe)
    {
        ok = ReadStream(pipe, output);
        ok = (CODEFORMAT_PCLOSE(pipe) == 0) && ok;
    }
    std::remove(temp.c_str());
    return ok;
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
              "  --config=F, --no-config  .codeformat file (default: the nearest above the current folder)\n"
              "  --report              per pass: files, edits and lines it would change (no output files)\n"
              "  --server              persistent mode for editors, framed requests on stdin (see RunServer)\n"
              "  --jobs=N              worker threads for several files (default: hardware threads)\n"
              "  --list-passes, --help");
}

void ListPasses()
{
    for (std::size_t i = 0; i < codeformat::PassCount(); ++i)
    {
        std::printf("%-16s %s\n", codeformat::PassAt(i).name, codeformat::PassAt(i).summary);
    }
}

bool StartsWith(const std::string& s, const char* prefix, std::string& value)
{
    const std::size_t n = std::strlen(prefix);
    if (s.compare(0, n, prefix) != 0)
    {
        return false;
    }
    value = s.substr(n);
    return true;
}

bool SelectPasses(const std::string& list, codeformat::Options& options)
{
    for (std::size_t i = 0; i < codeformat::PassCount(); ++i)
    {
        options.*(codeformat::PassAt(i).enabled) = false;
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
            if (name == codeformat::PassAt(i).name)
            {
                options.*(codeformat::PassAt(i).enabled) = true;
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

// .codeformat: `key = value` lines, `#` comments. Keys: passes (comma list, replaces the default set), expand_min_fields,
// matrix_size. Command-line options are read after it, so they win.
bool LoadConfigFile(const std::filesystem::path& path, codeformat::Options& options)
{
    std::ifstream in(path);
    if (!in)
    {
        return false;
    }
    std::string line;
    while (std::getline(in, line))
    {
        const std::size_t hash = line.find('#');
        line = line.substr(0, hash);
        const std::size_t eq = line.find('=');
        if (eq == std::string::npos)
        {
            continue;
        }
        auto trim = [](std::string v)
        {
            const char* blanks = " \t\r";
            v.erase(0, v.find_first_not_of(blanks));
            v.erase(v.find_last_not_of(blanks) + 1);
            return v;
        };
        const std::string key = trim(line.substr(0, eq));
        const std::string value = trim(line.substr(eq + 1));
        if (key == "passes")
        {
            SelectPasses(value, options);
        }
        else if (key == "expand_min_fields")
        {
            options.expandMinFields = static_cast<codeformat::u32>(std::strtoul(value.c_str(), nullptr, 10));
        }
        else if (key == "matrix_size")
        {
            options.matrixSize = static_cast<codeformat::u32>(std::strtoul(value.c_str(), nullptr, 10));
        }
        else
        {
            std::fprintf(stderr, "codeformat: %s: unknown key '%s'\n", path.string().c_str(), key.c_str());
        }
    }
    return true;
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

// Returns 0 to continue, otherwise the exit code to stop with.
int ParseArgs(int argc, char** argv, Config& config)
{
    for (int i = 1; i < argc; ++i)  // first the config file, so that the other options override it
    {
        const std::string arg = argv[i];
        std::string value;
        if (StartsWith(arg, "--config=", value))
        {
            config.configFile = value;
        }
        else if (arg == "--no-config")
        {
            config.useConfigFile = false;
        }
    }
    if (config.useConfigFile)
    {
        const std::filesystem::path path =
            config.configFile.empty() ? FindConfigFile(std::filesystem::current_path()) : std::filesystem::path(config.configFile);
        if (!path.empty() && !LoadConfigFile(path, config.options) && !config.configFile.empty())
        {
            std::fprintf(stderr, "codeformat: cannot read %s\n", path.string().c_str());
            return 100 + EXIT_ERROR;
        }
    }
    for (int i = 1; i < argc; ++i)
    {
        const std::string arg = argv[i];
        std::string value;
        if (arg == "-i")
        {
            config.inPlace = true;
        }
        else if (arg == "--check")
        {
            config.check = true;
        }
        else if (arg == "--server")
        {
            config.server = true;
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
        else if (StartsWith(arg, "--assume-filename=", value))
        {
            config.assumeFilename = value;
        }
        else if (StartsWith(arg, "--lines=", value))
        {
            const std::size_t colon = value.find(':');
            if (colon == std::string::npos)
            {
                std::fprintf(stderr, "codeformat: --lines expects A:B\n");
                return 100 + EXIT_ERROR;
            }
            codeformat::LineRange range;
            range.first = static_cast<codeformat::u32>(std::strtoul(value.c_str(), nullptr, 10));
            range.last = static_cast<codeformat::u32>(std::strtoul(value.c_str() + colon + 1, nullptr, 10));
            config.options.ranges.push_back(range);
        }
        else if (StartsWith(arg, "--passes=", value))
        {
            if (!SelectPasses(value, config.options))
            {
                return 100 + EXIT_ERROR;
            }
        }
        else if (StartsWith(arg, "--config=", value) || arg == "--no-config")
        {
            // handled above
        }
        else if (arg == "--report")
        {
            config.report = true;
        }
        else if (StartsWith(arg, "--clang-format-style=", value))
        {
            g_clangFormatStyle = value;
        }
        else if (arg == "--clang-format")
        {
            config.clangFormat = "clang-format";
        }
        else if (StartsWith(arg, "--clang-format=", value))
        {
            config.clangFormat = value;
        }
        else if (StartsWith(arg, "--jobs=", value))
        {
            config.jobs = static_cast<unsigned>(std::strtoul(value.c_str(), nullptr, 10));
        }
        else if (arg.size() > 1 && arg[0] == '-')
        {
            std::fprintf(stderr, "codeformat: unknown option '%s'\n", arg.c_str());
            return 100 + EXIT_ERROR;
        }
        else
        {
            config.files.push_back(arg);
        }
    }
    return 0;
}

constexpr int MAX_PIPELINE_ROUNDS = 4;  // clang-format + codeformat pairs; the layout passes settle in two

// Formats `text` as the whole pipeline does: optional clang-format, then codeformat. Returns false on a tool failure.
// `out` holds the final text when the result is true; `changed` says whether it differs from `text`.
bool FormatPipeline(
    const Config& config,
    const std::string& name,
    const std::string& text,
    codeformat::Workspace& work,
    std::string& out,
    std::string& scratch,
    bool& changed
)
{
    const std::string* current = &text;
    if (!config.clangFormat.empty())
    {
        if (!RunClangFormat(config.clangFormat, name, text, scratch))
        {
            return false;
        }
        current = &scratch;
    }
    std::string codeformatOut;
    const bool codeformatChanged = codeformat::Format(*current, config.options, work, codeformatOut);
    out = codeformatChanged ? std::move(codeformatOut) : *current;
    changed = out != text;
    // The standard's layout passes can produce text that clang-format would lay out differently again (it joins `= {`
    // and `Call(x, {` back up), so run the pair again until nothing changes. Cheap: files that are already stable stop
    // after the first round, and nothing loops unless one of those passes is on.
    const codeformat::Options& o = config.options;
    const bool needsRounds = !config.clangFormat.empty() && config.options.ranges.empty() &&
                             (o.braceOwnLine || o.expandInitializer || o.blankBetweenBlocks);
    for (int round = 1; needsRounds && changed && round < MAX_PIPELINE_ROUNDS; ++round)
    {
        std::string next;
        if (!RunClangFormat(config.clangFormat, name, out, scratch))
        {
            return false;
        }
        std::string formatted;
        next = codeformat::Format(scratch, config.options, work, formatted) ? std::move(formatted) : scratch;
        if (next == out)
        {
            break;
        }
        out = std::move(next);
    }
    return true;
}

// Persistent mode. One request = header line F <nameLen> <textLen> <firstLine> <lastLine>; (lines 1-based, 0 0 = whole
// file), then `nameLen` bytes of file name, then `textLen` bytes of text. Answer: R <len> <changed>; then `len` bytes of
// formatted text, or E <len>; then a message. The workspace is reused, so a request allocates nothing once warm.
//
// Document requests keep the text and tokens between calls (an edit re-lexes only the damaged tokens; a range request
// scans only around its lines and answers with edits, not the whole text):
//   O <idLen> <textLen>              id, text   open or replace a document            -> K 0
//   C <idLen> <offset> <remove> <n>  id, insert apply a byte-offset edit              -> K 0   (E if the id is unknown)
//   G <idLen> <first> <last>         id         edits formatting those lines          -> X <len> + per edit
//                                               `<offset> <remove> <textLen>` line and the text bytes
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

bool HandleDocumentRequest(
    const Config& config,
    const char* header,
    Documents& documents,
    codeformat::Workspace& work,
    codeformat::EditArray& edits
)
{
    unsigned long idLen = 0;
    unsigned long a = 0;
    unsigned long b = 0;
    unsigned long c = 0;
    std::string id;
    std::string body;
    const char kind = header[0];
    if (kind == 'O'   ? std::sscanf(header, "O %lu %lu", &idLen, &a) != 2
        : kind == 'C' ? std::sscanf(header, "C %lu %lu %lu %lu", &idLen, &a, &b, &c) != 4
                      : std::sscanf(header, "G %lu %lu %lu", &idLen, &a, &b) != 3)
    {
        Reply("E", "bad request");
        return true;
    }
    if (!ReadExact(id, idLen) || !ReadExact(body, kind == 'O' ? a : kind == 'C' ? c : 0))
    {
        return false;
    }
    if (kind == 'O')
    {
        documents[id].Set(std::move(body));
        Reply("K", "");
        return true;
    }
    const auto it = documents.find(id);
    if (it == documents.end())
    {
        Reply("E", "unknown document");
        return true;
    }
    if (kind == 'C')
    {
        it->second.Apply(static_cast<codeformat::u32>(a), static_cast<codeformat::u32>(b), body);
        Reply("K", "");
        return true;
    }
    codeformat::Options options = config.options;
    options.ranges.clear();
    options.ranges.push_back({ static_cast<codeformat::u32>(a), static_cast<codeformat::u32>(b) });
    it->second.FormatRange(options, work, edits);
    std::string payload;
    for (codeformat::u32 e = 0; e < edits.Count(); ++e)
    {
        payload += std::to_string(edits.offset[e]) + " " + std::to_string(edits.remove[e]) + " " +
                   std::to_string(edits.textLength[e]) + "\n";
        payload.append(edits.textPool, edits.textBegin[e], edits.textLength[e]);
    }
    Reply("X", payload);
    return true;
}

int RunServer(const Config& config)
{
    Documents documents;
    codeformat::EditArray scratchEdits;
    codeformat::Workspace work;
    std::string name;
    std::string text;
    std::string out;
    char header[128];
    while (std::fgets(header, sizeof(header), stdin))
    {
        if (header[0] == 'O' || header[0] == 'C' || header[0] == 'G')
        {
            if (!HandleDocumentRequest(config, header, documents, work, scratchEdits))
            {
                return EXIT_ERROR;
            }
            continue;
        }
        unsigned long nameLen = 0;
        unsigned long textLen = 0;
        unsigned long first = 0;
        unsigned long last = 0;
        if (std::sscanf(header, "F %lu %lu %lu %lu", &nameLen, &textLen, &first, &last) != 4)
        {
            std::fputs("E 11\nbad request", stdout);
            std::fflush(stdout);
            continue;
        }
        name.resize(nameLen);
        text.resize(textLen);
        if ((nameLen > 0 && std::fread(name.data(), 1, nameLen, stdin) != nameLen) ||
            (textLen > 0 && std::fread(text.data(), 1, textLen, stdin) != textLen))
        {
            return EXIT_ERROR;
        }
        codeformat::Options options = config.options;
        options.ranges.clear();
        if (first != 0 || last != 0)
        {
            options.ranges.push_back({ static_cast<codeformat::u32>(first), static_cast<codeformat::u32>(last) });
        }
        const bool changed = codeformat::Format(text, options, work, out);
        const std::string& result = changed ? out : text;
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
    std::vector<Row> rows(codeformat::PassCount());
    codeformat::Workspace work;
    std::string text;
    std::string scratch;
    std::string out;
    std::size_t scanned = 0;
    for (const std::string& path : config.files)
    {
        if (!ReadFile(path, text))
        {
            std::fprintf(stderr, "codeformat: cannot read %s\n", path.c_str());
            continue;
        }
        const std::string* current = &text;
        if (!config.clangFormat.empty())
        {
            if (!RunClangFormat(config.clangFormat, path, text, scratch))
            {
                std::fprintf(stderr, "codeformat: clang-format failed on %s\n", path.c_str());
                continue;
            }
            current = &scratch;
        }
        ++scanned;
        for (std::size_t i = 0; i < codeformat::PassCount(); ++i)
        {
            if (!(config.options.*(codeformat::PassAt(i).enabled)))
            {
                continue;
            }
            codeformat::Options only = config.options;
            for (std::size_t k = 0; k < codeformat::PassCount(); ++k)
            {
                only.*(codeformat::PassAt(k).enabled) = k == i;
            }
            codeformat::Format(*current, only, work, out);
            if (work.edits.Count() > 0)
            {
                const std::set<codeformat::u32> lines(work.edits.line.begin(), work.edits.line.end());
                rows[i].files += 1;
                rows[i].edits += work.edits.Count();
                rows[i].lines += lines.size();
            }
        }
    }
    std::printf("pass\tfiles\tedits\tlines\n");
    for (std::size_t i = 0; i < rows.size(); ++i)
    {
        if (config.options.*(codeformat::PassAt(i).enabled))
        {
            std::printf("%s\t%zu\t%zu\t%zu\n", codeformat::PassAt(i).name, rows[i].files, rows[i].edits, rows[i].lines);
        }
    }
    std::printf("scanned\t%zu\t\t\n", scanned);
    return EXIT_OK;
}

int main(int argc, char** argv)
{
#ifdef _WIN32
    _setmode(_fileno(stdout), _O_BINARY);
    _setmode(_fileno(stdin), _O_BINARY);
#endif
    if (argc > 1 && std::string(argv[1]) == "annotate")
    {
        return codeformat::RunAnnotate(argc - 2, argv + 2);
    }
    Config config;
    if (const int code = ParseArgs(argc, argv, config))
    {
        return code - 100;
    }

    if (config.server)
    {
        return RunServer(config);
    }
    if (config.report)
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
        if (!ReadStream(stdin, text) ||
            !FormatPipeline(config, config.assumeFilename, text, work, out, scratch, changed))
        {
            std::fprintf(stderr, "codeformat: failed to read stdin or run clang-format\n");
            return EXIT_ERROR;
        }
        if (config.check)
        {
            return changed ? EXIT_CHANGES : EXIT_OK;
        }
        std::fwrite(out.data(), 1, out.size(), stdout);
        return EXIT_OK;
    }

    if (config.files.empty())
    {
        PrintUsage();
        return EXIT_ERROR;
    }
    if (!config.inPlace && !config.check && config.files.size() > 1)
    {
        std::fprintf(stderr, "codeformat: several files need -i or --check\n");
        return EXIT_ERROR;
    }

    const std::size_t fileCount = config.files.size();
    std::vector<unsigned char> changed(fileCount, 0);
    std::vector<unsigned char> failed(fileCount, 0);
    std::atomic<bool> anyFailure{ false };
    const unsigned workers = codeformat::ResolveWorkerCount(config.jobs, fileCount);
    std::vector<codeformat::Workspace> workspaces(workers);
    std::vector<std::string> outputs(fileCount);

    codeformat::ParallelFor
    (
        fileCount,
        workers,
        [&](std::size_t index, unsigned worker)
        {
            std::string text;
            std::string scratch;
            bool didChange = false;
            if (!ReadFile(config.files[index], text) || !FormatPipeline
                                                        (
                                                            config,
                                                            config.files[index],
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
            if (didChange && config.inPlace && !config.check)
            {
                if (!WriteFile(config.files[index], outputs[index]))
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
            std::fprintf(stderr, "codeformat: cannot process '%s'\n", config.files[i].c_str());
            exitCode = EXIT_ERROR;
        }
        else if (config.check && changed[i])
        {
            std::printf("%s\n", config.files[i].c_str());
            exitCode = exitCode == EXIT_ERROR ? exitCode : EXIT_CHANGES;
        }
        else if (!config.inPlace && !config.check)
        {
            const std::string& data = outputs[i];
            std::fwrite(data.data(), 1, data.size(), stdout);
        }
    }
    return exitCode;
}
