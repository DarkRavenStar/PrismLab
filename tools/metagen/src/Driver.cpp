// tools/metagen/src/Driver.cpp
// One metagen run over a file list: cache check, parallel parse + emit, write-if-changed, registry, depfile, stamp.
//
// Warm path per input (no work for the file at all): stat the input; when size and modification time equal the
// cache manifest's and the output exists, it is a hit. Otherwise the file is read and hashed (content + tool version
// + options); an equal hash (a touched but unchanged file) is still a hit. Only real changes are parsed and emitted,
// and an output is written only when its bytes differ, so the build system recompiles nothing spuriously.
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <map>
#include <mutex>
#include <set>
#include <thread>

#include "AccessCheck.h"
#include "FileIo.h"
#include "Metagen.h"
#include "ParallelFor.h"
#include "ProfileZone.h"

namespace metagen
{
namespace fs = std::filesystem;

namespace
{
constexpr std::string_view CACHE_MAGIC = "metagen-cache 4";  // 4: entries carry the access facts of their systems (access checks)
constexpr size_t PARALLEL_MIN_FILES = 4; // below this, thread start-up costs more than it saves

uint64_t Mix(uint64_t hash)
{
    hash ^= hash >> 33;
    hash *= 0xff51afd7ed558ccdull;
    hash ^= hash >> 33;
    hash *= 0xc4ceb9fe1a85ec53ull;
    hash ^= hash >> 33;
    return hash;
}

using toolscommon::ReadFileContents;
using toolscommon::WriteFileContents;
using toolscommon::WriteIfChanged;

std::string NormalizePath(const fs::path& p)
{
    std::string s = p.lexically_normal().generic_string();
    return s;
}

// A tagged type of a header: its qualified name and where it is declared. Kept in the cache so the duplicate check sees the
// types of files that were not parsed in this run.
struct CachedType
{
    std::string m_QualifiedName;
    uint32_t m_Line = 0;
    bool m_IsComponent = false;  // an entity store component (IsComponent): listed in <target>.components.natvis
    std::string m_HlslSource;    // the generated HLSL text of an .Hlsl struct (the HlslSource attribute); empty for other types
};

// In the cache manifest a component's qualified name is written after this mark (no C++ name starts with it).
constexpr char CACHE_COMPONENT_MARK = '@';

// The HLSL text of a type goes on the line after it, `\t\t<text>`, with its newlines written as this character (the text
// has none of it).
constexpr char CACHE_NEWLINE_MARK = '\x1f';
constexpr std::string_view CACHE_HLSL_PREFIX = "\t\t";

// The access facts of a SYSTEMS input (AccessCheck.h) follow its entry line, one line each, fields separated by tabs:
//   \t@system <line> <namespace> <name>        \t@designator <key> <value>        \t@entry <list> <type> <member>
// A field never holds a tab or a newline in practice (they are identifiers and designator values as written); one that does is
// written with these two stand-ins so the line stays one line.
constexpr std::string_view CACHE_SYSTEM_PREFIX = "\t@system\t";
constexpr std::string_view CACHE_DESIGNATOR_PREFIX = "\t@designator\t";
constexpr std::string_view CACHE_ENTRY_PREFIX = "\t@entry\t";
constexpr char CACHE_TAB_MARK = '\x1e';

std::string EscapeCacheField(std::string text)
{
    std::replace(text.begin(), text.end(), '\t', CACHE_TAB_MARK);
    std::replace(text.begin(), text.end(), '\n', CACHE_NEWLINE_MARK);
    return text;
}

std::string UnescapeCacheField(std::string text)
{
    std::replace(text.begin(), text.end(), CACHE_TAB_MARK, '\t');
    std::replace(text.begin(), text.end(), CACHE_NEWLINE_MARK, '\n');
    return text;
}

// Splits the text after a prefix into exactly `count` tab-separated fields; false when there are fewer.
bool SplitCacheFields(std::string_view text, size_t count, std::vector<std::string>& fields)
{
    fields.clear();
    for (size_t i = 0; i + 1 < count; ++i)
    {
        const size_t tab = text.find('\t');
        if (tab == std::string_view::npos)
        {
            return false;
        }
        fields.push_back(UnescapeCacheField(std::string(text.substr(0, tab))));
        text.remove_prefix(tab + 1);
    }
    fields.push_back(UnescapeCacheField(std::string(text)));
    return true;
}

std::string HlslSourceOf(const TypeDeclaration& type)
{
    for (const Attribute& attribute : type.m_Attributes)
    {
        if (attribute.m_Key == "HlslSource")
        {
            return attribute.m_Value;
        }
    }
    return {};
}

struct CacheEntry
{
    uint64_t m_Hash = 0;
    uint64_t m_Size = 0;
    int64_t m_LastWriteTime = 0;
    std::vector<CachedType> m_Types;
    std::vector<SystemFacts> m_SystemFacts;  // SYSTEMS inputs: what the access checks need, so an unchanged file is not parsed again
};

struct Job
{
    std::string m_Input;
    std::string m_Stem;
    std::string m_Output;
    // HEADERS input of a COMPONENTS run: <out-dir>/category/<include path without extension>.category.inl, and the path
    // the header writes to include it (relative to that category folder, a public include folder of the target).
    std::string m_CategoryOutput;
    std::string m_CategoryInclude;
    // SYSTEMS input: <out-dir>/<stem>.access.inl, the access structs the file includes before its systems.
    std::string m_AccessOutput;
    std::string m_IncludePath;
    std::string m_Source; // shown in generated comments: include path
    bool m_IsTable = false;
    bool m_IsSystems = false;  // a --systems input: //[[meta::system]] tags, output <stem>.systems.inl
    uint64_t m_Size = 0;
    int64_t m_Time = 0;
    bool m_IsCacheHit = false;
    bool m_OutputExists = false;
    // results
    CacheEntry m_NewEntry;
    bool m_Succeeded = true;
    bool m_WasParsed = false;
    int m_WriteResult = 0; // 1 written (or stale in --check), 0 unchanged
    std::string m_Messages;
    std::string m_Warnings;  // printed whether or not the job succeeded (component suffixes)
};

uint64_t OptionsSeed(const RunOptions& options)
{
    std::string key(TOOL_VERSION);
    key += options.m_Variant == RuntimeVariant::TABLE ? "|table|" : "|template|";
    key += options.m_Target;
    key += '|';
    key += options.m_IncludeRoot;
    key += options.m_EmitComponents ? "|components" : "";
    return Fnv1a64(key);
}

void ProcessJob(Job& job, const RunOptions& options, uint64_t seed, const std::map<std::string, CacheEntry>& cache)
{
    METAGEN_ZONE("metagen file");
    std::string text;
    bool read = false;
    {
        METAGEN_ZONE("read");
        read = ReadFileContents(job.m_Input, text);
    }
    if (!read)
    {
        job.m_Succeeded = false;
        job.m_Messages = job.m_Input + ": error: cannot read file\n";
        return;
    }
    {
        METAGEN_ZONE("hash");
        job.m_NewEntry.m_Hash = HashBytes(text.data(), text.size(), seed);
    }
    job.m_NewEntry.m_Size = job.m_Size;
    job.m_NewEntry.m_LastWriteTime = job.m_Time;
    auto found = cache.find(job.m_Input);
    if (found != cache.end() && found->second.m_Hash == job.m_NewEntry.m_Hash && job.m_OutputExists)
    {
        job.m_IsCacheHit = true; // touched, not changed
        job.m_NewEntry.m_Types = found->second.m_Types;
        job.m_NewEntry.m_SystemFacts = found->second.m_SystemFacts;
        return;
    }
    job.m_WasParsed = true;
    FileModel model = job.m_IsTable ? ParseTable(text) : ParseHeader(text);
    if (!model.m_Diagnostics.empty())
    {
        job.m_Succeeded = false;
        for (const Diagnostic& d : model.m_Diagnostics)
        {
            job.m_Messages += job.m_Input + ":" + std::to_string(d.m_Line) + ":" + std::to_string(d.m_Column) +
                              ": error: " + d.m_Message + "\n";
        }
        return;
    }
    if (job.m_IsSystems)
    {
        // The checks across files need every table, so the facts they read are cached with the entry (a hit does not parse).
        for (const SystemDeclaration& system : model.m_Systems)
        {
            job.m_NewEntry.m_SystemFacts.push_back(FactsOf(system));
        }
    }
    // A file is either a header of reflected types (HEADERS) or a file of systems (SYSTEMS): the outputs differ (a compiled
    // .meta.cpp against an .inl the file itself includes), and CMake must know each output's name before metagen runs.
    if (job.m_IsSystems && !model.m_Types.empty())
    {
        job.m_Succeeded = false;
        job.m_Messages = job.m_Input + ":" + std::to_string(model.m_Types.front().m_Line) +
                         ":1: error: tagged types belong in a HEADERS input; this SYSTEMS input may only hold meta::system tags\n";
        return;
    }
    if (!job.m_IsSystems && !model.m_Systems.empty())
    {
        job.m_Succeeded = false;
        job.m_Messages = job.m_Input + ":" + std::to_string(model.m_Systems.front().m_Line) +
                         ":1: error: meta::system tags are read from SYSTEMS inputs only (metagen_target(... SYSTEMS <file>))\n";
        return;
    }
    // entity store markers: in a COMPONENTS run the category constants go to <include path>.category.inl, which the header itself
    // includes as its last line, so every file that sees the types sees the constants (engine/entities/ComponentCategory.h).
    for (const TypeDeclaration& type : model.m_Types)
    {
        if (type.m_EntityCategory.empty())
        {
            continue;
        }
        if (job.m_CategoryOutput.empty())
        {
            // Not a COMPONENTS run (a build without the entity store): the marker tags the struct for reflection only, and the
            // header guards its #include of the category file the same way (source/scene/Transform.h).
            break;
        }
        if (text.find(job.m_CategoryInclude) == std::string::npos)
        {
            job.m_Succeeded = false;
            job.m_Messages = job.m_Input + ":" + std::to_string(type.m_Line) +
                             ":1: error: a header with entity store markers includes its generated category constants as its last line: "
                             "#include \"" + job.m_CategoryInclude + "\"\n";
            return;
        }
        break;
    }
    // Access-struct systems: their structs go to <stem>.access.inl, which the file includes before its systems.
    for (const SystemDeclaration& system : model.m_Systems)
    {
        const std::string include = job.m_Stem + ".access.inl";
        if (system.IsAccessStruct() && text.find(include) == std::string::npos)
        {
            job.m_Succeeded = false;
            job.m_Messages = job.m_Input + ":" + std::to_string(system.m_Line) +
                             ":1: error: a file with .AccessStruct = true systems includes their structs before them: #include \"" +
                             include + "\"\n";
            return;
        }
    }
    for (const TypeDeclaration& type : model.m_Types)
    {
        job.m_NewEntry.m_Types.push_back({ type.QualifiedName(), type.m_Line, options.m_EmitComponents && IsComponent(type), HlslSourceOf(type) });
        const std::string warning = ComponentSuffixWarning(type);
        if (!warning.empty())
        {
            job.m_Warnings += job.m_Input + ":" + std::to_string(type.m_Line) + ":1: warning: " + warning + "\n";
        }
    }
    EmitOptions emit;
    emit.m_Variant = options.m_Variant;
    emit.m_Target = options.m_Target;
    emit.m_IncludePath = job.m_IncludePath;
    emit.m_Stem = job.m_Stem;
    emit.m_SourcePath = job.m_Source;
    emit.m_EmitComponents = options.m_EmitComponents;
    std::string out;
    {
        METAGEN_ZONE("emit");
        out = job.m_IsSystems ? EmitSystemsFile(model, emit) : EmitFile(model, emit);
    }
    {
        // Own block: Tracy allows one zone per scope (its ZoneScopedN declares a fixed variable name).
        METAGEN_ZONE("write if changed");
        job.m_WriteResult = WriteIfChanged(job.m_Output, out, options.m_IsCheckOnly);
        if (job.m_WriteResult >= 0 && !job.m_CategoryOutput.empty())
        {
            std::error_code ec;
            if (!options.m_IsCheckOnly)
            {
                fs::create_directories(fs::path(job.m_CategoryOutput).parent_path(), ec);
            }
            const int categoryWrite = WriteIfChanged(job.m_CategoryOutput, EmitCategoryFile(model, emit), options.m_IsCheckOnly);
            job.m_WriteResult = categoryWrite < 0 ? categoryWrite : std::max(job.m_WriteResult, categoryWrite);
        }
        if (job.m_WriteResult >= 0 && !job.m_AccessOutput.empty())
        {
            const int accessWrite = WriteIfChanged(job.m_AccessOutput, EmitAccessFile(model, emit), options.m_IsCheckOnly);
            job.m_WriteResult = accessWrite < 0 ? accessWrite : std::max(job.m_WriteResult, accessWrite);
        }
    }
    if (job.m_WriteResult < 0)
    {
        job.m_Succeeded = false;
        job.m_Messages = job.m_Output + ": error: cannot write file\n";
    }
}

std::map<std::string, CacheEntry> LoadCache(const std::string& path, uint64_t seed)
{
    std::map<std::string, CacheEntry> cache;
    std::string text;
    if (!ReadFileContents(path, text))
    {
        return cache;
    }
    size_t pos = 0;
    auto nextLine = [&](std::string_view& line)
    {
        if (pos >= text.size())
        {
            return false;
        }
        size_t end = text.find('\n', pos);
        if (end == std::string::npos)
        {
            end = text.size();
        }
        line = std::string_view(text).substr(pos, end - pos);
        pos = end + 1;
        return true;
    };
    std::string_view line;
    char header[64];
    std::snprintf(header, sizeof(header), "%s %016llx", CACHE_MAGIC.data(), static_cast<unsigned long long>(seed));
    if (!nextLine(line) || line != header)
    {
        return cache; // other tool version or options: everything is a miss
    }
    CacheEntry* lastEntry = nullptr;
    while (nextLine(line))
    {
        if (line.substr(0, CACHE_HLSL_PREFIX.size()) == CACHE_HLSL_PREFIX && lastEntry != nullptr && !lastEntry->m_Types.empty())
        {
            // \t\t<hlsl text>: the generated HLSL of the type above
            std::string source(line.substr(CACHE_HLSL_PREFIX.size()));
            std::replace(source.begin(), source.end(), CACHE_NEWLINE_MARK, '\n');
            lastEntry->m_Types.back().m_HlslSource = std::move(source);
            continue;
        }
        if (lastEntry != nullptr && line.substr(0, CACHE_SYSTEM_PREFIX.size()) == CACHE_SYSTEM_PREFIX)
        {
            std::vector<std::string> fields;
            if (SplitCacheFields(line.substr(CACHE_SYSTEM_PREFIX.size()), 3, fields))
            {
                SystemFacts facts;
                facts.m_Line = static_cast<uint32_t>(std::strtoul(fields[0].c_str(), nullptr, 10));
                facts.m_Namespace = std::move(fields[1]);
                facts.m_Name = std::move(fields[2]);
                lastEntry->m_SystemFacts.push_back(std::move(facts));
            }
            continue;
        }
        if (lastEntry != nullptr && !lastEntry->m_SystemFacts.empty() &&
            line.substr(0, CACHE_DESIGNATOR_PREFIX.size()) == CACHE_DESIGNATOR_PREFIX)
        {
            std::vector<std::string> fields;
            if (SplitCacheFields(line.substr(CACHE_DESIGNATOR_PREFIX.size()), 2, fields))
            {
                lastEntry->m_SystemFacts.back().m_Designators.push_back({ std::move(fields[0]), std::move(fields[1]) });
            }
            continue;
        }
        if (lastEntry != nullptr && !lastEntry->m_SystemFacts.empty() && line.substr(0, CACHE_ENTRY_PREFIX.size()) == CACHE_ENTRY_PREFIX)
        {
            std::vector<std::string> fields;
            if (SplitCacheFields(line.substr(CACHE_ENTRY_PREFIX.size()), 3, fields))
            {
                lastEntry->m_SystemFacts.back().m_Entries.push_back({ std::move(fields[0]), std::move(fields[1]), std::move(fields[2]) });
            }
            continue;
        }
        if (!line.empty() && line[0] == '\t' && lastEntry != nullptr)
        {
            // \t<line> <qualified name>: a tagged type of the entry above
            const std::string typeText(line.substr(1));
            unsigned declaredLine = 0;
            int typeConsumed = 0;
            if (std::sscanf(typeText.c_str(), "%u %n", &declaredLine, &typeConsumed) == 1 && typeConsumed > 0)
            {
                std::string name = typeText.substr(static_cast<size_t>(typeConsumed));
                const bool isComponent = !name.empty() && name[0] == CACHE_COMPONENT_MARK;
                lastEntry->m_Types.push_back({ isComponent ? name.substr(1) : name, declaredLine, isComponent, {} });
            }
            continue;
        }
        // <hash hex> <size> <time> <path>
        unsigned long long hash = 0;
        unsigned long long size = 0;
        long long time = 0;
        int consumed = 0;
        const std::string copy(line);
        if (std::sscanf(copy.c_str(), "%llx %llu %lld %n", &hash, &size, &time, &consumed) == 3 && consumed > 0)
        {
            CacheEntry e;
            e.m_Hash = hash;
            e.m_Size = size;
            e.m_LastWriteTime = time;
            lastEntry = &(cache[copy.substr(static_cast<size_t>(consumed))] = e);
        }
    }
    return cache;
}

std::string EscapeDepfilePath(const std::string& path)
{
    std::string out;
    for (char c : path)
    {
        if (c == ' ' || c == '#')
        {
            out.push_back('\\');
        }
        else if (c == '$')
        {
            out.push_back('$');
        }
        out.push_back(c);
    }
    return out;
}
// Serial: names. Every input gets its output files here, and nothing is read or written, so `--list-outputs` can print the same
// names a run would write. The output is <stem>.meta.cpp; when two inputs share a stem (core/BasicTypes.h, graph/GraphTypes.h), each of
// them uses its include path without the extension made an identifier instead (core_types.meta.cpp).
// cmake/Metagen.cmake must know the names at configure time, before this tool exists, so it repeats the rule and hands its names
// to --expect-output; a mismatch is reported by CheckExpectedOutputs below instead of showing up as a missing build output.
std::vector<Job> NameJobs(const RunOptions& options, int& exitCode)
{
    std::error_code ec;
    const fs::path includeRoot =
        options.m_IncludeRoot.empty() ? fs::path() : fs::absolute(options.m_IncludeRoot, ec).lexically_normal();

    std::vector<Job> jobs;
    jobs.reserve(options.m_Inputs.size());
    std::map<std::string, int> stemCount;
    for (const std::string& input : options.m_Inputs)
    {
        Job job;
        const fs::path absolutePath = fs::absolute(input, ec).lexically_normal();
        job.m_Input = NormalizePath(absolutePath);
        job.m_IsTable = absolutePath.extension() == ".meta";
        job.m_Stem = MakeIdentifier(absolutePath.stem().string());
        std::string include = job.m_Input;
        if (!includeRoot.empty())
        {
            const fs::path relativePath = absolutePath.lexically_relative(includeRoot);
            if (!relativePath.empty() && relativePath.native()[0] != '.')
            {
                include = relativePath.generic_string();
            }
        }
        job.m_IncludePath = include;
        job.m_Source = include;
        ++stemCount[job.m_Stem];
        jobs.push_back(std::move(job));
    }
    std::map<std::string, std::string> nameOwner;
    for (Job& job : jobs)
    {
        if (stemCount[job.m_Stem] > 1)
        {
            const size_t dot = job.m_IncludePath.find_last_of('.');
            const size_t slash = job.m_IncludePath.find_last_of('/');
            const bool hasExtension = dot != std::string::npos && (slash == std::string::npos || dot > slash);
            job.m_Stem = MakeIdentifier(hasExtension ? job.m_IncludePath.substr(0, dot) : job.m_IncludePath);
        }
        auto [it, inserted] = nameOwner.emplace(job.m_Stem, job.m_Input);
        if (!inserted)
        {
            std::fprintf
            (
                stderr,
                "%s: error: output name '%s.meta.cpp' is already used by %s (an input listed twice?)\n",
                job.m_Input.c_str(),
                job.m_Stem.c_str(),
                it->second.c_str()
            );
            job.m_Succeeded = false;
            exitCode = 2;
            continue;
        }
        job.m_Output = NormalizePath(fs::path(options.m_OutputDirectory) / (job.m_Stem + ".meta.cpp"));
        if (options.m_EmitComponents && !job.m_IsTable)
        {
            // The include path without its extension (scene/entities/EntityComponents), or the plain file stem for a header
            // outside the include root; cmake/Metagen.cmake applies the same rule.
            std::string base = job.m_IncludePath == job.m_Input ? fs::path(job.m_Input).stem().string() : job.m_IncludePath;
            const size_t dot = base.find_last_of('.');
            const size_t slash = base.find_last_of('/');
            if (dot != std::string::npos && (slash == std::string::npos || dot > slash))
            {
                base.resize(dot);
            }
            job.m_CategoryInclude = base + ".category.inl";
            job.m_CategoryOutput = NormalizePath(fs::path(options.m_OutputDirectory) / "category" / job.m_CategoryInclude);
        }
    }
    // SYSTEMS inputs: <stem>.systems.inl, named by the plain stem (cmake/Metagen.cmake uses the same rule); two of them with
    // one stem, or one file listed both as a header and as a systems file, is an error.
    std::set<std::string> systemStemsSeen;
    for (const std::string& input : options.m_SystemInputs)
    {
        Job job;
        const fs::path absolutePath = fs::absolute(input, ec).lexically_normal();
        job.m_Input = NormalizePath(absolutePath);
        job.m_IsSystems = true;
        job.m_Stem = MakeIdentifier(absolutePath.stem().string());
        std::string include = job.m_Input;
        if (!includeRoot.empty())
        {
            const fs::path relativePath = absolutePath.lexically_relative(includeRoot);
            if (!relativePath.empty() && relativePath.native()[0] != '.')
            {
                include = relativePath.generic_string();
            }
        }
        job.m_IncludePath = include;
        job.m_Source = include;
        bool isListedTwice = !systemStemsSeen.insert(job.m_Stem).second;
        for (const Job& other : jobs)
        {
            isListedTwice |= other.m_Input == job.m_Input;
        }
        if (isListedTwice)
        {
            std::fprintf
            (
                stderr,
                "%s: error: output name '%s.systems.inl' is already used, or the file is also a HEADERS input\n",
                job.m_Input.c_str(),
                job.m_Stem.c_str()
            );
            exitCode = 2;
            continue;
        }
        job.m_Output = NormalizePath(fs::path(options.m_OutputDirectory) / (job.m_Stem + ".systems.inl"));
        job.m_AccessOutput = NormalizePath(fs::path(options.m_OutputDirectory) / (job.m_Stem + ".access.inl"));
        jobs.push_back(std::move(job));
    }
    return jobs;
}

// The names the build system promised (--expect-output <input> <file>) against the names chosen above.
bool CheckExpectedOutputs(const RunOptions& options, const std::vector<Job>& jobs)
{
    std::error_code ec;
    bool isMatching = true;
    for (const auto& [expectedInput, expectedOutput] : options.m_ExpectedOutputs)
    {
        const std::string input = NormalizePath(fs::absolute(expectedInput, ec).lexically_normal());
        const std::string output = NormalizePath(fs::path(expectedOutput));
        const Job* owner = nullptr;
        for (const Job& job : jobs)
        {
            if (job.m_Input == input)
            {
                owner = &job;
            }
        }
        const bool isNamed = owner != nullptr &&
                             (owner->m_Output == output || owner->m_CategoryOutput == output || owner->m_AccessOutput == output);
        if (!isNamed)
        {
            std::fprintf
            (
                stderr,
                "%s: error: the build system expects the output '%s', but metagen names %s (cmake/Metagen.cmake and the naming rule of "
                "tools/metagen/src/Driver.cpp differ)\n",
                input.c_str(),
                output.c_str(),
                owner == nullptr ? "no output for this input" : ("'" + owner->m_Output + "'").c_str()
            );
            isMatching = false;
        }
    }
    return isMatching;
}
} // namespace

uint64_t HashBytes(const void* data, size_t size, uint64_t seed)
{
    const unsigned char* p = static_cast<const unsigned char*>(data);
    uint64_t h = seed ^ (size * 0x9e3779b97f4a7c15ull);
    while (size >= 8)
    {
        uint64_t word;
        std::memcpy(&word, p, 8);
        h = (h ^ Mix(word)) * 0x9e3779b97f4a7c15ull;
        h = (h << 31) | (h >> 33);
        p += 8;
        size -= 8;
    }
    uint64_t tail = 0;
    std::memcpy(&tail, p, size);
    h = (h ^ Mix(tail ^ size)) * 0x9e3779b97f4a7c15ull;
    return Mix(h);
}

int ListOutputs(const RunOptions& options, std::FILE* to)
{
    if (options.m_OutputDirectory.empty())
    {
        std::fprintf(stderr, "metagen: error: --out-dir is required\n");
        return 2;
    }
    int exitCode = 0;
    for (const Job& job : NameJobs(options, exitCode))
    {
        if (!job.m_Succeeded)
        {
            continue;
        }
        for (const std::string* output : { &job.m_Output, &job.m_CategoryOutput, &job.m_AccessOutput })
        {
            if (!output->empty())
            {
                std::fprintf(to, "%s\t%s\n", job.m_Input.c_str(), output->c_str());
            }
        }
    }
    return exitCode;
}

int Run(const RunOptions& options, RunStats& stats)
{
    METAGEN_ZONE("metagen run");
    const auto start = std::chrono::steady_clock::now();
    int exitCode = 0;
    std::error_code ec;
    if (options.m_OutputDirectory.empty())
    {
        std::fprintf(stderr, "metagen: error: --out-dir is required\n");
        return 2;
    }
    if (!options.m_IsCheckOnly)
    {
        fs::create_directories(options.m_OutputDirectory, ec);
    }
    const uint64_t seed = OptionsSeed(options);
    const std::string targetId = MakeIdentifier(options.m_Target);
    const std::string cachePath = NormalizePath(fs::path(options.m_OutputDirectory) / (targetId + ".metagen-cache"));
    std::map<std::string, CacheEntry> cache;
    if (options.m_UseCache)
    {
        METAGEN_ZONE("load cache");
        cache = LoadCache(cachePath, seed);
    }
    std::vector<Job> jobs = NameJobs(options, exitCode);
    if (!CheckExpectedOutputs(options, jobs))
    {
        return 2;
    }
    jobs.erase
    (
        std::remove_if
        (
            jobs.begin(),
            jobs.end(),
            [](const Job& job)
            {
                return !job.m_Succeeded;
            }
        ),
        jobs.end()
    );

    // Outputs that exist: one listing of the output folder instead of one query per output.
    std::set<std::string> existingOutputs;
    for (const fs::directory_entry& entry : fs::directory_iterator(options.m_OutputDirectory, ec))
    {
        existingOutputs.insert(NormalizePath(entry.path()));
    }
    ec.clear();

    // Serial: stat-based hits, one attribute query per input (directory_entry caches size and time).
    for (Job& job : jobs)
    {
        const fs::directory_entry entry(fs::path(job.m_Input), ec);
        if (ec || !entry.is_regular_file(ec))
        {
            std::fprintf(stderr, "%s: error: input file not found\n", job.m_Input.c_str());
            job.m_Succeeded = false;
            exitCode = 2;
            ec.clear();
            continue;
        }
        job.m_Size = static_cast<uint64_t>(entry.file_size(ec));
        job.m_Time = static_cast<int64_t>(entry.last_write_time(ec).time_since_epoch().count());
        job.m_OutputExists = existingOutputs.count(job.m_Output) != 0 &&
                             (job.m_CategoryOutput.empty() || fs::exists(fs::path(job.m_CategoryOutput), ec)) &&
                             (job.m_AccessOutput.empty() || existingOutputs.count(job.m_AccessOutput) != 0);
        ec.clear();
        auto found = cache.find(job.m_Input);
        if (found != cache.end() && found->second.m_Size == job.m_Size &&
            found->second.m_LastWriteTime == job.m_Time && job.m_OutputExists)
        {
            job.m_IsCacheHit = true;
            job.m_NewEntry = found->second;
        }
    }
    jobs.erase
    (
        std::remove_if
        (
            jobs.begin(),
            jobs.end(),
            [](const Job& job)
            {
                return !job.m_Succeeded;
            }
        ),
        jobs.end()
    );
    stats.m_FileCount = static_cast<uint32_t>(jobs.size());

    // Parallel: everything that was not a stat hit.
    std::vector<Job*> pendingJobs;
    for (Job& job : jobs)
    {
        if (!job.m_IsCacheHit)
        {
            pendingJobs.push_back(&job);
        }
    }
    if (pendingJobs.size() < PARALLEL_MIN_FILES)
    {
        for (Job* job : pendingJobs)
        {
            ProcessJob(*job, options, seed, cache);
        }
    }
    else
    {
        const unsigned workers = toolscommon::ResolveWorkerCount(options.m_JobCount, pendingJobs.size());
        toolscommon::ParallelFor(
            pendingJobs.size(), workers,
            [&](std::size_t index, unsigned) { ProcessJob(*pendingJobs[index], options, seed, cache); }
        );
    }

    // Serial: two tagged types with one qualified name. Files are parsed one by one, so only here can both be seen; at run
    // time the second registration would replace the first without a message (one-definition-rule violation, or a name-hash
    // collision between two different types). Cache hits take their names from the cache.
    {
        std::map<std::string, std::pair<const Job*, uint32_t>> definedAt;
        for (const Job& job : jobs)
        {
            if (!job.m_Succeeded)
            {
                continue;
            }
            for (const CachedType& type : job.m_NewEntry.m_Types)
            {
                auto [place, isFirst] = definedAt.emplace(type.m_QualifiedName, std::make_pair(&job, type.m_Line));
                if (!isFirst)
                {
                    std::fprintf
                    (
                        stderr,
                        "%s:%u: error: type '%s' is also defined at %s:%u: two tagged types cannot share a qualified name\n",
                        job.m_Input.c_str(),
                        type.m_Line,
                        type.m_QualifiedName.c_str(),
                        place->second.first->m_Input.c_str(),
                        place->second.second
                    );
                    ++stats.m_Errors;
                    exitCode = 2;
                }
            }
        }
    }

    // Serial: report, registry, cache, depfile, stamp.
    bool cacheChanged = false;
    std::vector<std::string> stems;
    std::vector<std::string> systemStems;  // in SYSTEMS order (registration order), not sorted
    for (const Job& job : jobs)
    {
        (job.m_IsSystems ? systemStems : stems).push_back(job.m_Stem);
        stats.m_CacheHits += job.m_IsCacheHit ? 1 : 0;
        stats.m_ParsedCount += job.m_WasParsed ? 1 : 0;
        std::fputs(job.m_Warnings.c_str(), stderr);
        if (!job.m_Succeeded)
        {
            std::fputs(job.m_Messages.c_str(), stderr);
            ++stats.m_Errors;
            exitCode = 2;
            continue;
        }
        if (job.m_WriteResult == 1)
        {
            ++stats.m_WrittenCount;
            if (options.m_IsVerbose || options.m_IsCheckOnly)
            {
                std::printf("%s %s\n", options.m_IsCheckOnly ? "stale" : "wrote", job.m_Output.c_str());
            }
        }
        auto found = cache.find(job.m_Input);
        cacheChanged |= found == cache.end() || found->second.m_Hash != job.m_NewEntry.m_Hash ||
                        found->second.m_Size != job.m_NewEntry.m_Size ||
                        found->second.m_LastWriteTime != job.m_NewEntry.m_LastWriteTime;
    }
    cacheChanged |= cache.size() != jobs.size();
    std::sort(stems.begin(), stems.end());
    // Serial: the checks across systems (AccessCheck.h). The components of the target come from the cached facts of its
    // headers; without --components no set is known and the unknown-component check (PL0003) is skipped.
    {
        std::set<std::string> knownComponents;
        for (const Job& job : jobs)
        {
            for (const CachedType& type : job.m_NewEntry.m_Types)
            {
                if (type.m_IsComponent)
                {
                    knownComponents.insert(type.m_QualifiedName);
                }
            }
        }
        const std::set<std::string>* known = options.m_EmitComponents && !knownComponents.empty() ? &knownComponents : nullptr;
        std::vector<SystemAccess> tables;
        for (const Job& job : jobs)
        {
            if (!job.m_Succeeded)
            {
                continue;
            }
            for (const SystemFacts& system : job.m_NewEntry.m_SystemFacts)
            {
                tables.push_back(BuildSystemAccess(system, job.m_Input, known));
            }
        }
        const std::vector<Diag> diags = CheckAccess(tables);
        for (const Diag& diag : diags)
        {
            std::fprintf(stderr, "%s\n", FormatDiag(diag).c_str());
            stats.m_AccessDiagnostics.push_back(FormatDiag(diag));
        }
        if (HasError(diags))
        {
            ++stats.m_Errors;
            exitCode = 2;
        }
    }
    const std::string registryPath =
        NormalizePath(fs::path(options.m_OutputDirectory) / (targetId + ".registry.meta.cpp"));
    const int registryWrite = [&]
    {
        METAGEN_ZONE("registry");
        return WriteIfChanged(
            registryPath, EmitRegistry(options.m_Target, stems, options.m_EmitComponents, systemStems), options.m_IsCheckOnly
        );
    }();
    if (options.m_EmitComponents && registryWrite >= 0)
    {
        // The debugger view of the archetypes of this target's components (every file's, parsed this run or cached).
        std::vector<ComponentName> components;
        for (const Job& job : jobs)
        {
            for (const CachedType& type : job.m_NewEntry.m_Types)
            {
                if (type.m_IsComponent)
                {
                    components.push_back({ type.m_QualifiedName, Fnv1a32(type.m_QualifiedName) });
                }
            }
        }
        std::sort
        (
            components.begin(),
            components.end(),
            [](const ComponentName& a, const ComponentName& b) { return a.m_QualifiedName < b.m_QualifiedName; }
        );
        const std::string natvisPath = NormalizePath(fs::path(options.m_OutputDirectory) / (targetId + ".components.natvis"));
        const int natvisWrite = WriteIfChanged(natvisPath, EmitComponentNatvis(options.m_Target, components), options.m_IsCheckOnly);
        if (natvisWrite < 0)
        {
            std::fprintf(stderr, "%s: error: cannot write file\n", natvisPath.c_str());
            exitCode = 2;
        }
        else if (natvisWrite == 1)
        {
            ++stats.m_WrittenCount;
        }
    }
    if (!options.m_HlslHeader.empty() && registryWrite >= 0)
    {
        // Every .Hlsl struct of this target (parsed this run or cached), one shader include. Written only when the bytes change.
        std::vector<HlslStruct> structs;
        for (const Job& job : jobs)
        {
            for (const CachedType& type : job.m_NewEntry.m_Types)
            {
                if (!type.m_HlslSource.empty())
                {
                    structs.push_back({ type.m_QualifiedName, type.m_HlslSource });
                }
            }
        }
        std::sort
        (
            structs.begin(),
            structs.end(),
            [](const HlslStruct& a, const HlslStruct& b) { return a.m_QualifiedName < b.m_QualifiedName; }
        );
        const int hlslWrite = WriteIfChanged(options.m_HlslHeader, EmitHlslHeader(options.m_Target, structs), options.m_IsCheckOnly);
        if (hlslWrite < 0)
        {
            std::fprintf(stderr, "%s: error: cannot write file\n", options.m_HlslHeader.c_str());
            exitCode = 2;
        }
        else if (hlslWrite == 1)
        {
            ++stats.m_WrittenCount;
        }
    }
    if (registryWrite < 0)
    {
        std::fprintf(stderr, "%s: error: cannot write file\n", registryPath.c_str());
        exitCode = 2;
    }
    else if (registryWrite == 1)
    {
        ++stats.m_WrittenCount;
        if (options.m_IsVerbose || options.m_IsCheckOnly)
        {
            std::printf("%s %s\n", options.m_IsCheckOnly ? "stale" : "wrote", registryPath.c_str());
        }
    }

    if (options.m_IsCheckOnly)
    {
        stats.m_Seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
        return exitCode ? exitCode : (stats.m_WrittenCount ? 1 : 0);
    }
    if (cacheChanged && options.m_UseCache)
    {
        std::string text;
        char line[128];
        std::snprintf(line, sizeof(line), "%s %016llx\n", CACHE_MAGIC.data(), static_cast<unsigned long long>(seed));
        text += line;
        for (const Job& job : jobs)
        {
            if (!job.m_Succeeded)
            {
                continue;  // retried next run
            }
            std::snprintf
            (
                line,
                sizeof(line),
                "%016llx %llu %lld ",
                static_cast<unsigned long long>(job.m_NewEntry.m_Hash),
                static_cast<unsigned long long>(job.m_NewEntry.m_Size),
                static_cast<long long>(job.m_NewEntry.m_LastWriteTime)
            );
            text += line;
            text += job.m_Input;
            text += '\n';
            for (const SystemFacts& system : job.m_NewEntry.m_SystemFacts)
            {
                text += std::string(CACHE_SYSTEM_PREFIX) + std::to_string(system.m_Line) + '\t' + EscapeCacheField(system.m_Namespace) +
                        '\t' + EscapeCacheField(system.m_Name) + '\n';
                for (const Attribute& designator : system.m_Designators)
                {
                    text += std::string(CACHE_DESIGNATOR_PREFIX) + EscapeCacheField(designator.m_Key) + '\t' +
                            EscapeCacheField(designator.m_Value) + '\n';
                }
                for (const SystemAccessEntry& entry : system.m_Entries)
                {
                    text += std::string(CACHE_ENTRY_PREFIX) + EscapeCacheField(entry.m_List) + '\t' + EscapeCacheField(entry.m_Type) +
                            '\t' + EscapeCacheField(entry.m_Member) + '\n';
                }
            }
            for (const CachedType& type : job.m_NewEntry.m_Types)
            {
                text += '\t' + std::to_string(type.m_Line) + ' ' + (type.m_IsComponent ? std::string(1, CACHE_COMPONENT_MARK) : std::string()) +
                        type.m_QualifiedName + '\n';
                if (!type.m_HlslSource.empty())
                {
                    std::string source = type.m_HlslSource;
                    std::replace(source.begin(), source.end(), '\n', CACHE_NEWLINE_MARK);
                    text += std::string(CACHE_HLSL_PREFIX) + source + '\n';
                }
            }
        }
        WriteFileContents(cachePath, text);
    }
    if (!options.m_Depfile.empty())
    {
        std::string text = EscapeDepfilePath
                           (
                               options.m_Stamp.empty() ? registryPath : NormalizePath(fs::absolute(options.m_Stamp, ec))
                           ) +
                           ":";
        for (const Job& job : jobs)
        {
            text += " \\\n  " + EscapeDepfilePath(job.m_Input);
        }
        text += "\n";
        WriteIfChanged(options.m_Depfile, text, false);
    }
    if (!options.m_Stamp.empty() && exitCode == 0)
    {
        WriteFileContents(options.m_Stamp, "");  // touched on every successful run
    }
    stats.m_Seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
    return exitCode;
}
}  // namespace metagen
