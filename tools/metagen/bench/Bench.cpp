// tools/metagen/bench/Bench.cpp
// metagen speed against its budgets: warm run of the repository < 10 ms, cold run
// < 100 ms, typical header < 1 ms. Results go to ../BENCHMARKS.md.
//
// USAGE: metagen_bench <out-dir> <inputs...> [@response-file]   in-process timings of the whole pipeline:
//          cold (no cache, empty output folder), warm (cache hit), touched (hash hit), and parse+emit per file.
//        metagen_bench --synthetic <out-dir> <count>             writes <count> tagged headers into <out-dir>/src
//          (10 structs x 8 fields each, about 6 KB) and benchmarks them.
//        metagen_bench --scaling <out-dir> <count> [trace.json]   the same headers: lex / parse / emit split, thread
//          scaling (with and without writes), cache cases; a per-zone table (and Tracy zones) when built with -DMETAGEN_PROFILE=ON.
//        metagen_bench --create <dir> <count>   file creation alone: extension, size, threads, folders.
//        metagen_bench --prescan <files...>      cost of the META_ and //[[ pre-scans over real headers.
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <string>
#include <thread>
#include <vector>

#include "Lexer.h"
#include "Metagen.h"

#if defined(METAGEN_PROFILE)
#include "Profile/Profile.h"
#endif

namespace fs = std::filesystem;

