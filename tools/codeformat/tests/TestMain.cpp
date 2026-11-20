// TestMain.cpp - golden tests (doctest; the golden folder is compiled in as CODEFORMAT_GOLDEN_DIR, and the environment
// variable CODEFORMAT_CORPUS lists more files or folders (separated by ;) for the incremental-lex check).
// Golden tests. For every tests/golden/NAME.in.cpp:
//   1. format with the options in NAME.args (optional; lines "passes a,b" and "lines A:B") and compare to NAME.out.cpp;
//   2. format NAME.out.cpp again: must change nothing (idempotence);
//   3. format every prefix of the input: must not crash or hang (robustness against broken code).
#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#include "CodeFormat.h"

namespace fs = std::filesystem;

// Same definition as engine/core/BasicTypes.h; codeformat is a standalone tool and does not depend on engine/core.
#ifndef MARK_UNUSED
#define MARK_UNUSED(x) static_cast<void>(x)
#endif

namespace
{
std::string ReadAll(const fs::path& path)
{
    std::ifstream stream(path, std::ios::binary);
    std::ostringstream buffer;
    buffer << stream.rdbuf();
    return buffer.str();
}

codeformat::FormatOptions LoadOptions(const fs::path& argsPath)
{
    codeformat::FormatOptions options;
    if (!fs::exists(argsPath))
    {
        return options;
    }
    std::ifstream stream(argsPath);
    std::string key;
    std::string value;
    while (stream >> key >> value)
    {
        if (key == "passes")
        {
            for (std::size_t i = 0; i < codeformat::PassCount(); ++i)
            {
                options.*(codeformat::PassAt(i).m_EnabledFlag) =
                    value.find(codeformat::PassAt(i).m_Name) != std::string::npos;
            }
        }
        else if (key == "lines")
        {
            const std::size_t colon = value.find(':');
            options.ranges.push_back({ static_cast<codeformat::u32>(std::atoi(value.c_str())),
                                       static_cast<codeformat::u32>(std::atoi(value.c_str() + colon + 1)) });
        }
    }
    return options;
}

std::string FormatText(const std::string& text, const codeformat::FormatOptions& options, codeformat::Workspace& work)
{
    std::string out;
    return codeformat::Format(text, options, work, out) ? out : text;
}

void ShowDiff(const std::string& want, const std::string& got)
{
    std::fprintf(stderr, "---- expected ----\n%s\n---- got ----\n%s\n------------------\n", want.c_str(), got.c_str());
}
}  // namespace

namespace
{
bool SameTokens(const codeformat::TokenTable& a, const codeformat::TokenTable& b)
{
    if (a.Count() != b.Count())
    {
        return false;
    }
    for (codeformat::u32 i = 0; i < a.Count(); ++i)
    {
        if (a.m_Types[i] != b.m_Types[i] || a.m_Offsets[i] != b.m_Offsets[i] || a.m_Lengths[i] != b.m_Lengths[i] ||
            a.m_Lines[i] != b.m_Lines[i] || a.m_EndLines[i] != b.m_EndLines[i])
        {
            return false;
        }
    }
    return true;
}

std::string ApplyEdits(const std::string& text, const codeformat::EditTable& edits)
{
    std::string out;
    std::size_t cursor = 0;
    for (codeformat::u32 e = 0; e < edits.Count(); ++e)
    {
        out.append(text, cursor, edits.offset[e] - cursor);
        out.append(edits.m_TextPool, edits.m_TextOffsets[e], edits.m_TextLengths[e]);
        cursor = edits.offset[e] + edits.m_RemoveLengths[e];
    }
    out.append(text, cursor, std::string::npos);
    return out;
}

// Local (range) queries must agree with the full annotation, and an edited Document must hold exactly the tokens a
// fresh lex would produce. Deterministic pseudo-random edits made of characters that change token structure.
int CheckIncremental(const std::string& name, const std::string& original)
{
    const char ALPHABET[] = "{}()[];,.=/*\"'#\n R<>:ab0 ";
    std::uint32_t seed = 12345;
    auto next = [&]()
    {
        seed = seed * 1664525u + 1013904223u;
        return seed >> 8;
    };
    int failures = 0;
    codeformat::Workspace work;
    codeformat::Document doc;
    doc.SetText(original);
    codeformat::Document quiet;
    quiet.SetText(original);
    codeformat::EditTable edits;
    const int rounds = original.size() > 200000 ? 40 : 150;
    for (int round = 0; round < rounds; ++round)
    {
        const codeformat::u32 offset = doc.text.empty() ? 0 : next() % static_cast<codeformat::u32>(doc.text.size());
        const codeformat::u32 remove = std::min<codeformat::u32>
        (
            next() % 4 == 0 ? next() % 6 : 0,
            static_cast<codeformat::u32>(doc.text.size()) - offset
        );
        std::string insert;
        for (codeformat::u32 n = next() % 4; n > 0; --n)
        {
            insert += ALPHABET[next() % (sizeof(ALPHABET) - 1)];
        }
        doc.ApplyEdit(offset, remove, insert);
        codeformat::TokenTable fresh;
        codeformat::Tokenize(doc.text, fresh);
        if (!SameTokens(doc.tokens, fresh))
        {
            std::fprintf
            (
                stderr,
                "FAIL incremental lex %s round %d (offset %u remove %u insert '%s')\n",
                name.c_str(),
                round,
                offset,
                remove,
                insert.c_str()
            );
            return 1;
        }
        if (round % 5 == 0)
        {
            // Local queries are compared on a copy that only receives harmless insertions (names, spaces, line
            // breaks), so its brackets stay balanced: on broken code the two implementations may differ legitimately.
            static const char BENIGN[] = "ab0 ,";
            std::string harmless;
            for (codeformat::u32 n = next() % 3; n > 0; --n)
            {
                harmless += BENIGN[next() % (sizeof(BENIGN) - 1)];
            }
            quiet.ApplyEdit
            (
                quiet.text.empty() ? 0 : next() % static_cast<codeformat::u32>(quiet.text.size()),
                0,
                harmless
            );
            const codeformat::u32 lines =
                quiet.tokens.Count() > 0 ? quiet.tokens.m_EndLines[quiet.tokens.Count() - 1] : 1;
            codeformat::FormatOptions local;
            for (std::size_t p = 0; p < codeformat::PassCount(); ++p)
            {
                local.*(codeformat::PassAt(p).m_EnabledFlag) =
                    true;  // every pass, the standard's layout passes included
            }
            const codeformat::u32 first = 1 + next() % lines;
            local.ranges.push_back({ first, first + next() % 40 });
            codeformat::FormatOptions full = local;
            full.forceFullAnnotate = true;
            std::string expected;
            if (!codeformat::Format(quiet.text, full, work, expected))
            {
                expected = quiet.text;
            }
            quiet.FormatRange(local, work, edits);
            if (ApplyEdits(quiet.text, edits) != expected)
            {
                std::fprintf
                (
                    stderr,
                    "FAIL local query %s round %d lines %u:%u\n",
                    name.c_str(),
                    round,
                    local.ranges[0].first,
                    local.ranges[0].last
                );
                ++failures;
            }
        }
    }
    return failures;
}
}  // namespace

