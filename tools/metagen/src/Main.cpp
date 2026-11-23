// tools/metagen/src/Main.cpp
// metagen command line. Every option and usage: ../README.md.
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <string>

#include "Metagen.h"

namespace
{
constexpr int EXIT_USAGE = 2;

const char* const USAGE =
    "usage: metagen --out-dir <dir> [options] <inputs...> [@response-file]\n"
    "  inputs                 C++ headers with META_* tags and .meta table files\n"
    "  --out-dir <dir>        where <stem>.meta.cpp, <target>.registry.meta.cpp and the cache go\n"
    "  --target <name>        CMake target name; generated function MetaRegister_<name> (default: metagen)\n"
    "  --variant table|template  runtime variant (default: table; see RUNTIME_VARIANTS.md)\n"
    "  --include-root <dir>   include inputs under <dir> by their relative path (default: absolute paths)\n"
    "  --depfile <file>       write a Makefile-style depfile for <stamp>\n"
    "  --stamp <file>         touch <file> after every successful run\n"
    "  --jobs <n>             worker threads (default: hardware threads)\n"
    "  --no-cache             ignore and do not write the cache manifest\n"
    "  --check                write nothing; exit 1 when an output is stale\n"
    "  --hlsl-header <file>   also write every .Hlsl struct as one HLSL include (the shaders include it, nothing is hand-copied)\n"
    "  --components           also write entity store rows for ENTITIES_COMPONENT() / ENTITIES_TAG() structs, category files, components.natvis\n"
    "  --systems <file>       a file with //[[meta::system]] tags (repeatable): writes <stem>.systems.inl and\n"
    "                         MetaRegisterSystems_<target>(entities::Schedule&) in the registry file\n"
    "  --list-outputs         print \"<input><TAB><output file>\" for every output a run would write, then exit (nothing is read or written)\n"
    "  --expect-output <input> <file>  (repeatable) the name the build system declared for an output; a different name is an error\n"
    "  --time                 print timing and counts\n"
    "  --lint-components      check entity store component creation instead of generating (engine/entities/README.md):\n"
    "                         --marked <header> (repeatable), --creation-call <name> (repeatable),\n"
    "                         [--stamp <file>] <files...>; exit 1 with file:line findings\n"
    "  -v, --verbose          print every written file\n"
    "  --version\n";

bool ReadResponseFile(const char* path, std::vector<std::string>& args)
{
    std::FILE* file = std::fopen(path, "rb");
    if (!file)
    {
        return false;
    }
    std::string text;
    char buffer[4096];
    size_t got = 0;
    while ((got = std::fread(buffer, 1, sizeof(buffer), file)) > 0)
    {
        text.append(buffer, got);
    }
    std::fclose(file);
    // One argument per line or separated by spaces; "quoted" arguments may contain spaces.
    std::string current;
    bool quoted = false;
    bool any = false;
    for (char c : text)
    {
        if (c == '"')
        {
            quoted = !quoted;
            any = true;
        }
        else if (!quoted && (c == ' ' || c == '\n' || c == '\r' || c == '\t'))
        {
            if (any)
            {
                args.push_back(current);
            }
            current.clear();
            any = false;
        }
        else
        {
            current.push_back(c);
            any = true;
        }
    }
    if (any)
    {
        args.push_back(current);
    }
    return true;
}

// metagen --lint-components --marked <header>... [--creation-call <name>...] [--stamp <file>] <files...>
int RunLint(const std::vector<std::string>& args)
{
    metagen::ComponentLintOptions options;
    for (size_t i = 0; i < args.size(); ++i)
    {
        const std::string& a = args[i];
        if (a == "--lint-components")
        {
            continue;
        }
        if (a == "--marked" || a == "--creation-call" || a == "--stamp")
        {
            if (i + 1 >= args.size())
            {
                std::fprintf(stderr, "metagen: error: %s needs a value\n", a.c_str());
                return EXIT_USAGE;
            }
            const std::string& value = args[++i];
            if (a == "--marked")
            {
                options.m_MarkedHeaders.push_back(value);
            }
            else if (a == "--creation-call")
            {
                options.m_CreationCalls.push_back(value);
            }
            else
            {
                options.m_Stamp = value;
            }
            continue;
        }
        if (!a.empty() && a[0] == '-')
        {
            std::fprintf(stderr, "metagen: error: unknown option %s for --lint-components\n%s", a.c_str(), USAGE);
            return EXIT_USAGE;
        }
        options.m_Files.push_back(a);
    }
    return metagen::RunComponentLint(options);
}
} // namespace