namespace
{
constexpr int WARM_REPEATS = 20;
constexpr int PARSE_REPEATS = 50;
constexpr int SPLIT_REPEATS = 5;
constexpr int SCALING_REPEATS = 3;
constexpr int CREATE_REPEATS = 3;
constexpr int PRESCAN_REPEATS = 20;

double Now()
{
    return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

std::string ReadFileContents(const fs::path& path)
{
    std::string text;
    std::FILE* file = std::fopen(path.string().c_str(), "rb");
    if (!file)
    {
        return text;
    }
    char buffer[65536];
    size_t got = 0;
    while ((got = std::fread(buffer, 1, sizeof(buffer), file)) > 0)
    {
        text.append(buffer, got);
    }
    std::fclose(file);
    return text;
}

std::vector<std::string> WriteSynthetic(const fs::path& dir, int count)
{
    fs::create_directories(dir);
    std::vector<std::string> files;
    for (int i = 0; i < count; ++i)
    {
        std::string text = "// synthetic header " + std::to_string(i) +
                           "\n#pragma once\n#include <vector>\n\n#include <Core/BasicTypes.h>\n"
                           "#include <Reflect/MetaTags.h>\n\nnamespace bench\n{\n";
        for (int s = 0; s < 10; ++s)
        {
            const std::string name = "S" + std::to_string(i) + "_" + std::to_string(s);
            text += "META_STRUCT(component)\nstruct " + name + "\n{\n";
            text += "    META_PROPERTY(ui.drag, min = 0.0f)\n    f32 m_A = 0.0f;\n";
            text += "    f32 m_B = 1.0f;\n    i32 m_C = 0;\n    u32 m_D[4] = {};\n    std::vector<f32> m_E;\n";
            text +=
                "    // a comment line that the scanner skips with memchr\n    bool m_F = false;\n    u64 m_G = 0;\n";
            text += "    f64 m_H = 0.0;\n\n    f32 Sum() const { return m_A + m_B; }\n};\n\n";
        }
        text += "} // namespace bench\n";
        const fs::path path = dir / ("synthetic_" + std::to_string(i) + ".h");
        std::FILE* file = std::fopen(path.string().c_str(), "wb");
        if (file)
        {
            std::fwrite(text.data(), 1, text.size(), file);
            std::fclose(file);
        }
        files.push_back(path.string());
    }
    return files;
}

int Bench(const fs::path& outputDirectory, const std::vector<std::string>& inputs)
{
    std::error_code ec;
    fs::remove_all(outputDirectory / "gen", ec);
    metagen::RunOptions options;
    options.m_Inputs = inputs;
    options.m_OutputDirectory = (outputDirectory / "gen").string();
    options.m_Target = "bench";

    uint64_t bytes = 0;
    for (const std::string& f : inputs)
    {
        bytes += fs::file_size(f, ec);
    }

    metagen::RunStats cold;
    double t0 = Now();
    if (metagen::Run(options, cold) != 0)
    {
        std::printf("cold run failed\n");
        return 1;
    }
    const double coldMs = (Now() - t0) * 1000.0;

    std::vector<double> warm;
    for (int i = 0; i < WARM_REPEATS; ++i)
    {
        metagen::RunStats stats;
        t0 = Now();
        metagen::Run(options, stats);
        warm.push_back((Now() - t0) * 1000.0);
    }
    std::sort(warm.begin(), warm.end());

    // Touch every input: stat misses, content hash hits.
    for (const std::string& f : inputs)
    {
        fs::last_write_time(f, fs::last_write_time(f, ec) + std::chrono::seconds(1), ec);
    }
    metagen::RunStats touched;
    t0 = Now();
    metagen::Run(options, touched);
    const double touchedMs = (Now() - t0) * 1000.0;

    // Parse + emit per file, in memory (no IO): the per-header cost.
    std::vector<double> perFile;
    size_t largest = 0;
    double largestMs = 0.0;
    for (const std::string& f : inputs)
    {
        const std::string text = ReadFileContents(f);
        const bool table = fs::path(f).extension() == ".meta";
        double best = 1e9;
        for (int r = 0; r < PARSE_REPEATS; ++r)
        {
            t0 = Now();
            const metagen::FileModel model = table ? metagen::ParseTable(text) : metagen::ParseHeader(text);
            metagen::EmitOptions emit;
            emit.m_Target = "bench";
            emit.m_Stem = "x";
            const std::string out = metagen::EmitFile(model, emit);
            best = std::min(best, (Now() - t0) * 1000.0);
            if (out.empty())
            {
                return 1;
            }
        }
        perFile.push_back(best);
        if (text.size() > largest)
        {
            largest = text.size();
            largestMs = best;
        }
    }
    std::sort(perFile.begin(), perFile.end());
    const double median = perFile.empty() ? 0.0 : perFile[perFile.size() / 2];
    const double worst = perFile.empty() ? 0.0 : perFile.back();

    std::printf
    (
        "inputs           %zu files, %.1f KB, %u files parsed cold\n",
        inputs.size(),
        static_cast<double>(bytes) / 1024.0,
        cold.m_ParsedCount
    );
    std::printf
    (
        "cold run         %8.3f ms   (budget < 100 ms)  parsed %u, written %u\n",
        coldMs,
        cold.m_ParsedCount,
        cold.m_WrittenCount
    );
    std::printf
    (
        "warm run         %8.3f ms   median of %d (min %.3f, max %.3f)  (budget < 10 ms)\n",
        warm[warm.size() / 2],
        WARM_REPEATS,
        warm.front(),
        warm.back()
    );
    std::printf
    (
        "touched run      %8.3f ms   (stat miss, hash hit: %u hits, %u parsed)\n",
        touchedMs,
        touched.m_CacheHits,
        touched.m_ParsedCount
    );
    std::printf
    (
        "parse+emit/file  %8.3f ms   median, worst %.3f ms, largest file (%.1f KB) %.3f ms  (budget < 1 ms)\n",
        median,
        worst,
        static_cast<double>(largest) / 1024.0,
        largestMs
    );
    return 0;
}

double Percentile(std::vector<double> values, double fraction)
{
    if (values.empty())
    {
        return 0.0;
    }
    std::sort(values.begin(), values.end());
    return values[static_cast<size_t>(fraction * static_cast<double>(values.size() - 1) + 0.5)];
}

double Sum(const std::vector<double>& values)
{
    double total = 0.0;
    for (double value : values)
    {
        total += value;
    }
    return total;
}

// Lex, parse (without the lex inside it) and emit timed apart for every input, in memory, one thread, best of
// SPLIT_REPEATS per file. Parse = ParseHeader/ParseTable minus a separate Tokenize of the same text.
void StageSplit(const std::vector<std::string>& inputs)
{
    std::vector<double> lexMs;
    std::vector<double> parseMs;
    std::vector<double> emitMs;
    std::vector<double> totalMs;
    uint64_t bytes = 0;
    for (const std::string& input : inputs)
    {
        const std::string text = ReadFileContents(input);
        bytes += text.size();
        const bool table = fs::path(input).extension() == ".meta";
        double bestLex = 1e9;
        double bestParse = 1e9;
        double bestEmit = 1e9;
        for (int repeat = 0; repeat < SPLIT_REPEATS; ++repeat)
        {
            double start = Now();
            const metagen::LexResult lex = metagen::Tokenize(text, table);
            bestLex = std::min(bestLex, (Now() - start) * 1000.0);
            start = Now();
            const metagen::FileModel model = table ? metagen::ParseTable(text) : metagen::ParseHeader(text);
            bestParse = std::min(bestParse, (Now() - start) * 1000.0);
            metagen::EmitOptions emit;
            emit.m_Target = "bench";
            emit.m_Stem = "x";
            start = Now();
            const std::string out = metagen::EmitFile(model, emit);
            bestEmit = std::min(bestEmit, (Now() - start) * 1000.0);
            if (out.empty() || lex.m_Tokens.empty())
            {
                std::printf("stage split: empty result for %s\n", input.c_str());
            }
        }
        lexMs.push_back(bestLex);
        parseMs.push_back(std::max(0.0, bestParse - bestLex));
        emitMs.push_back(bestEmit);
        totalMs.push_back(bestParse + bestEmit);
    }
    const double total = Sum(totalMs);
    std::printf
    (
        "stage split, %zu files, %.1f KB, one thread, in memory (best of %d per file):\n",
        inputs.size(),
        static_cast<double>(bytes) / 1024.0,
        SPLIT_REPEATS
    );
    std::printf("  stage   sum ms     share   median ms  p90 ms   max ms\n");
    const char* names[] = { "lex", "parse", "emit" };
    const std::vector<double>* stages[] = { &lexMs, &parseMs, &emitMs };
    for (int stage = 0; stage < 3; ++stage)
    {
        const std::vector<double>& values = *stages[stage];
        std::printf
        (
            "  %-6s %8.2f  %6.1f %%  %8.4f  %8.4f %8.4f\n",
            names[stage],
            Sum(values),
            100.0 * Sum(values) / total,
            Percentile(values, 0.5),
            Percentile(values, 0.9),
            Percentile(values, 1.0)
        );
    }
    std::printf
    (
        "  total  %8.2f ms: %.0f files/s, %.1f MB/s (lex + parse + emit, one thread)\n",
        total,
        1000.0 * static_cast<double>(inputs.size()) / total,
        static_cast<double>(bytes) / (1024.0 * 1024.0) / (total / 1000.0)
    );
}

// One full run of metagen::Run with `jobs` threads; returns milliseconds (best of SCALING_REPEATS).
// writes = true: empty output folder and no cache (everything is read, parsed, emitted and written).
// writes = false: outputs present and equal, no cache (everything is read, parsed, emitted and compared; nothing
// written): the CPU part without file creation.
double TimedRun(const fs::path& outputDirectory, const std::vector<std::string>& inputs, unsigned jobs, bool writes)
{
    metagen::RunOptions options;
    options.m_Inputs = inputs;
    options.m_OutputDirectory = (outputDirectory / "gen-scaling").string();
    options.m_Target = "bench";
    options.m_JobCount = jobs;
    options.m_UseCache = false;
    double best = 1e9;
    for (int repeat = 0; repeat < SCALING_REPEATS; ++repeat)
    {
        std::error_code ec;
        if (writes)
        {
            fs::remove_all(options.m_OutputDirectory, ec);
        }
        metagen::RunStats stats;
        const double start = Now();
        metagen::Run(options, stats);
        best = std::min(best, (Now() - start) * 1000.0);
    }
    return best;
}

void ThreadScaling(const fs::path& outputDirectory, const std::vector<std::string>& inputs)
{
    const unsigned hardware = std::max(1u, std::thread::hardware_concurrency());
    std::vector<unsigned> counts = { 1, 2, 4, 8, 16 };
    counts.erase
    (
        std::remove_if
        (
            counts.begin(),
            counts.end(),
            [&](unsigned n)
            {
                return n > hardware;
            }
        ),
        counts.end()
    );
    if (counts.back() != hardware)
    {
        counts.push_back(hardware);
    }
    TimedRun(outputDirectory, inputs, hardware, true); // outputs exist for the compare-only runs
    std::printf
    (
        "thread scaling, %zu files (best of %d; hardware threads %u):\n",
        inputs.size(),
        SCALING_REPEATS,
        hardware
    );
    std::printf("  threads  compare ms  files/s   speedup | write ms   files/s   speedup\n");
    const double compareOne = TimedRun(outputDirectory, inputs, 1, false);
    const double writeOne = TimedRun(outputDirectory, inputs, 1, true);
    for (unsigned jobs : counts)
    {
        const double compare = jobs == 1 ? compareOne : TimedRun(outputDirectory, inputs, jobs, false);
        const double write = jobs == 1 ? writeOne : TimedRun(outputDirectory, inputs, jobs, true);
        const double files = static_cast<double>(inputs.size());
        std::printf
        (
            "  %7u  %9.2f  %8.0f  %6.2fx | %8.2f  %8.0f  %6.2fx\n",
            jobs,
            compare,
            1000.0 * files / compare,
            compareOne / compare,
            write,
            1000.0 * files / write,
            writeOne / write
        );
    }
}

// Cache cases metagen can produce itself (the operating system's file cache cannot be emptied without admin rights).
void CacheCases(const fs::path& outputDirectory, const std::vector<std::string>& inputs)
{
    metagen::RunOptions options;
    options.m_Inputs = inputs;
    options.m_OutputDirectory = (outputDirectory / "gen-cache").string();
    options.m_Target = "bench";
    std::error_code ec;
    fs::remove_all(options.m_OutputDirectory, ec);
    auto timed = [&](const char* label)
    {
        metagen::RunStats stats;
        const double start = Now();
        metagen::Run(options, stats);
        const double ms = (Now() - start) * 1000.0;
        std::printf
        (
            "  %-44s %8.2f ms  hits %4u  parsed %4u  written %4u\n",
            label,
            ms,
            stats.m_CacheHits,
            stats.m_ParsedCount,
            stats.m_WrittenCount
        );
    };
    std::printf("cache cases, %zu files:\n", inputs.size());
    timed("cold: no cache, no outputs");
    timed("warm: size + time hit");
    for (const std::string& input : inputs)
    {
        fs::last_write_time(input, fs::last_write_time(input, ec) + std::chrono::seconds(1), ec);
    }
    timed("touched: time changed, content hash hit");
    timed("warm again (cache file rewritten)");
    fs::remove(fs::path(options.m_OutputDirectory) / "bench.metagen-cache", ec);
    timed("cache file deleted: parse + compare, no write");
    for (const fs::directory_entry& entry : fs::directory_iterator(options.m_OutputDirectory, ec))
    {
        if (entry.path().string().find("synthetic_1") != std::string::npos)
        {
            fs::remove(entry.path(), ec); // outputs of synthetic_1, synthetic_1x, synthetic_1xx: about 11 %
        }
    }
    timed("about 11 % of outputs deleted");
}

int Scaling(const fs::path& outputDirectory, int count, const char* zoneSummaryPath)
{
    const std::vector<std::string> inputs = WriteSynthetic(outputDirectory / "src", count);
    StageSplit(inputs);
    ThreadScaling(outputDirectory, inputs);
    CacheCases(outputDirectory, inputs);
#if defined(METAGEN_PROFILE)
    if (zoneSummaryPath)
    {
        // One cold run with every hardware thread, recorded per file and stage (zones in Driver.cpp, parse_*.cpp):
        // a per-zone table written here, and the timeline in Tracy when tracy-capture or the viewer is connected.
        profile::ProfilerLifetime profilerLifetime(true);
        profile::BeginZoneStatistics();
        TimedRun(outputDirectory, inputs, 0, true);
        const bool isWritten = profile::WriteZoneSummary(zoneSummaryPath);
        const u32 droppedZoneCount = profile::DroppedZoneCount();
        profile::EndZoneStatistics();
        std::printf
        (
            "zone summary %s: %s (dropped zones %u)\n",
            isWritten ? "written" : "NOT written",
            zoneSummaryPath,
            droppedZoneCount
        );
    }
#else
    if (zoneSummaryPath)
    {
        std::printf("zone summary not written: configure with -DMETAGEN_PROFILE=ON\n");
    }
#endif
    return 0;
}
// File creation alone, the way the driver writes (fopen "wb", fwrite, fclose), without metagen's work: how much of a
// cold run is the file system and whatever scans new files. `folders` spreads the files over that many
// subfolders (NTFS updates one directory index per create). Each round writes into a fresh folder; best of
// CREATE_REPEATS rounds.
double CreateFiles(const fs::path& root, int count, unsigned threads, const char* extension, size_t bytes, int folders)
{
    const std::string payload(bytes, 'x');
    double best = 1e9;
    for (int repeat = 0; repeat < CREATE_REPEATS; ++repeat)
    {
        const fs::path dir = root / ("round" + std::to_string(repeat));
        std::error_code ec;
        fs::remove_all(dir, ec);
        for (int folder = 0; folder < folders; ++folder)
        {
            fs::create_directories(dir / std::to_string(folder), ec);
        }
        std::atomic<int> next{ 0 };
        auto worker = [&]
        {
            for (int i = next++; i < count; i = next++)
            {
                const fs::path path = dir / std::to_string(i % folders) / ("f" + std::to_string(i) + extension);
                std::FILE* file = std::fopen(path.string().c_str(), "wb");
                if (file)
                {
                    std::fwrite(payload.data(), 1, payload.size(), file);
                    std::fclose(file);
                }
            }
        };
        const double start = Now();
        std::vector<std::thread> pool;
        for (unsigned t = 0; t < threads; ++t)
        {
            pool.emplace_back(worker);
        }
        for (std::thread& thread : pool)
        {
            thread.join();
        }
        best = std::min(best, (Now() - start) * 1000.0);
    }
    return best;
}

int CreateTable(const fs::path& root, int count)
{
    const unsigned hardware = std::max(1u, std::thread::hardware_concurrency());
    std::printf("file creation, %d files per round (best of %d), fopen + fwrite + fclose:\n", count, CREATE_REPEATS);
    std::printf("  %-9s %-6s %8s %8s %10s %11s\n", "extension", "bytes", "threads", "folders", "ms", "us per file");
    struct Case
    {
        const char* m_Extension;
        size_t m_Bytes;
        unsigned m_Threads;
        int m_Folders;
    };
    const Case cases[] = {
        { ".cpp", 3500, 1, 1 }, { ".cpp", 3500, 4, 1 },         { ".cpp", 3500, 8, 1 },  { ".cpp", 3500, hardware, 1 },
        { ".cpp", 3500, 8, 8 }, { ".cpp", 3500, hardware, 28 }, { ".cpp", 0, 1, 1 },     { ".cpp", 3500, 1, 1 },
        { ".dat", 3500, 1, 1 }, { ".txt", 3500, 1, 1 },         { ".cpp", 35000, 1, 1 }, { ".dat", 3500, 8, 1 },
    };
    for (const Case& c : cases)
    {
        const double ms = CreateFiles(root, count, c.m_Threads, c.m_Extension, c.m_Bytes, c.m_Folders);
        std::printf
        (
            "  %-9s %-6zu %8u %8d %10.1f %11.1f\n",
            c.m_Extension,
            c.m_Bytes,
            c.m_Threads,
            c.m_Folders,
            ms,
            1000.0 * ms / count
        );
    }
    return 0;
}

// Pre-scan cost over real headers (mostly untagged): HasHeaderTags (memchr for 'M', META_) against HasCommentTags
// (memchr for '[', //[[), best of PRESCAN_REPEATS passes over all files held in memory.
int Prescan(const std::vector<std::string>& inputs)
{
    std::vector<std::string> texts;
    size_t bytes = 0;
    for (const std::string& input : inputs)
    {
        texts.push_back(ReadFileContents(input));
        bytes += texts.back().size();
    }
    auto best = [&](bool (*scan)(std::string_view), int& hits)
    {
        double fastest = 1e9;
        for (int repeat = 0; repeat < PRESCAN_REPEATS; ++repeat)
        {
            hits = 0;
            const double start = Now();
            for (const std::string& text : texts)
            {
                hits += scan(text) ? 1 : 0;
            }
            fastest = std::min(fastest, (Now() - start) * 1000.0);
        }
        return fastest;
    };
    int metaHits = 0;
    int commentHits = 0;
    const double meta = best(metagen::HasHeaderTags, metaHits);
    const double comment = best(metagen::HasCommentTags, commentHits);
    std::printf
    (
        "pre-scan over %zu files, %.1f KB (best of %d):\n",
        texts.size(),
        static_cast<double>(bytes) / 1024.0,
        PRESCAN_REPEATS
    );
    std::printf
    (
        "  HasHeaderTags  (META_)  %8.3f ms  %.2f GB/s  %d files with a hit\n",
        meta,
        static_cast<double>(bytes) / (meta / 1000.0) / 1e9,
        metaHits
    );
    std::printf
    (
        "  HasCommentTags (//[[)   %8.3f ms  %.2f GB/s  %d files with a hit\n",
        comment,
        static_cast<double>(bytes) / (comment / 1000.0) / 1e9,
        commentHits
    );
    return 0;
}
}  // namespace

int main(int argc, char** argv)
{
    if (argc >= 3 && std::strcmp(argv[1], "--prescan") == 0)
    {
        std::vector<std::string> inputs;
        for (int i = 2; i < argc; ++i)
        {
            if (argv[i][0] != '@')
            {
                inputs.emplace_back(argv[i]);
                continue;
            }
            const std::string list = ReadFileContents(argv[i] + 1);  // one path per line
            size_t position = 0;
            while (position < list.size())
            {
                size_t end = list.find_first_of("\r\n", position);
                end = end == std::string::npos ? list.size() : end;
                if (end > position)
                {
                    inputs.push_back(list.substr(position, end - position));
                }
                position = end + 1;
            }
        }
        return Prescan(inputs);
    }
    if (argc >= 4 && std::strcmp(argv[1], "--create") == 0)
    {
        return CreateTable(argv[2], std::atoi(argv[3]));
    }
    if (argc >= 4 && std::strcmp(argv[1], "--synthetic") == 0)
    {
        const fs::path out = argv[2];
        const int count = std::atoi(argv[3]);
        return Bench(out, WriteSynthetic(out / "src", count));
    }
    if (argc >= 4 && std::strcmp(argv[1], "--scaling") == 0)
    {
        return Scaling(argv[2], std::atoi(argv[3]), argc >= 5 ? argv[4] : nullptr);
    }
    if (argc < 3)
    {
        std::printf("usage: metagen_bench <out-dir> <inputs...> [@response-file] | --synthetic <out-dir> <count>\n"
                    "       metagen_bench --scaling <out-dir> <count> [trace.json]\n");
        return 2;
    }
    std::vector<std::string> inputs;
    for (int i = 2; i < argc; ++i)
    {
        if (argv[i][0] == '@')
        {
            const std::string list = ReadFileContents(argv[i] + 1);
            size_t pos = 0;
            while (pos < list.size())
            {
                size_t end = list.find_first_of("\r\n", pos);
                if (end == std::string::npos)
                {
                    end = list.size();
                }
                if (end > pos)
                {
                    inputs.push_back(list.substr(pos, end - pos));
                }
                pos = end + 1;
            }
        }
        else
        {
            inputs.emplace_back(argv[i]);
        }
    }
    return Bench(argv[1], inputs);
}
