// Bench.cpp - times codeformat on a corpus. Usage: codeformat_bench <file-or-dir>... [--reps=N]
// Reports, per file and in total: full-file Format and range-mode Format (min / median of N repetitions, warm
// workspace, as an editor server would run it), plus the cost of Lex alone, and the parallel throughput over all files.
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#include "CodeFormat.h"
#include "ParallelFor.h"

namespace fs = std::filesystem;
using Clock = std::chrono::steady_clock;

namespace
{
struct Stats
{
    double minUs = 0;
    double medianUs = 0;
};

template <class Fn>
Stats Measure(int repeatCount, Fn&& fn)
{
    std::vector<double> samples;
    samples.reserve(static_cast<std::size_t>(repeatCount));
    for (int i = 0; i < repeatCount; ++i)
    {
        const auto t0 = Clock::now();
        fn();
        const auto t1 = Clock::now();
        samples.push_back(std::chrono::duration<double, std::micro>(t1 - t0).count());
    }
    std::sort(samples.begin(), samples.end());
    return { samples.front(), samples[samples.size() / 2] };
}

bool IsSource(const fs::path& p)
{
    const std::string e = p.extension().string();
    return e == ".cpp" || e == ".h" || e == ".hpp" || e == ".cc" || e == ".c" || e == ".inl";
}
}  // namespace

