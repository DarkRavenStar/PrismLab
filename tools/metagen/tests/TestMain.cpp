// tools/metagen/tests/TestMain.cpp
// metagen tests: golden outputs, malformed inputs, fuzz-ish random inputs, driver (cache, write-if-changed, check).
//
// USAGE: metagen_tests <tests-dir> [--update]   (--update rewrites the golden .expected files; review the diff)
// Golden files: golden/<input>.<variant>.expected next to every golden/<input>. Malformed files: malformed/*, each
// with `// expect: <text>` lines that must all appear in the reported errors.
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <random>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <CppScan.h>

#include "Lexer.h"
#include "Metagen.h"

namespace fs = std::filesystem;

namespace
{
int g_FailureCount = 0;
int g_Checks = 0;

#define CHECK(cond, ...)                                                  \
    do                                                                    \
    {                                                                     \
        ++g_Checks;                                                       \
        if (!(cond))                                                      \
        {                                                                 \
            ++g_FailureCount;                                             \
            std::printf("FAIL %s:%d: %s\n  ", __FILE__, __LINE__, #cond); \
            std::printf(__VA_ARGS__);                                     \
            std::printf("\n");                                            \
        }                                                                 \
    } while (false)

std::string ReadFileContents(const fs::path& path)
{
    std::string text;
    std::FILE* file = std::fopen(path.string().c_str(), "rb");
    if (!file)
    {
        return text;
    }
    char buffer[4096];
    size_t got = 0;
    while ((got = std::fread(buffer, 1, sizeof(buffer), file)) > 0)
    {
        text.append(buffer, got);
    }
    std::fclose(file);
    return text;
}

void WriteFileContents(const fs::path& path, const std::string& text)
{
    std::FILE* file = std::fopen(path.string().c_str(), "wb");
    if (file)
    {
        std::fwrite(text.data(), 1, text.size(), file);
        std::fclose(file);
    }
}

metagen::FileModel Parse(const fs::path& path, const std::string& text)
{
    return path.extension() == ".meta" ? metagen::ParseTable(text) : metagen::ParseHeader(text);
}

void TestGolden(const fs::path& dir, bool update)
{
    for (const auto& entry : fs::directory_iterator(dir))
    {
        const fs::path input = entry.path();
        if (input.extension() == ".expected")
        {
            continue;
        }
        const std::string text = ReadFileContents(input);
        const metagen::FileModel model = Parse(input, text);
        CHECK
        (
            model.m_Diagnostics.empty(),
            "%s: unexpected error: %s (line %u)",
            input.filename().string().c_str(),
            model.m_Diagnostics.empty() ? "" : model.m_Diagnostics[0].m_Message.c_str(),
            model.m_Diagnostics.empty() ? 0u : model.m_Diagnostics[0].m_Line
        );
        for (metagen::RuntimeVariant variant : { metagen::RuntimeVariant::TABLE, metagen::RuntimeVariant::TEMPLATE })
        {
            metagen::EmitOptions options;
            options.m_Variant = variant;
            options.m_Target = "golden";
            options.m_IncludePath = input.filename().string();
            options.m_SourcePath = options.m_IncludePath;
            options.m_Stem = metagen::MakeIdentifier(input.stem().string());
            const std::string out = metagen::EmitFile(model, options);
            const fs::path expected =
                input.string() + (variant == metagen::RuntimeVariant::TABLE ? ".table.expected" : ".template.expected");
            if (update)
            {
                WriteFileContents(expected, out);
                continue;
            }
            const std::string want = ReadFileContents(expected);
            CHECK
            (
                out == want,
                "%s differs from %s (run with --update and review the diff)",
                input.filename().string().c_str(),
                expected.filename().string().c_str()
            );
        }
    }
}

// --components: the component rows of one file, the registry function and the natvis, each against its golden file.
void TestComponentGolden(const fs::path& dir, bool update)
{
    const fs::path input = dir / "entities_components.h";
    const metagen::FileModel model = metagen::ParseHeader(ReadFileContents(input));
    CHECK(model.m_Diagnostics.empty() && model.m_Types.size() == 5, "entities_components.h: types %zu", model.m_Types.size());
    if (model.m_Types.size() != 5)
    {
        return;
    }
    // Velocity, Frozen: component only. Health: component and reflected. Owner: macro marker. Settings: not a component.
    CHECK(metagen::IsComponentOnly(model.m_Types[0]) && metagen::IsComponentOnly(model.m_Types[1]), "component only");
    CHECK(metagen::IsComponent(model.m_Types[2]) && !metagen::IsComponentOnly(model.m_Types[2]), "Health");
    CHECK(metagen::IsComponentOnly(model.m_Types[3]), "Owner (META_STRUCT(component))");
    CHECK(!metagen::IsComponent(model.m_Types[4]), "Settings");
    // The naming rule: ...Component with data, ...Tag without; the golden types predate it, so each gets its warning.
    CHECK(metagen::ComponentSuffixWarning(model.m_Types[0]).find("name it VelocityComponent") != std::string::npos, "data suffix");
    CHECK(metagen::ComponentSuffixWarning(model.m_Types[1]).find("name it FrozenTag") != std::string::npos, "tag suffix");
    CHECK(metagen::ComponentSuffixWarning(model.m_Types[4]).empty(), "not a component: no warning");
    {
        metagen::TypeDeclaration renamed = model.m_Types[0];
        renamed.m_Name = "VelocityComponent";
        CHECK(metagen::ComponentSuffixWarning(renamed).empty(), "a suffixed component passes");
    }
    // The id is FNV-1a 32 of the qualified name: the same number core::Fnv1a32 gives for "sim::Velocity".
    CHECK(metagen::Fnv1a32("sim::Velocity") == 0xc7a27463u, "id");  // computed independently (Python)

    metagen::EmitOptions options;
    options.m_Variant = metagen::RuntimeVariant::TABLE;
    options.m_Target = "golden";
    options.m_IncludePath = "entities_components.h";
    options.m_SourcePath = options.m_IncludePath;
    options.m_Stem = "entities_components";
    options.m_EmitComponents = true;
    std::vector<metagen::ComponentName> names;
    for (const metagen::TypeDeclaration& type : model.m_Types)
    {
        if (metagen::IsComponent(type))
        {
            names.push_back({ type.QualifiedName(), metagen::Fnv1a32(type.QualifiedName()) });
        }
    }
    const std::pair<std::string, std::string> outputs[] = {
        { "entities_components.h.components.expected", metagen::EmitFile(model, options) },
        { "entities_components.registry.expected", metagen::EmitRegistry("golden", { "entities_components" }, true) },
        { "entities_components.natvis.expected", metagen::EmitComponentNatvis("golden", names) },
    };
    for (const auto& [name, out] : outputs)
    {
        if (update)
        {
            WriteFileContents(dir / name, out);
            continue;
        }
        CHECK(out == ReadFileContents(dir / name), "%s differs (run with --update and review the diff)", name.c_str());
    }
}

// --systems: the .systems.inl of one file and the registry function, against golden files; plus spot checks on the model.
void TestSystemGolden(const fs::path& dir, bool update)
{
    const fs::path input = dir / "entities_systems.cpp";
    const metagen::FileModel model = metagen::ParseHeader(ReadFileContents(input));
    CHECK(model.m_Diagnostics.empty(), "entities_systems.cpp: %s", model.m_Diagnostics.empty() ? "" : model.m_Diagnostics[0].m_Message.c_str());
    CHECK(model.m_Systems.size() == 6, "entities_systems.cpp: systems %zu", model.m_Systems.size());
    if (model.m_Systems.size() != 6)
    {
        return;
    }
    using metagen::SystemParamType;
    const metagen::SystemDeclaration& integrate = model.m_Systems[0];
    CHECK(integrate.QualifiedName() == "sim::IntegrateSystem", "anonymous namespace adds nothing: %s", integrate.QualifiedName().c_str());
    CHECK(integrate.m_Params.size() == 2 && integrate.m_Params[0].m_Type == SystemParamType::ENTITY, "Integrate: Entity first");
    CHECK(integrate.m_Params[0].m_TypeText == "entities::Entity<entities::Access<entities::Write<Position>, entities::Read<Velocity>>>", "type text: %s",
          integrate.m_Params[0].m_TypeText.c_str());
    CHECK(integrate.m_Params[1].m_Type == SystemParamType::SINGLETON && !integrate.m_Params[1].m_IsWrite, "const FixedTime& reads");
    const metagen::SystemDeclaration& sum = model.m_Systems[1];
    CHECK(sum.m_Params[0].m_Type == SystemParamType::QUERY && sum.m_Params[0].m_TypeText.find("const") == std::string::npos,
          "const Query& is a Query");
    CHECK(sum.m_Params[1].m_Type == SystemParamType::SINGLETON && sum.m_Params[1].m_IsWrite, "Totals& writes");
    CHECK(model.m_Systems[2].m_Params[0].m_Type == SystemParamType::CHUNK_COLUMNS, "ChunkColumns");
    const metagen::SystemDeclaration& spawn = model.m_Systems[3];
    CHECK(spawn.m_Params.size() == 3 && spawn.m_Params[0].m_Type == SystemParamType::WORLD_VIEW &&
              spawn.m_Params[1].m_Type == SystemParamType::COMMANDS && !spawn.m_Params[2].m_IsWrite,
          "WorldView, Commands, Totals const&");
    CHECK(model.m_Systems[4].m_Params[0].m_Type == SystemParamType::ARCHETYPE_VIEW, "ArchetypeView");
    CHECK(model.m_Systems[5].QualifiedName() == "tools::debug::TickSystem", "second namespace");

    metagen::EmitOptions options;
    options.m_Target = "golden";
    options.m_IncludePath = "entities_systems.cpp";
    options.m_SourcePath = options.m_IncludePath;
    options.m_Stem = "entities_systems";
    const std::pair<std::string, std::string> outputs[] = {
        { "entities_systems.systems.expected", metagen::EmitSystemsFile(model, options) },
        { "entities_systems.registry.expected", metagen::EmitRegistry("golden", {}, false, { "entities_systems" }) },
    };
    for (const auto& [name, out] : outputs)
    {
        if (update)
        {
            WriteFileContents(dir / name, out);
            continue;
        }
        CHECK(out == ReadFileContents(dir / name), "%s differs (run with --update and review the diff)", name.c_str());
    }
}

void TestGoldenModel(const fs::path& dir)
{
    // Spot checks on the parsed model, independent of the emitter's text.
    const metagen::FileModel model = metagen::ParseHeader(ReadFileContents(dir / "components.h"));
    CHECK(model.m_Types.size() == 4, "types: %zu", model.m_Types.size());
    if (model.m_Types.size() != 4)
    {
        return;
    }
    CHECK
    (
        model.m_Types[0].QualifiedName() == "geo::SocketType" && model.m_Types[0].m_Enumerators.size() == 3,
        "%s",
        model.m_Types[0].QualifiedName().c_str()
    );
    CHECK(model.m_Types[0].m_UnderlyingType == "u8", "%s", model.m_Types[0].m_UnderlyingType.c_str());
    const metagen::TypeDeclaration& type = model.m_Types[2];
    CHECK(type.QualifiedName() == "scene::nodes::Transform", "%s", type.QualifiedName().c_str());
    CHECK
    (
        type.m_Attributes.size() == 3 && type.m_Attributes[2].m_Key == "category" &&
            type.m_Attributes[2].m_Value == "\"Scene\"",
        "attrs"
    );
    // m_Scale m_Position m_Bounds m_Layer m_Weights m_Sockets m_Name m_CacheKey (m_UserData skipped)
    CHECK(type.m_Fields.size() == 8, "fields: %zu", type.m_Fields.size());
    if (type.m_Fields.size() == 8)
    {
        CHECK
        (
            type.m_Fields[0].m_Attributes.size() == 3 && type.m_Fields[0].m_Attributes[0].m_Key == "ui.drag",
            "m_Scale attrs"
        );
        CHECK
        (
            type.m_Fields[2].m_ContainerType == metagen::ContainerType::ARRAY &&
                type.m_Fields[2].m_Type == "geo::Vec3" && type.m_Fields[2].m_CountExpression == "2",
            "m_Bounds: %s [%s]",
            type.m_Fields[2].m_Type.c_str(),
            type.m_Fields[2].m_CountExpression.c_str()
        );
        CHECK
        (
            type.m_Fields[4].m_ContainerType == metagen::ContainerType::ARRAY &&
                type.m_Fields[4].m_CountExpression == "4",
            "m_Weights"
        );
        CHECK
        (
            type.m_Fields[5].m_ContainerType == metagen::ContainerType::VECTOR &&
                type.m_Fields[5].m_Type == "geo::SocketType",
            "m_Sockets"
        );
        CHECK(type.m_Fields[6].m_Type == "std::string", "m_Name: %s", type.m_Fields[6].m_Type.c_str());
        CHECK(type.m_Fields[7].m_Name == "m_CacheKey", "%s", type.m_Fields[7].m_Name.c_str());
    }
    CHECK
    (
        model.m_Types[3].QualifiedName() == "scene::nodes::Legacy" && model.m_Types[3].m_Enumerators.size() == 2,
        "Legacy"
    );

    const metagen::FileModel n = metagen::ParseTable(ReadFileContents(dir / "nodes.meta"));
    CHECK(n.m_Records.size() == 2, "records: %zu", n.m_Records.size());
    if (n.m_Records.size() == 2)
    {
        const metagen::RecordDeclaration& mix = n.m_Records[0];
        CHECK(mix.m_Type == "node" && mix.m_Name == "Mix" && mix.m_Entries.size() == 5, "Mix");
        CHECK
        (
            mix.m_Entries[1].m_Key == "inputs" && mix.m_Entries[1].m_Items.size() == 3 &&
                mix.m_Entries[1].m_Items[0].m_Key == "factor" && mix.m_Entries[1].m_Items[0].m_Text == "float" &&
                mix.m_Entries[1].m_Items[0].m_Default == "0.5",
            "Mix inputs"
        );
        CHECK
        (
            mix.m_Entries[3].m_Type == metagen::MetaValueType::STRING && mix.m_Entries[3].m_Text == "lerp(a, b, factor)",
            "hlsl"
        );
        CHECK(n.m_Records[1].m_Entries[3].m_Type == metagen::MetaValueType::OBJECT, "Clamp ui");
        CHECK
        (
            n.m_Records[1].m_Entries[4].m_Items.size() == 3 && n.m_Records[1].m_Entries[4].m_Items[1].m_Text == "-1",
            "tags"
        );
    }
}

void TestMalformed(const fs::path& dir)
{
    for (const auto& entry : fs::directory_iterator(dir))
    {
        const fs::path input = entry.path();
        const std::string text = ReadFileContents(input);
        const metagen::FileModel model = Parse(input, text);
        std::string all;
        for (const metagen::Diagnostic& d : model.m_Diagnostics)
        {
            all += d.m_Message + "\n";
        }
        CHECK(!model.m_Diagnostics.empty(), "%s: no error reported", input.filename().string().c_str());
        CHECK(model.m_Types.empty() || model.m_Diagnostics.size() > 0, "%s", input.filename().string().c_str());
        size_t pos = 0;
        int expects = 0;
        while ((pos = text.find("// expect: ", pos)) != std::string::npos)
        {
            pos += 11;
            const size_t end = text.find_first_of("\r\n", pos);
            const std::string want = text.substr(pos, end - pos);
            ++expects;
            CHECK
            (
                all.find(want) != std::string::npos,
                "%s: expected error containing '%s', got:\n%s",
                input.filename().string().c_str(),
                want.c_str(),
                all.c_str()
            );
        }
        CHECK(expects > 0, "%s has no // expect: line", input.filename().string().c_str());
        for (const metagen::Diagnostic& d : model.m_Diagnostics)
        {
            CHECK(d.m_Line > 0, "%s: error without a line: %s", input.filename().string().c_str(), d.m_Message.c_str());
        }
    }
}

// The scanning rules both lexers share (tools/common/CppScan.h): where each kind of element ends.
void TestSharedScanRules()
{
    auto scanQuoted = [](std::string_view text) { return toolscommon::ScanQuoted(text.data(), text.data() + text.size()); };
    const std::string_view escaped = "\"a\\\"b\" tail";
    toolscommon::ScanResult result = scanQuoted(escaped);
    CHECK(result.m_IsTerminated && result.m_End == escaped.data() + 6, "escaped quote: ends after the closing quote");
    const std::string_view openLiteral = "'x\ny";
    result = scanQuoted(openLiteral);
    CHECK(!result.m_IsTerminated && result.m_End == openLiteral.data() + 2, "a literal stops before its newline");

    const std::string_view raw = "\"d(a)\" b)d\" tail";
    result = toolscommon::ScanRawString(raw.data(), raw.data() + raw.size());
    CHECK(result.m_IsTerminated && result.m_End == raw.data() + 11, "raw string: the closing sequence needs its delimiter");
    const std::string_view openRaw = "\"d(never closed";
    result = toolscommon::ScanRawString(openRaw.data(), openRaw.data() + openRaw.size());
    CHECK(!result.m_IsTerminated && !result.m_IsMalformed && result.m_End == openRaw.data() + openRaw.size(), "unterminated raw string");
    const std::string_view badRaw = "\"0123456789abcdefg(x)0123456789abcdefg\"";
    result = toolscommon::ScanRawString(badRaw.data(), badRaw.data() + badRaw.size());
    CHECK(!result.m_IsTerminated && result.m_IsMalformed, "a delimiter over 16 characters is malformed");

    const std::string_view comment = " a * b */ tail";
    result = toolscommon::ScanBlockComment(comment.data(), comment.data() + comment.size());
    CHECK(result.m_IsTerminated && result.m_End == comment.data() + 9, "block comment ends after */");
    const std::string_view openComment = " a * b";
    result = toolscommon::ScanBlockComment(openComment.data(), openComment.data() + openComment.size());
    CHECK(!result.m_IsTerminated && result.m_End == openComment.data() + openComment.size(), "unterminated block comment");

    auto numberLength = [](std::string_view text) { return toolscommon::ScanNumber(text.data(), text.data() + text.size()) - text.data(); };
    CHECK(numberLength("0x1F;") == 4 && numberLength("1'000'000+1") == 9 && numberLength("1.5e+3f,") == 7, "number lengths");
    CHECK(numberLength("1'(") == 1, "a digit separator needs an identifier character after it");

    bool isRaw = false;
    CHECK(toolscommon::IsStringPrefix("u8", 2, isRaw) && !isRaw && toolscommon::IsStringPrefix("LR", 2, isRaw) && isRaw, "literal prefixes");
    CHECK(!toolscommon::IsStringPrefix("BAR", 3, isRaw) && !toolscommon::IsStringPrefix("x", 1, isRaw), "not a literal prefix");
    const std::string_view lines = "a\nb\n\nc";
    CHECK(toolscommon::CountNewlines(lines.data(), lines.data() + lines.size()) == 3, "newline count");
}

void TestScanner()
{
    CHECK(!metagen::HasHeaderTags("struct A { int m; };"), "no tag");
    CHECK(metagen::HasHeaderTags("META_STRUCT()"), "tag at start");
    CHECK(!metagen::HasHeaderTags("META"), "short");
    // A tag-like word inside comments and strings yields no type and no error.
    const metagen::FileModel m =
        metagen::ParseHeader("// META_STRUCT()\nconst char* s = \"META_ENUM()\";\n/* META_STRUCT() */\n");
    CHECK
    (
        m.m_Types.empty() && m.m_Diagnostics.empty(),
        "comments and strings: %zu types %zu errors",
        m.m_Types.size(),
        m.m_Diagnostics.size()
    );
    // Struct body with only functions: zero fields, no error.
    const metagen::FileModel f =
        metagen::ParseHeader("META_STRUCT()\nstruct A\n{\n    void F() {}\n    int G();\n};\n");
    CHECK(f.m_Diagnostics.empty() && f.m_Types.size() == 1 && f.m_Types[0].m_Fields.empty(), "functions only");
    // An Hlsl struct maps a C array of 2 to 4 scalars to the vector of that width, laid out like a constant buffer:
    // float4 at 0, uint at 16, uint3 at 20 (ends the row), float2 at 32; 40 bytes round up to 48.
    const metagen::FileModel v = metagen::ParseHeader(
        "//[[meta::struct[.Hlsl = true]]]\nstruct G\n{\n    float m_A[4];\n    unsigned m_B;\n    unsigned m_C[3];\n    float m_D[2];\n};\n"
    );
    CHECK(v.m_Diagnostics.empty() && v.m_Types.size() == 1, "hlsl vector arrays: %zu errors", v.m_Diagnostics.size());
    if (v.m_Types.size() == 1)
    {
        const metagen::TypeDeclaration& g = v.m_Types[0];
        CHECK(g.m_Fields.size() == 4 && g.m_Fields[0].m_HlslOffset == 0 && g.m_Fields[1].m_HlslOffset == 16, "array offsets a b");
        CHECK(g.m_Fields[2].m_HlslOffset == 20 && g.m_Fields[3].m_HlslOffset == 32 && g.m_HlslSize == 48, "array offsets c d size %u", g.m_HlslSize);
        const std::string& text = g.m_Attributes.back().m_Value;
        CHECK(text.find("float4 m_A;") != std::string::npos && text.find("uint3 m_C;") != std::string::npos && text.find("float2 m_D;") != std::string::npos, "vector type names");
    }
    // Hash: same bytes same hash; one byte differs: different hash; seed matters.
    const std::string a(1000, 'x');
    std::string b = a;
    b[999] = 'y';
    CHECK(metagen::HashBytes(a.data(), a.size(), 1) == metagen::HashBytes(a.data(), a.size(), 1), "hash stable");
    CHECK(metagen::HashBytes(a.data(), a.size(), 1) != metagen::HashBytes(b.data(), b.size(), 1), "hash tail");
    CHECK(metagen::HashBytes(a.data(), a.size(), 1) != metagen::HashBytes(a.data(), a.size(), 2), "hash seed");
    CHECK
    (
        metagen::MakeIdentifier("my-file.v2") == "my_file_v2" && metagen::MakeIdentifier("2d") == "_2d",
        "identifier"
    );
}

// Comment tags: `//[[...]]` lines, behind Tokenize's commentTags flag (ParseHeader turns the flag on when HasCommentTags).
void TestCommentTagLexer()
{
    CHECK(!metagen::HasCommentTags("// plain comment\nint a[4];\n"), "no tag: one '[' and no //[[");
    CHECK(metagen::HasCommentTags("struct A\n{\n    //[[meta::Property{ .Serialize = true }]]\n"), "tag found");
    CHECK(!metagen::HasCommentTags("x[[y]]"), "attribute-like brackets without //");

    const char* text = "//[[meta::Struct{}]]\n"
                       "struct A\n"
                       "{\n"
                       "    //[[meta::property[.Serialize = true, .DebugName = \"x\"]]]   \r\n"
                       "    int m_A; //[[not a tag: code before it]]\n"
                       "    // [[not a tag: space after //]]\n"
                       "    /* //[[not a tag: inside a block comment]] */\n"
                       "    const char* m_S = \"//[[not a tag: inside a string]]\";\n"
                       "};\n";
    const metagen::LexResult off = metagen::Tokenize(text, false);
    int offTags = 0;
    for (const metagen::Token& token : off.m_Tokens)
    {
        offTags += token.m_Type == metagen::TokenType::COMMENT_TAG ? 1 : 0;
    }
    CHECK(offTags == 0 && !off.m_ErrorMessage, "flag off: tags are comments (%d tags)", offTags);

    const metagen::LexResult on = metagen::Tokenize(text, false, true);
    std::vector<const metagen::Token*> tags;
    for (const metagen::Token& token : on.m_Tokens)
    {
        if (token.m_Type == metagen::TokenType::COMMENT_TAG)
        {
            tags.push_back(&token);
        }
    }
    CHECK
    (
        !on.m_ErrorMessage && tags.size() == 2,
        "flag on: two tags (%zu), error %s",
        tags.size(),
        on.m_ErrorMessage ? on.m_ErrorMessage : "none"
    );
    if (tags.size() == 2)
    {
        CHECK(tags[0]->m_Text == "meta::Struct{}" && tags[0]->m_Line == 1, "brace form text and line");
        CHECK
        (
            tags[1]->m_Text == "meta::property[.Serialize = true, .DebugName = \"x\"]" && tags[1]->m_Line == 4,
            "bracket form keeps its inner ] and drops trailing spaces and \\r"
        );
        CHECK(!tags[0]->Is("meta::Struct{}"), "a tag never matches a word");
    }
    // The tokens after the tags are the same as with the flag off (the parsers see the same code).
    CHECK(on.m_Tokens.size() == off.m_Tokens.size() + tags.size(), "only TAG tokens are added");

    const metagen::LexResult open = metagen::Tokenize("int a;\n//[[meta::Property{ .Serialize = true }\n", false, true);
    CHECK(open.m_ErrorMessage != nullptr && open.m_ErrorLine == 2, "unclosed tag is an error on its line");
}

// Only R, u8R, uR, UR and LR open a raw string. An identifier that merely ends in R (BAR"x") is an identifier followed
// by an ordinary string; it used to start a raw string and search the rest of the file for '('.
void TestRawStringPrefixes()
{
    const metagen::LexResult plain = metagen::Tokenize("int BAR\"x\"; int y;", false);
    CHECK(!plain.m_ErrorMessage, "BAR\"x\" lexes without error: %s", plain.m_ErrorMessage ? plain.m_ErrorMessage : "none");
    CHECK
    (
        plain.m_Tokens.size() > 2 && plain.m_Tokens[1].m_Type == metagen::TokenType::IDENTIFIER && plain.m_Tokens[1].m_Text == "BAR" &&
            plain.m_Tokens[2].m_Type == metagen::TokenType::STRING && plain.m_Tokens[2].m_Text == "\"x\"",
        "BAR is an identifier and \"x\" a string"
    );

    const char* const rawPrefixes[] = { "R", "u8R", "uR", "UR", "LR" };
    for (const char* prefix : rawPrefixes)
    {
        const std::string text = std::string("auto s = ") + prefix + "\"tag(a \"quoted\" )tag\";";
        const metagen::LexResult raw = metagen::Tokenize(text, false);
        bool isOneRawToken = false;
        for (const metagen::Token& token : raw.m_Tokens)
        {
            isOneRawToken = isOneRawToken || (token.m_Type == metagen::TokenType::STRING && token.m_Text == text.substr(9, text.size() - 10));
        }
        CHECK(!raw.m_ErrorMessage && isOneRawToken, "%s\"...\" is one raw string token", prefix);
    }
}

// The //[[meta::...]] tags end up as the same model as the macro tags, plus the type check for the generator.
void TestCommentTagModel(const fs::path& dir)
{
    const metagen::FileModel model = metagen::ParseHeader(ReadFileContents(dir / "comment_tags.h"));
    CHECK(model.m_Diagnostics.empty(), "comment_tags.h: %s", model.m_Diagnostics.empty() ? "" : model.m_Diagnostics[0].m_Message.c_str());
    CHECK(model.m_Types.size() == 4, "types: %zu", model.m_Types.size());
    if (model.m_Types.size() != 4)
    {
        return;
    }
    const metagen::TypeDeclaration& channel = model.m_Types[0];
    CHECK(channel.m_RecordType == metagen::DeclarationType::ENUM && channel.m_TagChecks.size() == 1, "enum tag");
    CHECK(channel.m_TagChecks[0].m_Type == "Enum" && channel.m_Enumerators.size() == 2, "enum check type");
    const metagen::TypeDeclaration& light = model.m_Types[1];
    CHECK(light.m_Namespace == "tagged" && light.m_Name == "Light", "struct name");
    CHECK(light.m_Attributes.size() == 2 && light.m_Attributes[1].m_Key == "DebugName", "struct designators");
    CHECK(light.m_Attributes[1].m_Value == "\"Light, with a comma\"", "a comma inside a string stays in the value");
    // m_UserData is skipped; the other seven members are reflected, in declaration order.
    CHECK(light.m_Fields.size() == 7, "fields: %zu", light.m_Fields.size());
    if (light.m_Fields.size() != 7)
    {
        return;
    }
    const metagen::FieldDeclaration& intensity = light.m_Fields[0];
    CHECK(intensity.m_Name == "m_Intensity" && intensity.m_Attributes.size() == 3, "one property per line adds up");
    CHECK(intensity.m_TagChecks.size() == 3 && intensity.m_TagChecks[2].m_Type == "Property", "one check per tag");
    CHECK(intensity.m_Attributes[1].m_Key == "Serialize" && intensity.m_Attributes[1].m_Value == "true", "designator");
    CHECK(light.m_Fields[1].m_Attributes.size() == 3 && light.m_Fields[1].m_TagChecks.size() == 1, "combined tag");
    CHECK(light.m_Fields[2].m_Attributes.empty() && light.m_Fields[2].m_TagChecks.size() == 1, "bare tag");
    CHECK(light.m_Fields[3].m_Attributes.size() == 1 && light.m_Fields[3].m_Attributes[0].m_Key == "transient", "Transient");
    CHECK(light.m_Fields[4].m_Name == "m_Alias" && light.m_Fields[4].m_Type == "float", "Type designator");
    // Hlsl struct: Vec3 at 0, float packs into the row (12), Vec3 starts a new row (16), uint 28, Mat4 on a row (32): 96 bytes.
    const metagen::TypeDeclaration& constants = model.m_Types[2];
    CHECK(constants.m_Name == "Constants" && constants.m_HlslSize == 96, "hlsl size %u", constants.m_HlslSize);
    CHECK(constants.m_Fields.size() == 5 && constants.m_Fields[1].m_HlslOffset == 12 && constants.m_Fields[2].m_HlslOffset == 16, "hlsl packing");
    CHECK(constants.m_Fields[3].m_HlslOffset == 28 && constants.m_Fields[4].m_HlslOffset == 32, "hlsl offsets after the vector");
    CHECK(constants.m_Attributes.back().m_Key == "HlslSource" && constants.m_Attributes.back().m_Value.find("float4x4 m_Transform;") != std::string::npos, "hlsl text");
    CHECK(model.m_Types[3].m_Name == "MacroBeside" && model.m_Types[3].m_Fields[0].m_Attributes[0].m_Key == "ui.drag", "macro form still works");

    // The generated file includes the structs and checks every tag.
    metagen::EmitOptions options;
    options.m_IncludePath = "comment_tags.h";
    options.m_Stem = "comment_tags";
    const std::string generated = metagen::EmitFile(model, options);
    CHECK(generated.find("#include <reflect/MetaTags.h>") != std::string::npos, "MetaTags.h included");
    CHECK(generated.find("meta::Property tag{};") != std::string::npos, "property check emitted");
    CHECK(generated.find("tag.DebugName = \"Test\";") != std::string::npos, "designator assigned");
}

// Random inputs: must terminate quickly and never crash, whatever they contain.
void TestFuzz(const fs::path& goldenDirectory)
{
    std::mt19937 rng(12345);
    std::vector<std::string> seeds = { ReadFileContents(goldenDirectory / "components.h"),
                                       ReadFileContents(goldenDirectory / "nodes.meta") };
    const char* const pieces[] = { "META_STRUCT(",
                                   "META_ENUM(",
                                   "META_PROPERTY(",
                                   "struct",
                                   "enum",
                                   "class",
                                   "{",
                                   "}",
                                   "(",
                                   ")",
                                   "[",
                                   "]",
                                   ";",
                                   ",",
                                   "=",
                                   ":",
                                   "::",
                                   "<",
                                   ">",
                                   "m_X",
                                   "f32",
                                   "std::vector<",
                                   "\"",
                                   "'",
                                   "/*",
                                   "*/",
                                   "//",
                                   "\n",
                                   "#if",
                                   "@node",
                                   "template",
                                   "namespace",
                                   " ",
                                   "R\"(" };
    const auto start = std::chrono::steady_clock::now();
    int emptyOutputs = 0; // every parsed model, even an erroneous one, still emits its file header
    constexpr int ITERATIONS = 3000;
    for (int i = 0; i < ITERATIONS; ++i)
    {
        std::string text;
        if (i % 3 == 0)
        {
            const int count = static_cast<int>(rng() % 200);
            for (int k = 0; k < count; ++k)
            {
                text += pieces[rng() % (sizeof(pieces) / sizeof(pieces[0]))];
                text += ' ';
            }
        }
        else
        {
            text = seeds[static_cast<size_t>(i) % seeds.size()];
            const int mutations = 1 + static_cast<int>(rng() % 8);
            for (int k = 0; k < mutations && !text.empty(); ++k)
            {
                const size_t at = rng() % text.size();
                switch (rng() % 4)
                {
                    case 0:
                        text.erase(at, 1 + rng() % 16);
                        break;
                    case 1:
                        text.insert(at, pieces[rng() % (sizeof(pieces) / sizeof(pieces[0]))]);
                        break;
                    case 2:
                        text[at] = static_cast<char>(rng() % 256);
                        break;
                    default:
                        text = text.substr(0, at);
                        break;
                }
            }
        }
        for (bool table : { false, true })
        {
            const metagen::FileModel model = table ? metagen::ParseTable(text) : metagen::ParseHeader(text);
            metagen::EmitOptions options;
            options.m_Stem = "fuzz";
            options.m_Target = "fuzz";
            emptyOutputs += metagen::EmitFile(model, options).empty() ? 1 : 0;
        }
    }
    const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
    CHECK(seconds < 30.0, "fuzz took %.1f s", seconds);
    CHECK(emptyOutputs == 0, "%d fuzz inputs emitted nothing", emptyOutputs);
    std::printf("fuzz: %d inputs x 2 parsers in %.0f ms\n", ITERATIONS, seconds * 1000.0);
}

void TestDriver(const fs::path& goldenDirectory)
{
    const fs::path root =
        fs::temp_directory_path() /
        ("metagen_tests_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    const fs::path src = root / "src";
    const fs::path out = root / "out";
    fs::create_directories(src);
    fs::copy_file(goldenDirectory / "components.h", src / "components.h");
    fs::copy_file(goldenDirectory / "nodes.meta", src / "nodes.meta");
    fs::copy_file(goldenDirectory / "empty.h", src / "empty.h");

    metagen::RunOptions options;
    options.m_Inputs = { (src / "components.h").string(), (src / "nodes.meta").string(), (src / "empty.h").string() };
    options.m_OutputDirectory = out.string();
    options.m_Target = "drv";
    options.m_IncludeRoot = src.string();
    options.m_Stamp = (out / "drv.stamp").string();
    options.m_Depfile = (out / "drv.d").string();

    metagen::RunStats cold;
    CHECK(metagen::Run(options, cold) == 0, "cold run failed");
    CHECK
    (
        cold.m_ParsedCount == 3 && cold.m_WrittenCount == 4,
        "cold: parsed %u written %u",
        cold.m_ParsedCount,
        cold.m_WrittenCount
    );
    CHECK
    (
        fs::exists(out / "components.meta.cpp") && fs::exists(out / "drv.registry.meta.cpp") &&
            fs::exists(out / "drv.stamp"),
        "outputs"
    );
    const std::string generated = ReadFileContents(out / "components.meta.cpp");
    CHECK(generated.find("#include \"components.h\"") != std::string::npos, "include relative to the include root");
    CHECK(ReadFileContents(out / "drv.d").find("components.h") != std::string::npos, "depfile lists inputs");

    metagen::RunStats warm;
    CHECK(metagen::Run(options, warm) == 0, "warm run failed");
    CHECK
    (
        warm.m_CacheHits == 3 && warm.m_ParsedCount == 0 && warm.m_WrittenCount == 0,
        "warm: hits %u parsed %u written %u",
        warm.m_CacheHits,
        warm.m_ParsedCount,
        warm.m_WrittenCount
    );

    // Touch without change: the content hash still hits; nothing written.
    fs::last_write_time(src / "components.h", fs::last_write_time(src / "components.h") + std::chrono::seconds(5));
    metagen::RunStats touched;
    CHECK
    (
        metagen::Run(options, touched) == 0 && touched.m_ParsedCount == 0 && touched.m_WrittenCount == 0 &&
            touched.m_CacheHits == 3,
        "touched: parsed %u written %u",
        touched.m_ParsedCount,
        touched.m_WrittenCount
    );

    // A comment change: parsed, but the output bytes are equal (no line numbers of fields... the type line moves).
    std::string text = ReadFileContents(src / "empty.h");
    WriteFileContents(src / "empty.h", text + "// trailing comment\n");
    metagen::RunStats edited;
    CHECK
    (
        metagen::Run(options, edited) == 0 && edited.m_ParsedCount == 1 && edited.m_WrittenCount == 0,
        "edit: parsed %u written %u",
        edited.m_ParsedCount,
        edited.m_WrittenCount
    );

    // A real change: exactly that output is rewritten; the registry stays (same file list).
    text = ReadFileContents(src / "components.h");
    const size_t at = text.find("f32 m_Z = 0.0f;");
    text.insert(at, "f32 m_W = 0.0f;\n    ");
    WriteFileContents(src / "components.h", text);
    CHECK
    (
        metagen::Run(options, edited) == 0 && edited.m_WrittenCount == 1,
        "change: written %u",
        edited.m_WrittenCount
    );
    CHECK(ReadFileContents(out / "components.meta.cpp").find("m_W") != std::string::npos, "new field generated");

    // --check: nothing stale now; then stale after another change, and nothing written by the check.
    metagen::RunOptions check = options;
    check.m_IsCheckOnly = true;
    metagen::RunStats checked;
    CHECK(metagen::Run(check, checked) == 0, "check on fresh outputs");
    WriteFileContents(src / "components.h", text + "META_ENUM()\nenum class Late : u8 { A, };\n");
    CHECK(metagen::Run(check, checked) == 1, "check on stale outputs");
    CHECK(ReadFileContents(out / "components.meta.cpp").find("Late") == std::string::npos, "check wrote nothing");

    // Errors: exit code 2, message with file and line, stamp not touched.
    WriteFileContents(src / "components.h", "META_STRUCT()\nstruct Bad { int* m_P; };\n");
    fs::remove(out / "drv.stamp");
    metagen::RunStats failed;
    CHECK(metagen::Run(options, failed) == 2 && failed.m_Errors == 1, "error run");
    CHECK(!fs::exists(out / "drv.stamp"), "stamp untouched on error");

    // Adding a file rewrites the registry.
    WriteFileContents(src / "components.h", "META_STRUCT()\nstruct Fine { int m_P; };\n");
    WriteFileContents(src / "extra.h", "#pragma once\n");
    options.m_Inputs.push_back((src / "extra.h").string());
    metagen::RunStats added;
    CHECK(metagen::Run(options, added) == 0, "add run");
    CHECK
    (
        ReadFileContents(out / "drv.registry.meta.cpp").find("MetaRegisterFile_drv_extra") != std::string::npos,
        "registry lists the new file"
    );

    // Two inputs with the same stem: both use their include path as the output name.
    fs::create_directories(src / "other");
    WriteFileContents(src / "other" / "extra.h", "#pragma once\n");
    options.m_Inputs.push_back((src / "other" / "extra.h").string());
    metagen::RunStats dup;
    CHECK(metagen::Run(options, dup) == 0, "same stems in two folders");
    CHECK(fs::exists(out / "extra.meta.cpp") && fs::exists(out / "other_extra.meta.cpp"), "include-path output names");
    CHECK
    (
        ReadFileContents(out / "drv.registry.meta.cpp").find("MetaRegisterFile_drv_other_extra") != std::string::npos,
        "registry uses them"
    );

    // The same input twice: a clear error.
    options.m_Inputs.push_back((src / "other" / "extra.h").string());
    CHECK(metagen::Run(options, dup) == 2, "an input listed twice must fail");

    // A deleted output is regenerated although the cache says the input did not change.
    options.m_Inputs.pop_back();
    fs::remove(out / "components.meta.cpp");
    metagen::RunStats regenerated;
    CHECK
    (
        metagen::Run(options, regenerated) == 0 && fs::exists(out / "components.meta.cpp"),
        "deleted output regenerated"
    );

    // Two headers of one target declaring the same qualified name: an error naming both places, also when the second
    // run takes both files from the cache (the names are cached with the entries).
    WriteFileContents(src / "other" / "extra.h", "META_STRUCT()\nstruct Fine { int m_Q; };\n");
    metagen::RunStats sameName;
    CHECK(metagen::Run(options, sameName) == 2 && sameName.m_Errors >= 1, "two types with one name: error run");
    metagen::RunStats sameNameCached;
    CHECK(metagen::Run(options, sameNameCached) == 2, "the duplicate is found from the cache too");
    WriteFileContents(src / "other" / "extra.h", "META_STRUCT()\nstruct Other { int m_Q; };\n");
    metagen::RunStats sameNameFixed;
    CHECK(metagen::Run(options, sameNameFixed) == 0, "renamed: the run succeeds");

    std::error_code ec;
    fs::remove_all(root, ec);
}
} // namespace

int main(int argc, char** argv)
{
    if (argc < 2)
    {
        std::printf("usage: metagen_tests <tests-dir> [--update]\n");
        return 2;
    }
    const fs::path dir = argv[1];
    const bool update = argc > 2 && std::strcmp(argv[2], "--update") == 0;
    TestSharedScanRules();
    TestScanner();
    TestCommentTagLexer();
    TestRawStringPrefixes();
    TestGolden(dir / "golden", update);
    TestComponentGolden(dir / "golden", update);
    TestSystemGolden(dir / "systems", update);
    TestGoldenModel(dir / "golden");
    TestCommentTagModel(dir / "golden");
    TestMalformed(dir / "malformed");
    TestFuzz(dir / "golden");
    TestDriver(dir / "golden");
    std::printf
    (
        "metagen_tests: %d checks, %d failures%s\n",
        g_Checks,
        g_FailureCount,
        update ? " (golden files updated)" : ""
    );
    // Not the count itself: a process exit code is taken modulo 256, so 256 failures would read as success.
    return g_FailureCount == 0 ? 0 : 1;
}