int RunGoldenTests(const fs::path& dir, const std::vector<std::string>& corpusArguments)
{
    codeformat::Workspace work;
    int failures = 0;
    int cases = 0;
    std::vector<fs::path> inputs;
    for (const auto& entry : fs::directory_iterator(dir))
    {
        const std::string name = entry.path().filename().string();
        if (name.size() > 7 && name.compare(name.size() - 7, 7, ".in.cpp") == 0)
        {
            inputs.push_back(entry.path());
        }
    }
    for (const fs::path& input : inputs)
    {
        const std::string stem = input.filename().string().substr(0, input.filename().string().size() - 7);
        const std::string text = ReadAll(input);
        const std::string want = ReadAll(dir / (stem + ".out.cpp"));
        const codeformat::FormatOptions options = LoadOptions(dir / (stem + ".args"));
        ++cases;

        const std::string got = FormatText(text, options, work);
        if (got != want)
        {
            std::fprintf(stderr, "FAIL %s: output differs\n", stem.c_str());
            ShowDiff(want, got);
            ++failures;
            continue;
        }
        // Idempotence uses the same options but no range: a second full run on the output must be a no-op.
        codeformat::FormatOptions full = options;
        full.ranges.clear();
        if (options.ranges.empty() && FormatText(want, full, work) != want)
        {
            std::fprintf(stderr, "FAIL %s: not idempotent\n", stem.c_str());
            ShowDiff(want, FormatText(want, full, work));
            ++failures;
            continue;
        }
        for (std::size_t cut = 0; cut <= text.size(); ++cut)
        {
            MARK_UNUSED(FormatText(text.substr(0, cut), options, work));  // must simply not crash
        }
        std::printf("ok   %s\n", stem.c_str());
    }
    // Incremental lexing and local queries on every golden input plus any corpus files / folders given as more arguments.
    std::vector<fs::path> corpus = inputs;
    for (const std::string& argument : corpusArguments)
    {
        if (fs::is_directory(argument))
        {
            for (const auto& entry : fs::recursive_directory_iterator(argument))
            {
                const std::string ext = entry.path().extension().string();
                if (entry.is_regular_file() && (ext == ".cpp" || ext == ".h" || ext == ".hpp") &&
                    entry.path().string().find("build") == std::string::npos)
                {
                    corpus.push_back(entry.path());
                }
            }
        }
        else
        {
            corpus.push_back(argument);
        }
    }
    int incremental = 0;
    for (const fs::path& file : corpus)
    {
        incremental += CheckIncremental(file.filename().string(), ReadAll(file));
    }
    std::printf("%zu documents, incremental lex and local queries: %d failures\n", corpus.size(), incremental);
    failures += incremental;
    std::printf("%d cases, %d failures\n", cases, failures);
    return failures == 0 && cases > 0 ? 0 : 1;
}

TEST_CASE("GoldenIdempotenceAndIncrementalLex")
{
    std::vector<std::string> corpusArguments;
    if (const char* corpus = std::getenv("CODEFORMAT_CORPUS"))
    {
        std::string rest = corpus;
        while (!rest.empty())
        {
            const std::size_t separator = rest.find(';');
            corpusArguments.push_back(rest.substr(0, separator));
            rest = separator == std::string::npos ? std::string() : rest.substr(separator + 1);
        }
    }
    CHECK(RunGoldenTests(fs::path(CODEFORMAT_GOLDEN_DIR), corpusArguments) == 0);
}