int main(int argc, char** argv)
{
    int reps = 200;
    bool verbose = false;
    std::vector<fs::path> files;
    for (int i = 1; i < argc; ++i)
    {
        const std::string arg = argv[i];
        if (arg == "--phases")
        {
            verbose = true;
        }
        else if (arg.rfind("--reps=", 0) == 0)
        {
            reps = std::atoi(arg.c_str() + 7);
        }
        else if (fs::is_directory(arg))
        {
            for (const auto& e : fs::recursive_directory_iterator(arg, fs::directory_options::skip_permission_denied))
            {
                if (e.is_regular_file() && IsSource(e.path()) && e.path().string().find("build") == std::string::npos)
                {
                    files.push_back(e.path());
                }
            }
        }
        else
        {
            files.push_back(arg);
        }
    }
    std::vector<std::string> texts;
    for (const fs::path& f : files)
    {
        std::ifstream stream(f, std::ios::binary);
        std::ostringstream b;
        b << stream.rdbuf();
        texts.push_back(b.str());
    }

    codeformat::FormatOptions full;
    codeformat::FormatOptions range;
    range.ranges.push_back({ 10, 12 });
    codeformat::Workspace work;
    std::string out;
    std::printf
    (
        "%-60s %8s %9s %9s %9s %9s %9s\n",
        "file",
        "bytes",
        "lex min",
        "full min",
        "full med",
        "range min",
        "range med"
    );
    double totalFullMed = 0;
    double totalBytes = 0;
    std::vector<double> perFileMedians;
    for (std::size_t i = 0; i < files.size(); ++i)
    {
        const std::string& t = texts[i];
        const Stats lex = Measure
        (
            reps,
            [&]
            {
                codeformat::Tokenize(t, work.tokens);
            }
        );
        const Stats ann = Measure
        (
            reps,
            [&]
            {
                codeformat::SourceText src{ t, "\n" };
                codeformat::Tokenize(t, work.tokens);
                codeformat::AnalyzeStructure(src, work.tokens, work.m_Structure, work);
            }
        );
        const Stats fm = Measure
        (
            reps,
            [&]
            {
                codeformat::Format(t, full, work, out);
            }
        );
        const Stats rm = Measure
        (
            reps,
            [&]
            {
                codeformat::Format(t, range, work, out);
            }
        );
        std::string name = files[i].string();
        if (name.size() > 60)
        {
            name = "..." + name.substr(name.size() - 57);
        }
        std::printf
        (
            "%-60s %8zu %7.1fus %7.1fus %7.1fus %7.1fus %7.1fus\n",
            name.c_str(),
            t.size(),
            lex.minUs,
            fm.minUs,
            fm.medianUs,
            rm.minUs,
            rm.medianUs
        );
        if (verbose)
        {
            std::printf("    lex %.1f us, lex+annotate %.1f us (min)\n", lex.minUs, ann.minUs);
        }
        totalFullMed += fm.medianUs;
        totalBytes += static_cast<double>(t.size());
        perFileMedians.push_back(fm.medianUs);
    }
    std::sort(perFileMedians.begin(), perFileMedians.end());
    if (!files.empty())
    {
        std::printf
        (
            "\n%zu files, %.0f KB total; median-of-medians full-file %.1f us; sum of full-file medians %.1f us "
            "(%.1f MB/s single thread)\n",
            files.size(),
            totalBytes / 1024.0,
            perFileMedians[perFileMedians.size() / 2],
            totalFullMed,
            totalBytes / totalFullMed
        );
    }

    // One-line edit in a large document (about 200 KB: corpus files concatenated), the on-type case.
    const bool hasText = std::any_of
    (
        texts.begin(),
        texts.end(),
        [](const std::string& text)
        {
            return !text.empty();
        }
    );
    if (hasText)  // empty files only: repeating them never reaches the size
    {
        std::string big;
        for (std::size_t i = 0; big.size() < 200 * 1024; i = (i + 1) % texts.size())
        {
            big += texts[i];
        }
        const std::size_t editAt = big.size() / 2;
        codeformat::FormatOptions oneLine;
        oneLine.ranges.push_back({ 1, 1 });
        {
            // find the line number of the edit to ask for exactly that line
            codeformat::u32 line = 1;
            for (std::size_t i = 0; i < editAt; ++i)
            {
                line += big[i] == '\n' ? 1 : 0;
            }
            oneLine.ranges[0] = { line, line };
        }
        codeformat::FormatOptions oneLineFull = oneLine;
        oneLineFull.forceFullAnnotate = true;
        codeformat::Workspace w;
        std::string result;
        const Stats statelessFull = Measure
        (
            reps,
            [&]
            {
                codeformat::Format(big, oneLineFull, w, result);
            }
        );
        const Stats statelessLocal = Measure
        (
            reps,
            [&]
            {
                codeformat::Format(big, oneLine, w, result);
            }
        );
        codeformat::Document doc;
        doc.SetText(big);
        codeformat::EditTable edits;
        bool grow = true;
        const Stats incremental = Measure
        (
            reps,
            [&]
            {
                // type a character, then ask for the edited line (the next rep deletes it again: size stays stable)
                if (grow)
                {
                    doc.ApplyEdit(static_cast<codeformat::u32>(editAt), 0, "x");
                }
                else
                {
                    doc.ApplyEdit(static_cast<codeformat::u32>(editAt), 1, "");
                }
                grow = !grow;
                doc.FormatRange(oneLine, w, edits);
            }
        );
        std::printf("\none-line edit in a %zu KB document (min / median):\n", big.size() / 1024);
        std::printf
        (
            "  stateless, full annotate (before)   %8.1f / %8.1f us\n",
            statelessFull.minUs,
            statelessFull.medianUs
        );
        std::printf
        (
            "  stateless, local query              %8.1f / %8.1f us\n",
            statelessLocal.minUs,
            statelessLocal.medianUs
        );
        std::printf
        (
            "  Document: Apply + FormatRange       %8.1f / %8.1f us\n",
            incremental.minUs,
            incremental.medianUs
        );
    }

    // Whole corpus in parallel, as `codeformat --check dir/*` would do (no file IO: texts are already in memory).
    for (const unsigned jobs : { 1u, 0u })
    {
        const unsigned workers = toolscommon::ResolveWorkerCount(jobs, files.size());
        std::vector<codeformat::Workspace> workspaces(workers);
        std::vector<std::string> outputs(workers);
        const Stats par = Measure
        (
            std::max(5, reps / 20),
            [&]
            {
                toolscommon::ParallelFor
                (
                    files.size(),
                    workers,
                    [&](std::size_t idx, unsigned w)
                    {
                        codeformat::Format(texts[idx], full, workspaces[w], outputs[w]);
                    }
                );
            }
        );
        std::printf("corpus with %u worker(s): min %.0f us, median %.0f us\n", workers, par.minUs, par.medianUs);
    }
    return 0;
}