int main(int argc, char** argv)
{
    std::vector<std::string> args;
    for (int i = 1; i < argc; ++i)
    {
        if (argv[i][0] == '@')
        {
            if (!ReadResponseFile(argv[i] + 1, args))
            {
                std::fprintf(stderr, "metagen: error: cannot read response file %s\n", argv[i] + 1);
                return EXIT_USAGE;
            }
        }
        else
        {
            args.emplace_back(argv[i]);
        }
    }

    if (std::find(args.begin(), args.end(), "--lint-components") != args.end())
    {
        return RunLint(args);
    }
    metagen::RunOptions options;
    bool printTime = false;
    bool isListOutputs = false;
    for (size_t i = 0; i < args.size(); ++i)
    {
        const std::string& a = args[i];
        auto value = [&](const char* name) -> const std::string*
        {
            if (i + 1 >= args.size())
            {
                std::fprintf(stderr, "metagen: error: %s needs a value\n", name);
                return nullptr;
            }
            return &args[++i];
        };
        if (a == "--out-dir" || a == "--target" || a == "--include-root" || a == "--depfile" || a == "--stamp" ||
            a == "--variant" || a == "--jobs" || a == "--systems" || a == "--hlsl-header")
        {
            const std::string* v = value(a.c_str());
            if (!v)
            {
                return EXIT_USAGE;
            }
            if (a == "--out-dir")
            {
                options.m_OutputDirectory = *v;
            }
            else if (a == "--target")
            {
                options.m_Target = *v;
            }
            else if (a == "--include-root")
            {
                options.m_IncludeRoot = *v;
            }
            else if (a == "--depfile")
            {
                options.m_Depfile = *v;
            }
            else if (a == "--stamp")
            {
                options.m_Stamp = *v;
            }
            else if (a == "--jobs")
            {
                options.m_JobCount = static_cast<unsigned>(std::strtoul(v->c_str(), nullptr, 10));
            }
            else if (a == "--systems")
            {
                options.m_SystemInputs.push_back(*v);
            }
            else if (a == "--hlsl-header")
            {
                options.m_HlslHeader = *v;
            }
            else if (*v == "table")
            {
                options.m_Variant = metagen::RuntimeVariant::TABLE;
            }
            else if (*v == "template")
            {
                options.m_Variant = metagen::RuntimeVariant::TEMPLATE;
            }
            else
            {
                std::fprintf(stderr, "metagen: error: --variant must be table or template, not '%s'\n", v->c_str());
                return EXIT_USAGE;
            }
        }
        else if (a == "--expect-output")
        {
            if (i + 2 >= args.size())
            {
                std::fprintf(stderr, "metagen: error: --expect-output needs an input and a file\n");
                return EXIT_USAGE;
            }
            options.m_ExpectedOutputs.emplace_back(args[i + 1], args[i + 2]);
            i += 2;
        }
        else if (a == "--list-outputs")
        {
            isListOutputs = true;
        }
        else if (a == "--no-cache")
        {
            options.m_UseCache = false;
        }
        else if (a == "--check")
        {
            options.m_IsCheckOnly = true;
        }
        else if (a == "--components")
        {
            options.m_EmitComponents = true;
        }
        else if (a == "--time")
        {
            printTime = true;
        }
        else if (a == "-v" || a == "--verbose")
        {
            options.m_IsVerbose = true;
        }
        else if (a == "--version")
        {
            std::printf("%.*s\n", static_cast<int>(metagen::TOOL_VERSION.size()), metagen::TOOL_VERSION.data());
            return 0;
        }
        else if (a == "-h" || a == "--help")
        {
            std::fputs(USAGE, stdout);
            return 0;
        }
        else if (!a.empty() && a[0] == '-')
        {
            std::fprintf(stderr, "metagen: error: unknown option %s\n%s", a.c_str(), USAGE);
            return EXIT_USAGE;
        }
        else
        {
            options.m_Inputs.push_back(a);
        }
    }
    if (options.m_OutputDirectory.empty())
    {
        std::fputs(USAGE, stderr);
        return EXIT_USAGE;
    }

    if (isListOutputs)
    {
        return metagen::ListOutputs(options, stdout);
    }
    metagen::RunStats stats;
    const int code = metagen::Run(options, stats);
    if (printTime)
    {
        std::printf
        (
            "metagen: %u files, %u cache hits, %u parsed, %u written, %u errors, %.3f ms\n",
            stats.m_FileCount,
            stats.m_CacheHits,
            stats.m_ParsedCount,
            stats.m_WrittenCount,
            stats.m_Errors,
            stats.m_Seconds * 1000.0
        );
    }
    return code;
}
