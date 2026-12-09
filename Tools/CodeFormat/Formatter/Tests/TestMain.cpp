// TestMain.cpp - golden tests (doctest; the golden folder is compiled in as CODEFORMAT_GOLDEN_DIR, and the environment
// variable CODEFORMAT_CORPUS lists more files or folders (separated by ;) for the incremental-lex check).
// Golden tests. For every Tests/golden/NAME.in.cpp:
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
#include "ConfigFile.h"

namespace fs = std::filesystem;

// Same definition as Source/Core/BasicTypes.h; codeformat is a standalone tool and does not depend on Source/Core.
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
            // exact names: "requires-brace-own-line" contains "brace-own-line" and must not switch it on
            const std::string list = "," + value + ",";
            for (std::size_t i = 0; i < codeformat::PassCount(); ++i)
            {
                options.*(codeformat::PassAt(i).m_EnabledFlag) =
                    list.find(std::string(",") + codeformat::PassAt(i).m_Name + ",") != std::string::npos;
            }
        }
        else if (key == "lines")
        {
            const std::size_t colon = value.find(':');
            options.ranges.push_back({ static_cast<codeformat::u32>(std::atoi(value.c_str())),
                                       static_cast<codeformat::u32>(std::atoi(value.c_str() + colon + 1)) });
        }
        else if (key == "nested_lists")
        {
            options.m_ExpandNestedLists = value == "true";
        }
        else if (key == "column_limit")
        {
            options.m_ColumnLimit = static_cast<codeformat::u32>(std::atoi(value.c_str()));
        }
        else if (key == "header")
        {
            options.m_IsHeaderFile = value == "true";
        }
        else if (key == "paren_min_args")
        {
            options.m_ParenOwnLineMinArguments = static_cast<codeformat::u32>(std::atoi(value.c_str()));
        }
        else if (key == "paren_mode")
        {
            options.m_ParenOwnLineMode = value == "Calls" ? codeformat::ParenOwnLineMode::CALLS
                                                             : codeformat::ParenOwnLineMode::CALLS_AND_DECLARATIONS;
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

TEST_CASE("CodeFormatYamlParser")
{
    codeformat::ParsedConfigFile parsed;
    std::string error;
    const std::string text =
        "# comments are ignored\n"
        "Version: 1\n"
        "ClangFormat: \".clang-format\" # and work after a scalar\n"
        "TrailingComma: true\n"
        "OneOperandPerLine: [ \"&&\", \"||\", \"+\" ]\n"
        "ExpandInitializer:\n"
        "  MinFields: 3\n"
        "  MatrixSize: 4\n";
    REQUIRE(codeformat::ParseConfigFile(text, parsed, error));
    CHECK_FALSE(parsed.m_UsesLegacyForm);
    REQUIRE(parsed.entries.size() == 6);
    CHECK(parsed.entries[0].value.kind == codeformat::ConfigValueKind::INTEGER);
    CHECK(parsed.entries[1].value.text == ".clang-format");
    CHECK(parsed.entries[2].value.kind == codeformat::ConfigValueKind::BOOLEAN);
    REQUIRE(parsed.entries[3].value.list.size() == 3);
    CHECK(parsed.entries[3].value.list[0] == "&&");
    CHECK(parsed.entries[4].key == "ExpandInitializer");
    CHECK(parsed.entries[4].childKey == "MinFields");
    CHECK(parsed.entries[5].childKey == "MatrixSize");
}

TEST_CASE("CodeFormatYamlParserErrors")
{
    struct BadInput
    {
        const char* text;
        const char* error;
    };
    // The whole message, line number and reason, so a wrong reason fails too.
    const BadInput inputs[] = {
        { "- bad\n", "line 1: expected `Key: value`" },
        { "Key: [ \"a\", ]\n", "line 1: flow list has a trailing comma" },
        { "Key: \"unterminated\n", "line 1: unterminated double-quoted string" },
        { "Key: a=b\n", "line 1: invalid bare scalar" },
        { "Key: a:\n", "line 1: invalid bare scalar" },
        { "Key: \"a\"b\"\n", "line 1: unexpected double quote in string" },
        { "Parent:\nKey: value\n", "line 1: expected an indented key after `Parent:`" },
        { "  Child: value\n", "line 1: nested keys need a root key" },
        { "Parent:\n\tChild: value\n", "line 2: tabs are not valid YAML indentation" },
        { "Parent:\n  Child:\n", "line 2: only one indented `Key: scalar` level is supported" },
        { "Key: value\n  Child: value\n", "line 2: nested keys need a root key" },
        { "TrailingComma: true\nTrailingComma: false\n", "line 2: duplicate key `TrailingComma`" },
        { "Parent:\n  A: 1\nOther: 2\nParent:\n  A: 1\n", "line 4: duplicate key `Parent`" },
        { "Parent:\n  A: 1\n  A: 2\n", "line 3: duplicate key `Parent.A`" },
        { "\xEF\xBB\xBF- bad\n", "line 1: expected `Key: value`" },
    };
    for (const BadInput& input : inputs)
    {
        codeformat::ParsedConfigFile parsed;
        std::string error;
        CHECK_FALSE(codeformat::ParseConfigFile(input.text, parsed, error));
        CHECK(error == input.error);
    }
}

TEST_CASE("CodeFormatYamlParserAccepts")
{
    codeformat::ParsedConfigFile parsed;
    std::string error;
    // A UTF-8 byte order mark, a tab that is only a separator, a Windows path and a '#' inside a word are all valid.
    const std::string text =
        "\xEF\xBB\xBFVersion:\t1\n"
        "ClangFormat: X:/dir/x/.clang-format\n"
        "Other: a#b # but this is a comment\n"
        "Quoted: \"tab\there\"\n";
    REQUIRE(codeformat::ParseConfigFile(text, parsed, error));
    CHECK_FALSE(parsed.m_UsesLegacyForm);
    REQUIRE(parsed.entries.size() == 4);
    CHECK(parsed.entries[0].key == "Version");
    CHECK(parsed.entries[0].value.kind == codeformat::ConfigValueKind::INTEGER);
    CHECK(parsed.entries[1].value.text == "X:/dir/x/.clang-format");
    CHECK(parsed.entries[2].value.text == "a#b");
}

TEST_CASE("CodeFormatLegacyConfigParser")
{
    codeformat::ParsedConfigFile parsed;
    std::string error;
    REQUIRE(codeformat::ParseConfigFile("# old file\npasses = paren-own-line\nmatrix_size = 4\n", parsed, error));
    CHECK(parsed.m_UsesLegacyForm);
    REQUIRE(parsed.entries.size() == 2);
    CHECK(parsed.entries[0].key == "passes");
    CHECK(parsed.entries[0].value.text == "paren-own-line");
}

// The old reader skipped lines without '=', accepted an empty value (`passes =` means no pass), cut at the first '#'
// without looking at quotes, and kept any key; the old form must still read all of that.
TEST_CASE("CodeFormatLegacyConfigParserLeniency")
{
    codeformat::ParsedConfigFile parsed;
    std::string error;
    REQUIRE(codeformat::ParseConfigFile("passes =\nstray words\nkey: value\nexpand_min_fields = 5 # \"note\n", parsed, error));
    CHECK(parsed.m_UsesLegacyForm);
    REQUIRE(parsed.entries.size() == 2);
    CHECK(parsed.entries[0].key == "passes");
    CHECK(parsed.entries[0].value.text.empty());
    CHECK(parsed.entries[0].line == 1);
    CHECK(parsed.entries[1].value.text == "5");

    // a stray word before the first `key = value` line does not make the file YAML
    // (with a byte order mark in front of the stray line, which must not hide it)
    REQUIRE(codeformat::ParseConfigFile("\xEF\xBB\xBF" "stray\npasses = trailing-comma\n", parsed, error));
    CHECK(parsed.m_UsesLegacyForm);
    REQUIRE(parsed.entries.size() == 1);
    CHECK(parsed.entries[0].key == "passes");
}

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

// The local query classifies every earlier row of a table to type one near its end; that must not take a stack frame
// per row.
TEST_CASE("RangeFormatNearTheEndOfALongTable")
{
    constexpr codeformat::u32 ROW_COUNT = 12000;
    std::string text = "int table[] = {\n";
    for (codeformat::u32 row = 0; row < ROW_COUNT; ++row)
    {
        text += "    { 1, 2 },\n";
    }
    text += "    { 3, 4 }\n};\n";
    codeformat::FormatOptions local;
    for (std::size_t p = 0; p < codeformat::PassCount(); ++p)
    {
        local.*(codeformat::PassAt(p).m_EnabledFlag) = std::string(codeformat::PassAt(p).m_Name) == "trailing-comma";
    }
    local.ranges.push_back({ ROW_COUNT, ROW_COUNT + 3 });
    codeformat::FormatOptions full = local;
    full.forceFullAnnotate = true;
    codeformat::Workspace work;
    const std::string expected = FormatText(text, full, work);
    REQUIRE(expected != text);
    CHECK(FormatText(text, local, work) == expected);
}

TEST_CASE("DocumentEditInFrontOfTheFirstToken")
{
    codeformat::Document marked;
    marked.SetText("\xEF\xBB\xBF" "namespace a {}\n");
    constexpr codeformat::u32 BYTE_ORDER_MARK_BYTES = 3;
    marked.ApplyEdit(BYTE_ORDER_MARK_BYTES, 0, "#define X 1\n");
    REQUIRE(marked.tokens.Count() > 0);
    CHECK(marked.tokens.m_Types[0] == codeformat::TokenType::PREPROCESSOR);
    codeformat::TokenTable fresh;
    codeformat::Tokenize(marked.text, fresh);
    CHECK(SameTokens(marked.tokens, fresh));

    codeformat::Document indented;
    indented.SetText("   int a;");
    indented.ApplyEdit(0, 0, "x ");
    codeformat::Tokenize(indented.text, fresh);
    CHECK(SameTokens(indented.tokens, fresh));
}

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

// KeepAuthorBreaks: the author's layout is recorded from the original text and put back into the formatted text.
// `joined` is what clang-format would make of `original`; restoring must give `original` back, and a second round
// (record from the restored text, restore into itself) must change nothing.
namespace
{
codeformat::FormatOptions KeepBreaksOptions()
{
    codeformat::FormatOptions options;
    options.m_KeepAuthorBreaks = true;
    options.m_OneOperandPerLine = { "&&", "||", "+" };
    return options;
}

std::string RestoreFrom(const std::string& original, const std::string& formatted)
{
    codeformat::AuthorBreaks breaks;
    codeformat::RecordAuthorBreaks(original, KeepBreaksOptions(), breaks);
    std::string out;
    return codeformat::RestoreAuthorBreaks(formatted, breaks, out) ? out : formatted;
}

void CheckRestored(const std::string& original, const std::string& joined)
{
    const std::string restored = RestoreFrom(original, joined);
    if (restored != original)
    {
        ShowDiff(original, restored);
    }
    CHECK(restored == original);
    CHECK(RestoreFrom(restored, restored) == restored);  // idempotent
}
}  // namespace

TEST_CASE("KeepAuthorBreaksOperatorChain")
{
    CheckRestored("void F()\n{\n    if (isBusy &&\n        isReady &&\n        isBlocked)\n    {\n    }\n}\n",
                  "void F()\n{\n    if (isBusy && isReady && isBlocked)\n    {\n    }\n}\n");
    CheckRestored("std::string Join()\n{\n    const std::string message = first +\n        second +\n        third;\n}\n",
                  "std::string Join()\n{\n    const std::string message = first + second + third;\n}\n");
    // A ranges pipeline: the `|` at the end of the line.
    CheckRestored("void F()\n{\n    for (int value : values |\n        std::views::filter(IsEven) |\n        std::views::take(3))\n    {\n    }\n}\n",
                  "void F()\n{\n    for (int value : values | std::views::filter(IsEven) | std::views::take(3))\n    {\n    }\n}\n");
}

TEST_CASE("KeepAuthorBreaksMethodChainAndTernary")
{
    CheckRestored("void F()\n{\n    auto x = Builder\n        .SetA(1)\n        .SetB(2)\n        .Build();\n}\n",
                  "void F()\n{\n    auto x = Builder.SetA(1).SetB(2).Build();\n}\n");
    CheckRestored("int F(bool a, bool b)\n{\n    return a ?\n        1 :\n        b ?\n        2 :\n        3;\n}\n",
                  "int F(bool a, bool b)\n{\n    return a ? 1 : b ? 2 : 3;\n}\n");
}

TEST_CASE("KeepAuthorBreaksNestedTernaryAndCallWithLambda")
{
    // Nested ternary written one arm per line with the `:` at the end of each line (the `?` stays in the middle).
    CheckRestored("int Sign(int value)\n{\n    return value < 0 ? -1 :\n        value == 0 ? 0 :\n        value < 10 ? 1 :\n        2;\n}\n",
                  "int Sign(int value)\n{\n    return value < 0 ? -1 : value == 0 ? 0 : value < 10 ? 1 : 2;\n}\n");
    // A call whose only argument is a one-line lambda stays one line, even when the formatter wrapped the call.
    CheckRestored("void F()\n{\n    Run(std::views::filter([](int item) { return item % 2 == 0; }));\n}\n",
                  "void F()\n{\n    Run(std::views::filter\n    (\n        [](int item)\n        {\n            return item % 2 == 0;\n        }\n    ));\n}\n");
}

TEST_CASE("KeepAuthorBreaksShortLambda")
{
    CheckRestored("void F()\n{\n    Call(std::views::filter([](int item) { return item % 2 == 0; }));\n}\n",
                  "void F()\n{\n    Call(std::views::filter([](int item)\n    {\n        return item % 2 == 0;\n    }));\n}\n");
}

TEST_CASE("KeepAuthorBreaksLeavesTheRestAlone")
{
    // Written on one line by the author: nothing is recorded as broken, so a formatter that splits it is not undone.
    const std::string joined = "void F()\n{\n    if (a && b)\n    {\n    }\n    const int x = a ? 1 : 2;\n    auto y = Builder.SetA(1).Build();\n}\n";
    const std::string split = "void F()\n{\n    if (a &&\n        b)\n    {\n    }\n    const int x = a ?\n        1 :\n        2;\n    auto y = Builder\n        .SetA(1)\n        .Build();\n}\n";
    CHECK(RestoreFrom(joined, split) == split);
    // Comments inside a chain: the construct is not recorded, so it is not touched.
    const std::string commented = "void F()\n{\n    if (a && // why\n        b && c)\n    {\n    }\n}\n";
    const std::string commentedJoined = "void F()\n{\n    if (a && b && c)\n    {\n    }\n}\n";
    CHECK(RestoreFrom(commented, commentedJoined) == commentedJoined);
    // The same tokens laid out two ways in the original: neither is kept.
    const std::string twice = "void F()\n{\n    if (a &&\n        b &&\n        c)\n    {\n    }\n    if (a && b && c)\n    {\n    }\n}\n";
    const std::string twiceJoined = "void F()\n{\n    if (a && b && c)\n    {\n    }\n    if (a && b && c)\n    {\n    }\n}\n";
    CHECK(RestoreFrom(twice, twiceJoined) == twiceJoined);
    // A string that looks like a chain is one token.
    CHECK(RestoreFrom("const char* s = \"a &&\\n b &&\\n c\";\n", "const char* s = \"a &&\\n b &&\\n c\";\n") == "const char* s = \"a &&\\n b &&\\n c\";\n");
}

// A recorded chain is restored only where the tokens around it match as well, not inside another statement
// that happens to hold the same tokens.
TEST_CASE("KeepAuthorBreaksSameTokensInOtherStatement")
{
    const std::string original = "void F()\n{\n    foo(a +\n        b, 1);\n    y = a + b;\n}\n";
    const std::string joined = "void F()\n{\n    foo(a + b, 1);\n    y = a + b;\n}\n";
    CHECK(RestoreFrom(original, joined) == original);
    // The other way round: the short statement is on one line in the original, and a chain with the same operands in
    // a call keeps whatever the formatter made of it.
    const std::string oneLine = "void F()\n{\n    y = a + b;\n    foo(a + b, 1);\n}\n";
    CHECK(RestoreFrom(oneLine, "void F()\n{\n    y = a + b;\n    foo(a +\n        b, 1);\n}\n") ==
          "void F()\n{\n    y = a + b;\n    foo(a +\n        b, 1);\n}\n");
}

// A lambda the author wrote as a block is not collapsed because a one-line lambda with the same tokens exists.
TEST_CASE("KeepAuthorBreaksLambdaBothLayouts")
{
    const std::string original =
        "void F()\n{\n    auto f = [](int x) { return x; };\n    auto g = [](int x)\n    {\n        return x;\n    };\n}\n";
    // The formatter made the first one a block as well: with two layouts of the same tokens neither is restored.
    const std::string formatted =
        "void F()\n{\n    auto f = [](int x)\n    {\n        return x;\n    };\n    auto g = [](int x)\n    {\n        return x;\n    };\n}\n";
    CHECK(RestoreFrom(original, formatted) == formatted);
    // Without the block twin the one-line lambda is still restored.
    const std::string only = "void F()\n{\n    auto f = [](int x) { return x; };\n}\n";
    CHECK(RestoreFrom(only, "void F()\n{\n    auto f = [](int x)\n    {\n        return x;\n    };\n}\n") == only);
}

// R8: a braced list of plain values keeps the line breaks the author wrote: rows, and a closing brace on its own line or after the last value.
TEST_CASE("KeepAuthorBreaksBracedLists")
{
    CheckRestored("const char* LEVEL_NAMES[] = { \"trace\", \"debug\",\n    \"info\", \"warn\" };\n",
                  "const char* LEVEL_NAMES[] = { \"trace\", \"debug\", \"info\", \"warn\" };\n");
    CheckRestored("constexpr f32 WEIGHTS[] = {\n    0.1f, 0.2f, 0.3f,\n    0.4f, 0.5f, 0.6f\n};\n",
                  "constexpr f32 WEIGHTS[] = { 0.1f, 0.2f, 0.3f, 0.4f, 0.5f, 0.6f };\n");
    // Inside a function the continuation lines are one indent deeper than the line that holds the `{`.
    CheckRestored("void F()\n{\n    const int values[] = { 1, 2,\n        3, 4 };\n}\n",
                  "void F()\n{\n    const int values[] = { 1, 2, 3, 4 };\n}\n");
    // A list the author wrote on one line stays as the formatter made it.
    const std::string oneLine = "const int a[] = { 1, 2, 3, 4 };\n";
    CHECK(RestoreFrom(oneLine, "const int a[] = {\n    1,\n    2,\n    3,\n    4,\n};\n") ==
          "const int a[] = {\n    1,\n    2,\n    3,\n    4,\n};\n");
    // The same values written two ways: neither is kept.
    const std::string twice = "const int a[] = { 1, 2,\n    3 };\nconst int a[] = { 1, 2, 3 };\n";
    const std::string twiceJoined = "const int a[] = { 1, 2, 3 };\nconst int a[] = { 1, 2, 3 };\n";
    CHECK(RestoreFrom(twice, twiceJoined) == twiceJoined);
    // The same values in two variables: only the one written over several lines gets its breaks back.
    CheckRestored("constexpr f32 A[] = { 1, 2, 3 };\nconstexpr f32 B[] = {\n    1, 2,\n    3\n};\n",
                  "constexpr f32 A[] = { 1, 2, 3 };\nconstexpr f32 B[] = { 1, 2, 3 };\n");
    // Lists with a nested list are not recorded as plain values.
    const std::string nested = "const int a[2][2] = { { 1, 2 },\n    { 3, 4 } };\n";
    const std::string nestedJoined = "const int a[2][2] = { { 1, 2 }, { 3, 4 } };\n";
    CHECK(RestoreFrom(nested, nestedJoined) == nestedJoined);
}

// DetectIndentUnit on its own: the lexer does not carry a string over a `\` line splice, so a golden cannot show N2.
TEST_CASE("DetectIndentUnitSkipsNonCode")
{
    const std::string code = "void F()\n{\n\tint x = 1;\n}\n";
    const auto unitAfter = [&](const std::string& prefix)
    {
        const std::string text = prefix + code;
        return codeformat::DetectIndentUnit(codeformat::SourceText{ text, "\n" });
    };
    CHECK(unitAfter("") == "\t");
    CHECK(unitAfter("  int spaces;\n") == "    ");  // the first indented code line decides
    CHECK(unitAfter("    *pointer = 1;\n") == "    ");  // a dereference statement is code
    CHECK(unitAfter("/*\n * starred comment line\n */\n") == "\t");
    // N2: a string continued with `\` in a directive; its `/*` opens no comment.
    CHECK(unitAfter("#define TEXT \"hello \\\n  /* world\"\n") == "\t");
    // N2 (review of 921b8b4): `"abc\\` + splice leaves one backslash that escapes the next line's first quote.
    CHECK(unitAfter("#define TEXT \"abc\\\\\n\" /* still in the string\"\n") == "\t");
    // N2 rest (review of 86ef1f4): a line that is only a splice passes the pending escape on, also with CRLF.
    CHECK(unitAfter("#define TEXT \"abc\\\\\n\\\n\" /* still in the string\"\n") == "\t");
    CHECK(unitAfter("#define TEXT \"abc\\\\\r\n\\\r\n\" /* still in the string\"\r\n") == "\t");
    // A `#` line inside a block comment that ends in `\` is not a directive: only the comment is skipped.
    CHECK(unitAfter("/*\n# x \\\n*/\n") == "\t");
    // R3, V2, , V3: continued directives, continued `//` comments and digit separators.
    CHECK(unitAfter("#define V \\\n  42\n") == "\t");
    CHECK(unitAfter("// note \\\n  more\n") == "\t");
    CHECK(unitAfter("int n = 1'000; /* open\n  more */\n") == "\t");
    CHECK(unitAfter("double g = .5'0; /* open\n  more */\n") == "\t");
    // Prefixed character literals stay literals, and a `/*` after them still opens a comment.
    CHECK(unitAfter("char c = L'x'; char d = u8'y'; /* open\n  more */\n") == "\t");
}

TEST_CASE("CodeFormatExcludeKey")
{
    codeformat::ParsedConfigFile parsed;
    std::string error;
    REQUIRE(codeformat::ParseConfigFile("Version: 1\nExclude: [ \"ThirdParty\", \"build\", \"Golden\", \"Malformed\" ]\n", parsed, error));
    REQUIRE(parsed.entries.size() == 2);
    CHECK(parsed.entries[1].key == "Exclude");
    CHECK(parsed.entries[1].value.kind == codeformat::ConfigValueKind::LIST);
    const std::vector<std::string>& excludes = parsed.entries[1].value.list;
    REQUIRE(excludes.size() == 4);
    CHECK(excludes[0] == "ThirdParty");
    CHECK(excludes[3] == "Malformed");
}

TEST_CASE("CodeFormatExcludeMatching")
{
    const std::vector<std::string> excludes = { "ThirdParty", "build", "Tests/Golden" };
    CHECK(codeformat::IsExcludedPath("ThirdParty/foo/bar.cpp", excludes));
    CHECK(codeformat::IsExcludedPath("Source/ThirdParty/bar.cpp", excludes));
    CHECK(codeformat::IsExcludedPath("Source\\build\\x.cpp", excludes));
    CHECK(codeformat::IsExcludedPath("Tools/Tests/Golden/a.in.cpp", excludes));
    CHECK_FALSE(codeformat::IsExcludedPath("Source/Render/Foo.cpp", excludes));
    CHECK_FALSE(codeformat::IsExcludedPath("Source/ThirdPartyX/Foo.cpp", excludes)); // whole segments only
    CHECK_FALSE(codeformat::IsExcludedPath("Tests/Render/Golden/a.cpp", excludes));  // multi-segment entry stays contiguous
    CHECK_FALSE(codeformat::IsExcludedPath("Source/Foo.cpp", {}));
}
