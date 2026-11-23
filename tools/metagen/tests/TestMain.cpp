// tools/metagen/tests/TestMain.cpp
// metagen tests: golden outputs, malformed inputs, fuzz-ish random inputs, driver (cache, write-if-changed, check).
//
// USAGE: metagen_tests [doctest options]   (doctest: -ltc lists the cases, -tc=<name> runs one)
// The tests folder is compiled in (METAGEN_TESTS_DIR). METAGEN_UPDATE_GOLDEN=1 in the environment rewrites the golden .expected
// files instead of comparing; review the git diff afterwards.
// Golden files: golden/<input>.<variant>.expected next to every golden/<input>. Malformed files: malformed/*, each
// with `// expect: <text>` lines that must all appear in the reported errors.
#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <random>
#include <set>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <CppScan.h>

#include "AccessCheck.h"
#include "Lexer.h"
#include "Metagen.h"

namespace fs = std::filesystem;

namespace
{
// A check with a printf-style message: failures are doctest failures (FAIL_CHECK keeps the test running).
#define CHECK_FMT(cond, ...)                                              \
    do                                                                    \
    {                                                                     \
        if (!(cond))                                                      \
        {                                                                 \
            char checkMessage[1024];                                      \
            std::snprintf(checkMessage, sizeof checkMessage, __VA_ARGS__); \
            FAIL_CHECK(#cond << ": " << checkMessage);                    \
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
        CHECK_FMT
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
            CHECK_FMT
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
    CHECK_FMT(model.m_Diagnostics.empty() && model.m_Types.size() == 5, "entities_components.h: types %zu", model.m_Types.size());
    if (model.m_Types.size() != 5)
    {
        return;
    }
    // Velocity, Frozen: marker only (a row, no reflection). Health: a component and reflected. OwnerSingleton: a
    // singleton, no row. Settings: not marked.
    CHECK_FMT(metagen::IsMarkerOnly(model.m_Types[0]) && metagen::IsMarkerOnly(model.m_Types[1]), "marker only");
    CHECK_FMT(model.m_Types[0].m_EntityCategory == "DATA" && model.m_Types[1].m_EntityCategory == "TAG", "categories");
    CHECK_FMT(metagen::IsComponent(model.m_Types[2]) && !metagen::IsMarkerOnly(model.m_Types[2]), "Health");
    CHECK_FMT(model.m_Types[3].m_EntityCategory == "SINGLETON" && !metagen::IsComponent(model.m_Types[3]) &&
              metagen::IsMarkerOnly(model.m_Types[3]),
          "OwnerSingleton");
    CHECK_FMT(!metagen::IsComponent(model.m_Types[4]) && model.m_Types[4].m_EntityCategory.empty(), "Settings");
    // The naming rule: the suffix names the marker; the golden types predate it, so each gets its warning.
    CHECK_FMT(metagen::ComponentSuffixWarning(model.m_Types[0]).find("name it VelocityComponent") != std::string::npos, "data suffix");
    CHECK_FMT(metagen::ComponentSuffixWarning(model.m_Types[1]).find("name it FrozenTag") != std::string::npos, "tag suffix");
    CHECK_FMT(metagen::ComponentSuffixWarning(model.m_Types[3]).empty(), "a suffixed singleton passes");
    CHECK_FMT(metagen::ComponentSuffixWarning(model.m_Types[4]).empty(), "not marked: no warning");
    {
        metagen::TypeDeclaration renamed = model.m_Types[0];
        renamed.m_Name = "VelocityComponent";
        CHECK_FMT(metagen::ComponentSuffixWarning(renamed).empty(), "a suffixed component passes");
    }
    // The id is FNV-1a 32 of the qualified name: the same number core::Fnv1a32 gives for "sim::Velocity".
    CHECK_FMT(metagen::Fnv1a32("sim::Velocity") == 0xc7a27463u, "id");  // computed independently (Python)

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
        { "entities_components.category.expected", metagen::EmitCategoryFile(model, options) },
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
        CHECK_FMT(out == ReadFileContents(dir / name), "%s differs (run with --update and review the diff)", name.c_str());
    }
}

// --lint-components: each rule once, the allowed forms, namespace matching, lint-ok and the exemption designator.
void TestComponentLint()
{
    const std::string header =
        "namespace game\n{\n"
        "ENTITIES_COMPONENT()\nstruct LightComponent\n{\n    float m_Intensity = 1.0f;\n};\n"
        "ENTITIES_COMPONENT(.CreationLintExempt = \"plain value of the DOD tables\")\nstruct LocalComponent\n{\n    float x = 0.0f;\n};\n"
        "}  // namespace game\n";
    const std::vector<metagen::MarkedType> marked = metagen::CollectMarkedTypes(metagen::ParseHeader(header));
    CHECK_FMT(marked.size() == 2 && marked[0].Qualified() == "game::LightComponent" && !marked[0].m_IsCreationLintExempt &&
              marked[1].m_IsCreationLintExempt,
          "marked types: %zu", marked.size());
    auto rules = [&](const std::string& text)
    {
        std::string out;
        for (const metagen::Diagnostic& d : metagen::LintComponentCreation(text, marked, { "CreateLight" }))
        {
            const size_t open = d.m_Message.rfind('[');
            out += std::to_string(d.m_Line) + ":" + d.m_Message.substr(open + 1, d.m_Message.size() - open - 2) + " ";
        }
        return out;
    };
    // Allowed: designated values handed to a creation call, also with a template argument list and a qualifier.
    const std::string allowed = "namespace game\n{\nvoid F(entities::Commands commands, entities::EntityHandle e)\n{\n"
                                "    commands.Add(e, LightComponent{ .m_Intensity = 2.0f });\n"
                                "    commands.Add<LightComponent>(e, LightComponent{});\n"
                                "    CreateLight(scene, game::LightComponent{ .m_Intensity = 3.0f });\n"
                                "    const LightComponent& read = view.Get<LightComponent>();\n"
                                "    std::vector<LightComponent> list;\n"
                                "    LocalComponent kept{ .x = 1.0f };\n"
                                "}\n}\n";
    CHECK_FMT(rules(allowed).empty(), "allowed forms: %s", rules(allowed).c_str());
    const std::string mistakes = "namespace game\n{\nvoid F(entities::Commands commands, entities::EntityHandle e)\n{\n"
                                 "    commands.Add(e, LightComponent{ 2.0f });\n"
                                 "    LightComponent light{ .m_Intensity = 1.0f };\n"
                                 "    auto made = LightComponent(1.0f);\n"
                                 "    Use(LightComponent{ .m_Intensity = 1.0f });\n"
                                 "    LightComponent skipped;  // lint-ok: the test needs a local\n"
                                 "    LocalComponent positional{ 1.0f };\n"
                                 "}\n}\n";
    CHECK_FMT(rules(mistakes) == "5:positional-braces 6:named-value 7:parenthesised 8:outside-creation 10:positional-braces ",
          "mistakes: %s", rules(mistakes).c_str());
    // Another namespace's type of the same name is not the marked one, unless the file uses game.
    const std::string other = "namespace tests\n{\nstruct LightComponent\n{\n    int m_Value = 0;\n};\n"
                              "void F() { LightComponent light{ 1 }; }\n}\n";
    CHECK_FMT(rules(other).empty(), "other namespace: %s", rules(other).c_str());
    const std::string usingGame = "using namespace game;\nvoid F() { LightComponent light; }\n";
    CHECK_FMT(rules(usingGame) == "2:named-value ", "using namespace: %s", rules(usingGame).c_str());
}

// --systems: the .systems.inl of one file and the registry function, against golden files; plus spot checks on the model.
void TestSystemGolden(const fs::path& dir, bool update)
{
    const fs::path input = dir / "entities_systems.cpp";
    const metagen::FileModel model = metagen::ParseHeader(ReadFileContents(input));
    CHECK_FMT(model.m_Diagnostics.empty(), "entities_systems.cpp: %s", model.m_Diagnostics.empty() ? "" : model.m_Diagnostics[0].m_Message.c_str());
    CHECK_FMT(model.m_Systems.size() == 8, "entities_systems.cpp: systems %zu", model.m_Systems.size());
    if (model.m_Systems.size() != 8)
    {
        return;
    }
    using metagen::SystemParamType;
    const metagen::SystemDeclaration& integrate = model.m_Systems[0];
    CHECK_FMT(integrate.QualifiedName() == "sim::IntegrateSystem", "anonymous namespace adds nothing: %s", integrate.QualifiedName().c_str());
    CHECK_FMT(integrate.m_Params.size() == 2 && integrate.m_Params[0].m_Type == SystemParamType::ENTITY, "Integrate: Entity first");
    CHECK_FMT(integrate.m_Params[0].m_TypeText == "entities::Entity<entities::Access<entities::Write<Position>, entities::Read<Velocity>>>", "type text: %s",
          integrate.m_Params[0].m_TypeText.c_str());
    CHECK_FMT(integrate.m_Params[1].m_Type == SystemParamType::SINGLETON && !integrate.m_Params[1].m_IsWrite, "const FixedTime& reads");
    const metagen::SystemDeclaration& sum = model.m_Systems[1];
    CHECK_FMT(sum.m_Params[0].m_Type == SystemParamType::QUERY && sum.m_Params[0].m_TypeText.find("const") == std::string::npos,
          "const Query& is a Query");
    CHECK_FMT(sum.m_Params[1].m_Type == SystemParamType::SINGLETON && sum.m_Params[1].m_IsWrite, "Totals& writes");
    CHECK_FMT(model.m_Systems[2].m_Params[0].m_Type == SystemParamType::CHUNK_COLUMNS, "ChunkColumns");
    const metagen::SystemDeclaration& spawn = model.m_Systems[3];
    CHECK_FMT(spawn.m_Params.size() == 3 && spawn.m_Params[0].m_Type == SystemParamType::WORLD_VIEW &&
              spawn.m_Params[1].m_Type == SystemParamType::COMMANDS && !spawn.m_Params[2].m_IsWrite,
          "WorldView, Commands, Totals const&");
    CHECK_FMT(model.m_Systems[4].m_Params[0].m_Type == SystemParamType::ARCHETYPE_VIEW, "ArchetypeView");
    const metagen::SystemDeclaration& drift = model.m_Systems[5];
    CHECK_FMT(drift.IsAccessStruct() && drift.m_AccessEntries.size() == 4, "DriftSystem: access struct, 4 entries");
    if (drift.m_AccessEntries.size() == 4)
    {
        CHECK_FMT(drift.m_AccessEntries[0].m_List == "Write" && drift.m_AccessEntries[0].m_Member == "Position", "Write first");
        CHECK_FMT(drift.m_AccessEntries[2].m_List == "Without" && drift.m_AccessEntries[2].m_Member.empty(), "a filter has no member");
        CHECK_FMT(drift.m_AccessEntries[3].m_List == "ReadSingleton" && drift.m_AccessEntries[3].m_Member == "Totals", "singleton last");
    }
    // The row system with every group: entries in ACCESS_LISTS order (Destroy first), the Opt lists and the staged lists
    // keep their member names, and Add / Remove / Destroy are entries but never query rows.
    const metagen::SystemDeclaration& reap = model.m_Systems[6];
    CHECK_FMT(reap.IsAccessStruct() && reap.m_AccessEntries.size() == 7, "ReapSystem: row struct, 7 entries (%zu)", reap.m_AccessEntries.size());
    if (reap.m_AccessEntries.size() == 7)
    {
        CHECK_FMT(reap.m_AccessEntries[0].m_List == "Destroy" && reap.m_AccessEntries[0].m_Type.empty(), ".Destroy is a flag entry");
        CHECK_FMT(reap.m_AccessEntries[2].m_List == "OptRead" && reap.m_AccessEntries[2].m_Member == "Label", "OptRead Label");
        CHECK_FMT(reap.m_AccessEntries[6].m_List == "Remove" && reap.m_AccessEntries[6].m_Member == "Frozen", "Remove Frozen");
    }
    CHECK_FMT(model.m_Systems[7].QualifiedName() == "tools::debug::TickSystem", "second namespace");

    metagen::EmitOptions options;
    options.m_Target = "golden";
    options.m_IncludePath = "entities_systems.cpp";
    options.m_SourcePath = options.m_IncludePath;
    options.m_Stem = "entities_systems";
    const std::pair<std::string, std::string> outputs[] = {
        { "entities_systems.systems.expected", metagen::EmitSystemsFile(model, options) },
        { "entities_systems.registry.expected", metagen::EmitRegistry("golden", {}, false, { "entities_systems" }) },
        { "entities_systems.access.expected", metagen::EmitAccessFile(model, options) },
    };
    for (const auto& [name, out] : outputs)
    {
        if (update)
        {
            WriteFileContents(dir / name, out);
            continue;
        }
        CHECK_FMT(out == ReadFileContents(dir / name), "%s differs (run with --update and review the diff)", name.c_str());
    }
}

void TestGoldenModel(const fs::path& dir)
{
    // Spot checks on the parsed model, independent of the emitter's text.
    const metagen::FileModel model = metagen::ParseHeader(ReadFileContents(dir / "components.h"));
    CHECK_FMT(model.m_Types.size() == 4, "types: %zu", model.m_Types.size());
    if (model.m_Types.size() != 4)
    {
        return;
    }
    CHECK_FMT
    (
        model.m_Types[0].QualifiedName() == "geo::SocketType" && model.m_Types[0].m_Enumerators.size() == 3,
        "%s",
        model.m_Types[0].QualifiedName().c_str()
    );
    CHECK_FMT(model.m_Types[0].m_UnderlyingType == "u8", "%s", model.m_Types[0].m_UnderlyingType.c_str());
    const metagen::TypeDeclaration& type = model.m_Types[2];
    CHECK_FMT(type.QualifiedName() == "scene::nodes::Transform", "%s", type.QualifiedName().c_str());
    CHECK_FMT
    (
        type.m_Attributes.size() == 3 && type.m_Attributes[2].m_Key == "category" &&
            type.m_Attributes[2].m_Value == "\"Scene\"",
        "attrs"
    );
    // m_Scale m_Position m_Bounds m_Layer m_Weights m_Sockets m_Name m_CacheKey (m_UserData skipped)
    CHECK_FMT(type.m_Fields.size() == 8, "fields: %zu", type.m_Fields.size());
    if (type.m_Fields.size() == 8)
    {
        CHECK_FMT
        (
            type.m_Fields[0].m_Attributes.size() == 3 && type.m_Fields[0].m_Attributes[0].m_Key == "ui.drag",
            "m_Scale attrs"
        );
        CHECK_FMT
        (
            type.m_Fields[2].m_ContainerType == metagen::ContainerType::ARRAY &&
                type.m_Fields[2].m_Type == "geo::Vec3" && type.m_Fields[2].m_CountExpression == "2",
            "m_Bounds: %s [%s]",
            type.m_Fields[2].m_Type.c_str(),
            type.m_Fields[2].m_CountExpression.c_str()
        );
        CHECK_FMT
        (
            type.m_Fields[4].m_ContainerType == metagen::ContainerType::ARRAY &&
                type.m_Fields[4].m_CountExpression == "4",
            "m_Weights"
        );
        CHECK_FMT
        (
            type.m_Fields[5].m_ContainerType == metagen::ContainerType::VECTOR &&
                type.m_Fields[5].m_Type == "geo::SocketType",
            "m_Sockets"
        );
        CHECK_FMT(type.m_Fields[6].m_Type == "std::string", "m_Name: %s", type.m_Fields[6].m_Type.c_str());
        CHECK_FMT(type.m_Fields[7].m_Name == "m_CacheKey", "%s", type.m_Fields[7].m_Name.c_str());
    }
    CHECK_FMT
    (
        model.m_Types[3].QualifiedName() == "scene::nodes::Legacy" && model.m_Types[3].m_Enumerators.size() == 2,
        "Legacy"
    );

    const metagen::FileModel n = metagen::ParseTable(ReadFileContents(dir / "nodes.meta"));
    CHECK_FMT(n.m_Records.size() == 2, "records: %zu", n.m_Records.size());
    if (n.m_Records.size() == 2)
    {
        const metagen::RecordDeclaration& mix = n.m_Records[0];
        CHECK_FMT(mix.m_Type == "node" && mix.m_Name == "Mix" && mix.m_Entries.size() == 5, "Mix");
        CHECK_FMT
        (
            mix.m_Entries[1].m_Key == "inputs" && mix.m_Entries[1].m_Items.size() == 3 &&
                mix.m_Entries[1].m_Items[0].m_Key == "factor" && mix.m_Entries[1].m_Items[0].m_Text == "float" &&
                mix.m_Entries[1].m_Items[0].m_Default == "0.5",
            "Mix inputs"
        );
        CHECK_FMT
        (
            mix.m_Entries[3].m_Type == metagen::MetaValueType::STRING && mix.m_Entries[3].m_Text == "lerp(a, b, factor)",
            "hlsl"
        );
        CHECK_FMT(n.m_Records[1].m_Entries[3].m_Type == metagen::MetaValueType::OBJECT, "Clamp ui");
        CHECK_FMT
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
        CHECK_FMT(!model.m_Diagnostics.empty(), "%s: no error reported", input.filename().string().c_str());
        CHECK_FMT(model.m_Types.empty() || model.m_Diagnostics.size() > 0, "%s", input.filename().string().c_str());
        size_t pos = 0;
        int expects = 0;
        while ((pos = text.find("// expect: ", pos)) != std::string::npos)
        {
            pos += 11;
            const size_t end = text.find_first_of("\r\n", pos);
            const std::string want = text.substr(pos, end - pos);
            ++expects;
            CHECK_FMT
            (
                all.find(want) != std::string::npos,
                "%s: expected error containing '%s', got:\n%s",
                input.filename().string().c_str(),
                want.c_str(),
                all.c_str()
            );
        }
        CHECK_FMT(expects > 0, "%s has no // expect: line", input.filename().string().c_str());
        for (const metagen::Diagnostic& d : model.m_Diagnostics)
        {
            CHECK_FMT(d.m_Line > 0, "%s: error without a line: %s", input.filename().string().c_str(), d.m_Message.c_str());
        }
    }
}

// The scanning rules both lexers share (tools/common/CppScan.h): where each kind of element ends.
void TestSharedScanRules()
{
    auto scanQuoted = [](std::string_view text) { return toolscommon::ScanQuoted(text.data(), text.data() + text.size()); };
    const std::string_view escaped = "\"a\\\"b\" tail";
    toolscommon::ScanResult result = scanQuoted(escaped);
    CHECK_FMT(result.m_IsTerminated && result.m_End == escaped.data() + 6, "escaped quote: ends after the closing quote");
    const std::string_view openLiteral = "'x\ny";
    result = scanQuoted(openLiteral);
    CHECK_FMT(!result.m_IsTerminated && result.m_End == openLiteral.data() + 2, "a literal stops before its newline");

    const std::string_view raw = "\"d(a)\" b)d\" tail";
    result = toolscommon::ScanRawString(raw.data(), raw.data() + raw.size());
    CHECK_FMT(result.m_IsTerminated && result.m_End == raw.data() + 11, "raw string: the closing sequence needs its delimiter");
    const std::string_view openRaw = "\"d(never closed";
    result = toolscommon::ScanRawString(openRaw.data(), openRaw.data() + openRaw.size());
    CHECK_FMT(!result.m_IsTerminated && !result.m_IsMalformed && result.m_End == openRaw.data() + openRaw.size(), "unterminated raw string");
    const std::string_view badRaw = "\"0123456789abcdefg(x)0123456789abcdefg\"";
    result = toolscommon::ScanRawString(badRaw.data(), badRaw.data() + badRaw.size());
    CHECK_FMT(!result.m_IsTerminated && result.m_IsMalformed, "a delimiter over 16 characters is malformed");

    const std::string_view comment = " a * b */ tail";
    result = toolscommon::ScanBlockComment(comment.data(), comment.data() + comment.size());
    CHECK_FMT(result.m_IsTerminated && result.m_End == comment.data() + 9, "block comment ends after */");
    const std::string_view openComment = " a * b";
    result = toolscommon::ScanBlockComment(openComment.data(), openComment.data() + openComment.size());
    CHECK_FMT(!result.m_IsTerminated && result.m_End == openComment.data() + openComment.size(), "unterminated block comment");

    auto numberLength = [](std::string_view text) { return toolscommon::ScanNumber(text.data(), text.data() + text.size()) - text.data(); };
    CHECK_FMT(numberLength("0x1F;") == 4 && numberLength("1'000'000+1") == 9 && numberLength("1.5e+3f,") == 7, "number lengths");
    CHECK_FMT(numberLength("1'(") == 1, "a digit separator needs an identifier character after it");

    bool isRaw = false;
    CHECK_FMT(toolscommon::IsStringPrefix("u8", 2, isRaw) && !isRaw && toolscommon::IsStringPrefix("LR", 2, isRaw) && isRaw, "literal prefixes");
    CHECK_FMT(!toolscommon::IsStringPrefix("BAR", 3, isRaw) && !toolscommon::IsStringPrefix("x", 1, isRaw), "not a literal prefix");
    const std::string_view lines = "a\nb\n\nc";
    CHECK_FMT(toolscommon::CountNewlines(lines.data(), lines.data() + lines.size()) == 3, "newline count");
}

void TestScanner()
{
    CHECK_FMT(!metagen::HasHeaderTags("struct A { int m; };"), "no tag");
    CHECK_FMT(metagen::HasHeaderTags("META_STRUCT()"), "tag at start");
    CHECK_FMT(!metagen::HasHeaderTags("META"), "short");
    // A tag-like word inside comments and strings yields no type and no error.
    const metagen::FileModel m =
        metagen::ParseHeader("// META_STRUCT()\nconst char* s = \"META_ENUM()\";\n/* META_STRUCT() */\n");
    CHECK_FMT
    (
        m.m_Types.empty() && m.m_Diagnostics.empty(),
        "comments and strings: %zu types %zu errors",
        m.m_Types.size(),
        m.m_Diagnostics.size()
    );
    // Struct body with only functions: zero fields, no error.
    const metagen::FileModel f =
        metagen::ParseHeader("META_STRUCT()\nstruct A\n{\n    void F() {}\n    int G();\n};\n");
    CHECK_FMT(f.m_Diagnostics.empty() && f.m_Types.size() == 1 && f.m_Types[0].m_Fields.empty(), "functions only");
    // An Hlsl struct maps a C array of 2 to 4 scalars to the vector of that width, laid out like a constant buffer:
    // float4 at 0, uint at 16, uint3 at 20 (ends the row), float2 at 32; 40 bytes round up to 48.
    const metagen::FileModel v = metagen::ParseHeader(
        "//[[meta::struct[.Hlsl = true]]]\nstruct G\n{\n    float m_A[4];\n    unsigned m_B;\n    unsigned m_C[3];\n    float m_D[2];\n};\n"
    );
    CHECK_FMT(v.m_Diagnostics.empty() && v.m_Types.size() == 1, "hlsl vector arrays: %zu errors", v.m_Diagnostics.size());
    if (v.m_Types.size() == 1)
    {
        const metagen::TypeDeclaration& g = v.m_Types[0];
        CHECK_FMT(g.m_Fields.size() == 4 && g.m_Fields[0].m_HlslOffset == 0 && g.m_Fields[1].m_HlslOffset == 16, "array offsets a b");
        CHECK_FMT(g.m_Fields[2].m_HlslOffset == 20 && g.m_Fields[3].m_HlslOffset == 32 && g.m_HlslSize == 48, "array offsets c d size %u", g.m_HlslSize);
        const std::string& text = g.m_Attributes.back().m_Value;
        CHECK_FMT(text.find("float4 m_A;") != std::string::npos && text.find("uint3 m_C;") != std::string::npos && text.find("float2 m_D;") != std::string::npos, "vector type names");
    }
    // .HlslStructured = true (an element of a StructuredBuffer): 4-byte packing without the 16-byte row rule and no round-up of the
    // size: five uints are 20 bytes (a constant buffer would be 32), and a float2 after a uint starts at 4, not at a new row.
    const metagen::FileModel structured = metagen::ParseHeader(
        "//[[meta::struct[.Hlsl = true, .HlslStructured = true]]]\n"
        "struct S\n"
        "{\n"
        "    unsigned m_A;\n"
        "    float m_B[3];\n"
        "    float m_C[2];\n"
        "};\n"
    );
    CHECK_FMT(structured.m_Diagnostics.empty() && structured.m_Types.size() == 1, "hlsl structured: %zu errors", structured.m_Diagnostics.size());
    if (structured.m_Types.size() == 1)
    {
        const metagen::TypeDeclaration& s = structured.m_Types[0];
        CHECK_FMT(s.m_Fields.size() == 3 && s.m_Fields[1].m_HlslOffset == 4 && s.m_Fields[2].m_HlslOffset == 16 && s.m_HlslSize == 24, "structured offsets, size %u", s.m_HlslSize);
    }
    // Hash: same bytes same hash; one byte differs: different hash; seed matters.
    const std::string a(1000, 'x');
    std::string b = a;
    b[999] = 'y';
    CHECK_FMT(metagen::HashBytes(a.data(), a.size(), 1) == metagen::HashBytes(a.data(), a.size(), 1), "hash stable");
    CHECK_FMT(metagen::HashBytes(a.data(), a.size(), 1) != metagen::HashBytes(b.data(), b.size(), 1), "hash tail");
    CHECK_FMT(metagen::HashBytes(a.data(), a.size(), 1) != metagen::HashBytes(a.data(), a.size(), 2), "hash seed");
    CHECK_FMT
    (
        metagen::MakeIdentifier("my-file.v2") == "my_file_v2" && metagen::MakeIdentifier("2d") == "_2d",
        "identifier"
    );
}

// Comment tags: `//[[...]]` lines, behind Tokenize's commentTags flag (ParseHeader turns the flag on when HasCommentTags).
void TestCommentTagLexer()
{
    CHECK_FMT(!metagen::HasCommentTags("// plain comment\nint a[4];\n"), "no tag: one '[' and no //[[");
    CHECK_FMT(metagen::HasCommentTags("struct A\n{\n    //[[meta::Property{ .Serialize = true }]]\n"), "tag found");
    CHECK_FMT(!metagen::HasCommentTags("x[[y]]"), "attribute-like brackets without //");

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
    CHECK_FMT(offTags == 0 && !off.m_ErrorMessage, "flag off: tags are comments (%d tags)", offTags);

    const metagen::LexResult on = metagen::Tokenize(text, false, true);
    std::vector<const metagen::Token*> tags;
    for (const metagen::Token& token : on.m_Tokens)
    {
        if (token.m_Type == metagen::TokenType::COMMENT_TAG)
        {
            tags.push_back(&token);
        }
    }
    CHECK_FMT
    (
        !on.m_ErrorMessage && tags.size() == 2,
        "flag on: two tags (%zu), error %s",
        tags.size(),
        on.m_ErrorMessage ? on.m_ErrorMessage : "none"
    );
    if (tags.size() == 2)
    {
        CHECK_FMT(tags[0]->m_Text == "meta::Struct{}" && tags[0]->m_Line == 1, "brace form text and line");
        CHECK_FMT
        (
            tags[1]->m_Text == "meta::property[.Serialize = true, .DebugName = \"x\"]" && tags[1]->m_Line == 4,
            "bracket form keeps its inner ] and drops trailing spaces and \\r"
        );
        CHECK_FMT(!tags[0]->Is("meta::Struct{}"), "a tag never matches a word");
    }
    // The tokens after the tags are the same as with the flag off (the parsers see the same code).
    CHECK_FMT(on.m_Tokens.size() == off.m_Tokens.size() + tags.size(), "only TAG tokens are added");

    const metagen::LexResult open = metagen::Tokenize("int a;\n//[[meta::Property{ .Serialize = true }\n", false, true);
    CHECK_FMT(open.m_ErrorMessage != nullptr && open.m_ErrorLine == 2, "unclosed tag is an error on its line");
}

// Only R, u8R, uR, UR and LR open a raw string. An identifier that merely ends in R (BAR"x") is an identifier followed
// by an ordinary string; it used to start a raw string and search the rest of the file for '('.
void TestRawStringPrefixes()
{
    const metagen::LexResult plain = metagen::Tokenize("int BAR\"x\"; int y;", false);
    CHECK_FMT(!plain.m_ErrorMessage, "BAR\"x\" lexes without error: %s", plain.m_ErrorMessage ? plain.m_ErrorMessage : "none");
    CHECK_FMT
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
        CHECK_FMT(!raw.m_ErrorMessage && isOneRawToken, "%s\"...\" is one raw string token", prefix);
    }
}

// The //[[meta::...]] tags end up as the same model as the macro tags, plus the type check for the generator.
void TestCommentTagModel(const fs::path& dir)
{
    const metagen::FileModel model = metagen::ParseHeader(ReadFileContents(dir / "comment_tags.h"));
    CHECK_FMT(model.m_Diagnostics.empty(), "comment_tags.h: %s", model.m_Diagnostics.empty() ? "" : model.m_Diagnostics[0].m_Message.c_str());
    CHECK_FMT(model.m_Types.size() == 4, "types: %zu", model.m_Types.size());
    if (model.m_Types.size() != 4)
    {
        return;
    }
    const metagen::TypeDeclaration& channel = model.m_Types[0];
    CHECK_FMT(channel.m_RecordType == metagen::DeclarationType::ENUM && channel.m_TagChecks.size() == 1, "enum tag");
    CHECK_FMT(channel.m_TagChecks[0].m_Type == "Enum" && channel.m_Enumerators.size() == 2, "enum check type");
    const metagen::TypeDeclaration& light = model.m_Types[1];
    CHECK_FMT(light.m_Namespace == "tagged" && light.m_Name == "Light", "struct name");
    CHECK_FMT(light.m_Attributes.size() == 2 && light.m_Attributes[1].m_Key == "DebugName", "struct designators");
    CHECK_FMT(light.m_Attributes[1].m_Value == "\"Light, with a comma\"", "a comma inside a string stays in the value");
    // m_UserData is skipped; the other seven members are reflected, in declaration order.
    CHECK_FMT(light.m_Fields.size() == 7, "fields: %zu", light.m_Fields.size());
    if (light.m_Fields.size() != 7)
    {
        return;
    }
    const metagen::FieldDeclaration& intensity = light.m_Fields[0];
    CHECK_FMT(intensity.m_Name == "m_Intensity" && intensity.m_Attributes.size() == 3, "one property per line adds up");
    CHECK_FMT(intensity.m_TagChecks.size() == 3 && intensity.m_TagChecks[2].m_Type == "Property", "one check per tag");
    CHECK_FMT(intensity.m_Attributes[1].m_Key == "Serialize" && intensity.m_Attributes[1].m_Value == "true", "designator");
    CHECK_FMT(light.m_Fields[1].m_Attributes.size() == 3 && light.m_Fields[1].m_TagChecks.size() == 1, "combined tag");
    CHECK_FMT(light.m_Fields[2].m_Attributes.empty() && light.m_Fields[2].m_TagChecks.size() == 1, "bare tag");
    CHECK_FMT(light.m_Fields[3].m_Attributes.size() == 1 && light.m_Fields[3].m_Attributes[0].m_Key == "transient", "Transient");
    CHECK_FMT(light.m_Fields[4].m_Name == "m_Alias" && light.m_Fields[4].m_Type == "float", "Type designator");
    // Hlsl struct: Vec3 at 0, float packs into the row (12), Vec3 starts a new row (16), uint 28, Mat4 on a row (32): 96 bytes.
    const metagen::TypeDeclaration& constants = model.m_Types[2];
    CHECK_FMT(constants.m_Name == "Constants" && constants.m_HlslSize == 96, "hlsl size %u", constants.m_HlslSize);
    CHECK_FMT(constants.m_Fields.size() == 5 && constants.m_Fields[1].m_HlslOffset == 12 && constants.m_Fields[2].m_HlslOffset == 16, "hlsl packing");
    CHECK_FMT(constants.m_Fields[3].m_HlslOffset == 28 && constants.m_Fields[4].m_HlslOffset == 32, "hlsl offsets after the vector");
    CHECK_FMT(constants.m_Attributes.back().m_Key == "HlslSource" && constants.m_Attributes.back().m_Value.find("float4x4 m_Transform;") != std::string::npos, "hlsl text");
    CHECK_FMT(model.m_Types[3].m_Name == "MacroBeside" && model.m_Types[3].m_Fields[0].m_Attributes[0].m_Key == "ui.drag", "macro form still works");

    // The generated file includes the structs and checks every tag.
    metagen::EmitOptions options;
    options.m_IncludePath = "comment_tags.h";
    options.m_Stem = "comment_tags";
    const std::string generated = metagen::EmitFile(model, options);
    CHECK_FMT(generated.find("#include <reflect/MetaTags.h>") != std::string::npos, "MetaTags.h included");
    CHECK_FMT(generated.find("meta::Property tag{};") != std::string::npos, "property check emitted");
    CHECK_FMT(generated.find("tag.DebugName = \"Test\";") != std::string::npos, "designator assigned");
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
    CHECK_FMT(seconds < 30.0, "fuzz took %.1f s", seconds);
    CHECK_FMT(emptyOutputs == 0, "%d fuzz inputs emitted nothing", emptyOutputs);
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
    CHECK_FMT(metagen::Run(options, cold) == 0, "cold run failed");
    CHECK_FMT
    (
        cold.m_ParsedCount == 3 && cold.m_WrittenCount == 4,
        "cold: parsed %u written %u",
        cold.m_ParsedCount,
        cold.m_WrittenCount
    );
    CHECK_FMT
    (
        fs::exists(out / "components.meta.cpp") && fs::exists(out / "drv.registry.meta.cpp") &&
            fs::exists(out / "drv.stamp"),
        "outputs"
    );
    const std::string generated = ReadFileContents(out / "components.meta.cpp");
    CHECK_FMT(generated.find("#include \"components.h\"") != std::string::npos, "include relative to the include root");
    CHECK_FMT(ReadFileContents(out / "drv.d").find("components.h") != std::string::npos, "depfile lists inputs");

    metagen::RunStats warm;
    CHECK_FMT(metagen::Run(options, warm) == 0, "warm run failed");
    CHECK_FMT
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
    CHECK_FMT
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
    CHECK_FMT
    (
        metagen::Run(options, edited) == 0 && edited.m_ParsedCount == 1 && edited.m_WrittenCount == 0,
        "edit: parsed %u written %u",
        edited.m_ParsedCount,
        edited.m_WrittenCount
    );

    // A real change: exactly that output is rewritten; the registry stays (same file list).
    text = ReadFileContents(src / "components.h");
    const size_t at = text.find("f32 z = 0.0f;");
    text.insert(at, "f32 w = 0.0f;\n    ");
    WriteFileContents(src / "components.h", text);
    CHECK_FMT
    (
        metagen::Run(options, edited) == 0 && edited.m_WrittenCount == 1,
        "change: written %u",
        edited.m_WrittenCount
    );
    CHECK_FMT(ReadFileContents(out / "components.meta.cpp").find("w") != std::string::npos, "new field generated");

    // --check: nothing stale now; then stale after another change, and nothing written by the check.
    metagen::RunOptions check = options;
    check.m_IsCheckOnly = true;
    metagen::RunStats checked;
    CHECK_FMT(metagen::Run(check, checked) == 0, "check on fresh outputs");
    WriteFileContents(src / "components.h", text + "META_ENUM()\nenum class Late : u8 { A, };\n");
    CHECK_FMT(metagen::Run(check, checked) == 1, "check on stale outputs");
    CHECK_FMT(ReadFileContents(out / "components.meta.cpp").find("Late") == std::string::npos, "check wrote nothing");

    // Errors: exit code 2, message with file and line, stamp not touched.
    WriteFileContents(src / "components.h", "META_STRUCT()\nstruct Bad { int* m_P; };\n");
    fs::remove(out / "drv.stamp");
    metagen::RunStats failed;
    CHECK_FMT(metagen::Run(options, failed) == 2 && failed.m_Errors == 1, "error run");
    CHECK_FMT(!fs::exists(out / "drv.stamp"), "stamp untouched on error");

    // Adding a file rewrites the registry.
    WriteFileContents(src / "components.h", "META_STRUCT()\nstruct Fine { int m_P; };\n");
    WriteFileContents(src / "extra.h", "#pragma once\n");
    options.m_Inputs.push_back((src / "extra.h").string());
    metagen::RunStats added;
    CHECK_FMT(metagen::Run(options, added) == 0, "add run");
    CHECK_FMT
    (
        ReadFileContents(out / "drv.registry.meta.cpp").find("MetaRegisterFile_drv_extra") != std::string::npos,
        "registry lists the new file"
    );

    // Two inputs with the same stem: both use their include path as the output name.
    fs::create_directories(src / "other");
    WriteFileContents(src / "other" / "extra.h", "#pragma once\n");
    options.m_Inputs.push_back((src / "other" / "extra.h").string());
    metagen::RunStats dup;
    CHECK_FMT(metagen::Run(options, dup) == 0, "same stems in two folders");
    CHECK_FMT(fs::exists(out / "extra.meta.cpp") && fs::exists(out / "other_extra.meta.cpp"), "include-path output names");
    CHECK_FMT
    (
        ReadFileContents(out / "drv.registry.meta.cpp").find("MetaRegisterFile_drv_other_extra") != std::string::npos,
        "registry uses them"
    );

    // The same input twice: a clear error.
    options.m_Inputs.push_back((src / "other" / "extra.h").string());
    CHECK_FMT(metagen::Run(options, dup) == 2, "an input listed twice must fail");

    // A deleted output is regenerated although the cache says the input did not change.
    options.m_Inputs.pop_back();
    fs::remove(out / "components.meta.cpp");
    metagen::RunStats regenerated;
    CHECK_FMT
    (
        metagen::Run(options, regenerated) == 0 && fs::exists(out / "components.meta.cpp"),
        "deleted output regenerated"
    );

    // Two headers of one target declaring the same qualified name: an error naming both places, also when the second
    // run takes both files from the cache (the names are cached with the entries).
    WriteFileContents(src / "other" / "extra.h", "META_STRUCT()\nstruct Fine { int m_Q; };\n");
    metagen::RunStats sameName;
    CHECK_FMT(metagen::Run(options, sameName) == 2 && sameName.m_Errors >= 1, "two types with one name: error run");
    metagen::RunStats sameNameCached;
    CHECK_FMT(metagen::Run(options, sameNameCached) == 2, "the duplicate is found from the cache too");
    WriteFileContents(src / "other" / "extra.h", "META_STRUCT()\nstruct Other { int m_Q; };\n");
    metagen::RunStats sameNameFixed;
    CHECK_FMT(metagen::Run(options, sameNameFixed) == 0, "renamed: the run succeeds");

    std::error_code ec;
    fs::remove_all(root, ec);
}
// ---- checks across systems (AccessCheck.h)

// One access-struct system as a tagged function: `AccessSystem("MoveSystem", ".Write = { PositionComponent }")`. The lists fill
// the access table; the body is empty because the tests only parse it.
std::string AccessSystem(const std::string& name, const std::string& designators)
{
    return "//[[meta::system[.AccessStruct = true, " + designators + "]]]\nvoid " + name + "(const " + name + "Row& row)\n{\n}\n\n";
}

// A system that only touches singletons still iterates chunks, so the parser wants one component list: Read ClockComponent.
std::string SingletonSystem(const std::string& name, const std::string& designators)
{
    return AccessSystem(name, ".Read = { ClockComponent }, " + designators);
}

// Parses `source` (systems in namespace sim) and runs the checks over it; returns the formatted lines, one per finding.
// `known` = the components of the target, nullptr = not known (no unknown-component check).
std::vector<std::string> CheckSystems(const std::string& source, const std::set<std::string>* known = nullptr)
{
    const metagen::FileModel model = metagen::ParseHeader("namespace sim\n{\n" + source + "}\n");
    CHECK_FMT(
        model.m_Diagnostics.empty(),
        "access fixture does not parse: %s",
        model.m_Diagnostics.empty() ? "" : model.m_Diagnostics[0].m_Message.c_str()
    );
    std::vector<metagen::SystemAccess> tables;
    for (const metagen::SystemDeclaration& system : model.m_Systems)
    {
        tables.push_back(metagen::BuildSystemAccess(system, "systems.cpp", known));
    }
    std::vector<std::string> lines;
    for (const metagen::Diag& diag : metagen::CheckAccess(tables))
    {
        lines.push_back(metagen::FormatDiag(diag));
    }
    return lines;
}

// True when there is exactly one line and it holds `code` and `text`.
bool IsSingleFinding(const std::vector<std::string>& lines, const char* code, const char* text)
{
    return lines.size() == 1 && lines[0].find(code) != std::string::npos && lines[0].find(text) != std::string::npos;
}

void TestAccessDiagnosticFormat()
{
    const metagen::Diag error{
        .m_Severity = metagen::Severity::ERR,
        .m_Code = "PL0001",
        .m_Path = "a.cpp",
        .m_Line = 12,
        .m_Message = "text",
    };
    CHECK_FMT(metagen::FormatDiag(error) == "a.cpp(12): error PL0001: text", "error line: %s", metagen::FormatDiag(error).c_str());
    metagen::Diag warning = error;
    warning.m_Severity = metagen::Severity::WARNING;
    warning.m_Code = "PL0101";
    CHECK_FMT(
        metagen::FormatDiag(warning) == "a.cpp(12): warning PL0101: text", "warning line: %s", metagen::FormatDiag(warning).c_str()
    );
    CHECK_FMT(metagen::HasError({ error, warning }) && !metagen::HasError({ warning }) && !metagen::HasError({}), "HasError");
}

// True when any formatted line is an error.
bool HasErrorLine(const std::vector<std::string>& lines)
{
    for (const std::string& line : lines)
    {
        if (line.find(": error ") != std::string::npos)
        {
            return true;
        }
    }
    return false;
}

// PL0005: a write and a read of one component in one stage with no order run in registration order, which nothing says out loud.
void TestAccessReadWriteUnordered()
{
    const std::string move = AccessSystem("MoveSystem", ".Stage = STAGE_SIMULATE, .Write = { PositionComponent }");
    const std::string show = AccessSystem("ShowSystem", ".Stage = STAGE_SIMULATE, .Read = { PositionComponent }");
    // Both registration orders: the reader may come first or second.
    for (const std::string& source : { move + show, show + move })
    {
        const std::vector<std::string> lines = CheckSystems(source);
        CHECK_FMT(
            IsSingleFinding(lines, "warning PL0005", "writes component 'PositionComponent' that 'sim::ShowSystem"),
            "unordered write and read: %zu lines",
            lines.size()
        );
    }
    // An order silences it, and two readers or different stages never report.
    const std::string orderedShow =
        AccessSystem("ShowSystem", ".Stage = STAGE_SIMULATE, .After = \"sim::MoveSystem\", .Read = { PositionComponent }");
    CHECK_FMT(CheckSystems(move + orderedShow).empty(), "ordered write and read");
    const std::string show2 = AccessSystem("ShowAgainSystem", ".Stage = STAGE_SIMULATE, .Read = { PositionComponent }");
    CHECK_FMT(CheckSystems(show + show2).empty(), "two readers");
    CHECK_FMT(
        CheckSystems(move + AccessSystem("ShowSystem", ".Stage = STAGE_REPORT, .Read = { PositionComponent }")).empty(), "two stages"
    );
}

// .After / .Before names are resolved as the schedule does: exact, else the one system whose name contains the text.
void TestAccessOrderNamesLikeTheSchedule()
{
    const std::string move = AccessSystem("MoveSystem", ".Stage = STAGE_SIMULATE, .Write = { PositionComponent }");
    // A fragment that names one system orders the pair at run time, so it is no PL0001.
    const std::string afterFragment =
        AccessSystem("DriftSystem", ".Stage = STAGE_SIMULATE, .After = \"Move\", .Write = { PositionComponent }");
    CHECK_FMT(CheckSystems(move + afterFragment).empty(), "unique fragment in .After");
    const std::string beforeFragment =
        AccessSystem("MoveSystem", ".Stage = STAGE_SIMULATE, .Before = \"Drift\", .Write = { PositionComponent }");
    const std::string drift = AccessSystem("DriftSystem", ".Stage = STAGE_SIMULATE, .Write = { PositionComponent }");
    CHECK_FMT(CheckSystems(beforeFragment + drift).empty(), "unique fragment in .Before");
    // The exact name wins over a longer name that contains it.
    const std::string moveFast = AccessSystem("MoveSystemFast", ".Stage = STAGE_SIMULATE, .Write = { VelocityComponent }");
    const std::string afterExact =
        AccessSystem("DriftSystem", ".Stage = STAGE_SIMULATE, .After = \"sim::MoveSystem\", .Write = { PositionComponent }");
    CHECK_FMT(CheckSystems(move + moveFast + afterExact).empty(), "exact name beats a longer one");
    // An ambiguous fragment is a build error of the schedule and gives no edge here.
    const std::string afterAmbiguous =
        AccessSystem("DriftSystem", ".Stage = STAGE_SIMULATE, .After = \"Move\", .Write = { PositionComponent }");
    const std::string moveSlow = AccessSystem("MoveSlowSystem", ".Stage = STAGE_SIMULATE, .Write = { PositionComponent }");
    CHECK_FMT(HasErrorLine(CheckSystems(move + moveSlow + afterAmbiguous)), "ambiguous fragment orders nothing");
}

// PL0006: stages that cannot be compared (a constant against a string, a default stage against a named one).
void TestAccessStagesThatCannotBeCompared()
{
    const std::string move = AccessSystem("MoveSystem", ".Stage = STAGE_UPDATE, .Write = { PositionComponent }");
    const std::string literal = AccessSystem("DriftSystem", ".Stage = \"Update\", .Write = { PositionComponent }");
    const std::vector<std::string> mixed = CheckSystems(move + literal);
    CHECK_FMT(
        IsSingleFinding(mixed, "warning PL0006", "cannot tell whether the stages are the same"),
        "constant and string: %zu lines",
        mixed.size()
    );
    const std::string defaultStage = AccessSystem("DriftSystem", ".Write = { PositionComponent }");
    const std::vector<std::string> unstaged = CheckSystems(move + defaultStage);
    CHECK_FMT(IsSingleFinding(unstaged, "warning PL0006", "(stage <default>)"), "default and named: %zu lines", unstaged.size());
    // Two different constants, or two different strings, are still taken as different stages; an order silences the warning.
    CHECK_FMT(
        CheckSystems(move + AccessSystem("DriftSystem", ".Stage = STAGE_REPORT, .Write = { PositionComponent }")).empty(), "two constants"
    );
    CHECK_FMT(
        CheckSystems(literal + AccessSystem("ShowSystem", ".Stage = \"Report\", .Write = { PositionComponent }")).empty(), "two strings"
    );
    const std::string ordered = AccessSystem("DriftSystem", ".After = \"sim::MoveSystem\", .Write = { PositionComponent }");
    CHECK_FMT(CheckSystems(move + ordered).empty(), "ordered pair");
}

// PL0001: two systems of one stage write one component or singleton and nothing orders them.
void TestAccessWriteWrite()
{
    const std::string move = AccessSystem("MoveSystem", ".Stage = STAGE_SIMULATE, .Write = { PositionComponent }");
    const std::string drift = AccessSystem("DriftSystem", ".Stage = STAGE_SIMULATE, .Write = { PositionComponent }");
    const std::vector<std::string> unordered = CheckSystems(move + drift);
    CHECK_FMT(
        IsSingleFinding(unordered, "error PL0001", "both write component 'PositionComponent' in stage 'STAGE_SIMULATE'"),
        "unordered writers: %zu lines",
        unordered.size()
    );
    CHECK_FMT(unordered.size() == 1 && unordered[0].rfind("systems.cpp(", 0) == 0, "the line starts with path(line)");

    // A read next to a write is not a write-write finding (it is the PL0005 warning, see TestAccessReadWriteUnordered).
    CHECK_FMT(
        !HasErrorLine(CheckSystems(move + AccessSystem("ShowSystem", ".Stage = STAGE_SIMULATE, .Read = { PositionComponent }"))),
        "write and read"
    );
    // Different stages: the schedule orders them.
    CHECK_FMT(
        CheckSystems(move + AccessSystem("DriftSystem", ".Stage = STAGE_REPORT, .Write = { PositionComponent }")).empty(),
        "two stages"
    );
    // .After / .Before, by qualified name, from either side.
    const std::string afterMove = AccessSystem(
        "DriftSystem", ".Stage = STAGE_SIMULATE, .After = \"sim::MoveSystem\", .Write = { PositionComponent }"
    );
    CHECK_FMT(CheckSystems(move + afterMove).empty(), ".After");
    const std::string beforeDrift = AccessSystem(
        "MoveSystem", ".Stage = STAGE_SIMULATE, .Before = \"sim::DriftSystem\", .Write = { PositionComponent }"
    );
    CHECK_FMT(CheckSystems(beforeDrift + drift).empty(), ".Before");
    // The order is followed transitively: Move -> Mid -> Drift.
    const std::string mid = SingletonSystem("MidSystem", ".Stage = STAGE_SIMULATE, .After = \"sim::MoveSystem\"");
    const std::string afterMid = AccessSystem(
        "DriftSystem", ".Stage = STAGE_SIMULATE, .After = \"sim::MidSystem\", .Write = { PositionComponent }"
    );
    CHECK_FMT(CheckSystems(move + mid + afterMid).empty(), "transitive order");
    // .Name is the name the order refers to.
    const std::string named = AccessSystem(
        "MoveSystem", ".Name = \"sim::Move\", .Stage = STAGE_SIMULATE, .Write = { PositionComponent }"
    );
    const std::string afterNamed = AccessSystem(
        "DriftSystem", ".Stage = STAGE_SIMULATE, .After = \"sim::Move\", .Write = { PositionComponent }"
    );
    CHECK_FMT(CheckSystems(named + afterNamed).empty(), ".Name");
    // Queries that cannot overlap (one requires what the other excludes) never write one row twice.
    const std::string frozenOnly = AccessSystem(
        "MoveSystem", ".Stage = STAGE_SIMULATE, .Write = { PositionComponent }, .Has = { FrozenTag }"
    );
    const std::string notFrozen = AccessSystem(
        "DriftSystem", ".Stage = STAGE_SIMULATE, .Write = { PositionComponent }, .Without = { FrozenTag }"
    );
    CHECK_FMT(CheckSystems(frozenOnly + notFrozen).empty(), "disjoint queries");
    // Singletons: the same rule.
    const std::string add = SingletonSystem("AddSystem", ".Stage = STAGE_SIMULATE, .WriteSingleton = { TotalsSingleton }");
    const std::string sub = SingletonSystem("SubSystem", ".Stage = STAGE_SIMULATE, .WriteSingleton = { TotalsSingleton }");
    const std::vector<std::string> singletons = CheckSystems(add + sub);
    CHECK_FMT(
        IsSingleFinding(singletons, "error PL0001", "both write singleton 'TotalsSingleton'"),
        "singleton writers: %zu lines",
        singletons.size()
    );
    const std::string show = SingletonSystem("ShowSystem", ".Stage = STAGE_SIMULATE, .ReadSingleton = { TotalsSingleton }");
    CHECK_FMT(CheckSystems(add + show).empty(), "singleton write and read");
}

// One component row of a hand-built table.
metagen::AccessComponent Row(const char* name, metagen::AccessMode mode, metagen::Presence presence = metagen::Presence::REQUIRED)
{
    return { .m_Name = name, .m_Id = metagen::Fnv1a32(name), .m_Mode = mode, .m_Presence = presence, .m_IsUnknown = false };
}

// A table with no rows: the system's name, the file `systems.cpp` and a line, in the default stage.
metagen::SystemAccess EmptyTable(const char* name, uint32_t line)
{
    metagen::SystemAccess table;
    table.m_Name = name;
    table.m_File = "systems.cpp";
    table.m_Line = line;
    return table;
}

std::vector<std::string> CheckTable(const metagen::SystemAccess& table)
{
    std::vector<std::string> lines;
    for (const metagen::Diag& diag : metagen::CheckAccess({ table }))
    {
        lines.push_back(metagen::FormatDiag(diag));
    }
    return lines;
}

// PL0002: Write plus Without of one component in one system. The access-struct parser already refuses a component listed
// twice, so these tables are built by hand: the check reads the table, whatever syntax filled it.
void TestAccessWriteWithout()
{
    metagen::SystemAccess table = EmptyTable("sim::MoveSystem", 7);
    table.m_Components = { Row("sim::PositionComponent", metagen::AccessMode::WRITE),
                           Row("sim::PositionComponent", metagen::AccessMode::NONE, metagen::Presence::EXCLUDED) };
    const std::vector<std::string> lines = CheckTable(table);
    CHECK_FMT(
        IsSingleFinding(lines, "error PL0002", "writes component 'sim::PositionComponent' and also lists it in Without"),
        "%zu lines",
        lines.size()
    );
    CHECK_FMT(lines.size() == 1 && lines[0].rfind("systems.cpp(7): error PL0002", 0) == 0, "the line carries the system line");
    table.m_Components[1].m_Name = "sim::FrozenTag";
    CHECK_FMT(CheckTable(table).empty(), "different components");
    // Reading and excluding is fine: the query just never matches a row that has it, and nothing is written.
    table.m_Components = { Row("sim::PositionComponent", metagen::AccessMode::READ),
                           Row("sim::PositionComponent", metagen::AccessMode::NONE, metagen::Presence::EXCLUDED) };
    CHECK_FMT(CheckTable(table).empty(), "read and without");
}

// PL0003: a component that no header of the target declares; the set is known only with --components.
void TestAccessUnknownComponent()
{
    const std::set<std::string> known{ "sim::PositionComponent", "sim::FrozenTag", "sim::ClockComponent", "other::PositionComponent" };
    const std::string typo = AccessSystem("MoveSystem", ".Write = { PositionComponnt }, .Without = { FrozenTag }");
    const std::vector<std::string> lines = CheckSystems(typo, &known);
    CHECK_FMT(
        IsSingleFinding(lines, "error PL0003", "names component 'PositionComponnt' which is not a component of this target"),
        "%zu lines",
        lines.size()
    );
    CHECK_FMT(CheckSystems(typo, nullptr).empty(), "no set known: no check");
    // Names resolve from the innermost namespace outward: sim::PositionComponent is found from inside namespace sim.
    CHECK_FMT(
        CheckSystems(AccessSystem("MoveSystem", ".Write = { PositionComponent }"), &known).empty(), "resolved in the namespace of the system"
    );
    // A qualified name as written.
    CHECK_FMT(CheckSystems(AccessSystem("MoveSystem", ".Write = { other::PositionComponent }"), &known).empty(), "qualified name");
    // A singleton is not in the set of components and is never reported by this check.
    CHECK_FMT(CheckSystems(SingletonSystem("AddSystem", ".WriteSingleton = { TotalsSingleton }"), &known).empty(), "singletons are skipped");
}

// PL0004: one singleton written by systems of two stages.
void TestAccessSingletonTwoStages()
{
    const std::string add = SingletonSystem("AddSystem", ".Stage = STAGE_SIMULATE, .WriteSingleton = { TotalsSingleton }");
    const std::string reset = SingletonSystem("ResetSystem", ".Stage = STAGE_REPORT, .WriteSingleton = { TotalsSingleton }");
    const std::vector<std::string> lines = CheckSystems(add + reset);
    CHECK_FMT(IsSingleFinding(lines, "warning PL0004", "check that the later stage expects"), "%zu lines", lines.size());
    const std::string show = SingletonSystem("ShowSystem", ".Stage = STAGE_REPORT, .ReadSingleton = { TotalsSingleton }");
    CHECK_FMT(CheckSystems(add + show).empty(), "a reader in another stage");
}

// PL0101: a warning, not an error. Built by hand for the same reason as PL0002.
void TestAccessReadAndWrite()
{
    metagen::SystemAccess table = EmptyTable("sim::MoveSystem", 3);
    table.m_Components = { Row("sim::PositionComponent", metagen::AccessMode::READ),
                           Row("sim::PositionComponent", metagen::AccessMode::WRITE) };
    const std::vector<std::string> lines = CheckTable(table);
    CHECK_FMT(
        IsSingleFinding(lines, "warning PL0101", "lists component 'sim::PositionComponent' in Read and Write"), "%zu lines", lines.size()
    );
    CHECK_FMT(!metagen::HasError(metagen::CheckAccess({ table })), "a warning does not fail the run");
    table.m_Components[0].m_Name = "sim::VelocityComponent";
    CHECK_FMT(CheckTable(table).empty(), "different components");
}

// ENTITIES_SINGLETON() without designators only categorises the type: its members are not read, so pointers, std::vector and const
// members are fine there. With designators the struct is reflected like any other and the same members are errors.
void TestCategoryOnlySingleton()
{
    const std::string members =
        "{\n    int* m_Table = nullptr;\n    const int* m_View = nullptr;\n    std::vector<int> m_Rows;\n    const int m_Fixed = 1;\n};\n";
    const metagen::FileModel plain = metagen::ParseHeader("namespace sim\n{\nECS_SINGLETON()\nstruct QueueSingleton\n" + members + "}\n");
    CHECK_FMT(plain.m_Diagnostics.empty(), "category-only singleton: %zu diagnostics", plain.m_Diagnostics.size());
    CHECK_FMT(plain.m_Types.size() == 1 && plain.m_Types[0].m_EntityCategory == "SINGLETON", "one singleton");
    CHECK_FMT(plain.m_Types.size() == 1 && plain.m_Types[0].m_Fields.empty(), "its members are not read");
    CHECK_FMT(plain.m_Types.size() == 1 && plain.m_Types[0].QualifiedName() == "sim::QueueSingleton", "qualified name");

    const metagen::FileModel reflected =
        metagen::ParseHeader("namespace sim\n{\nECS_SINGLETON(.Inspect = true)\nstruct QueueSingleton\n" + members + "}\n");
    CHECK_FMT(!reflected.m_Diagnostics.empty(), "a singleton with designators is reflected: the pointer member is an error");

    // A component keeps its checks: pointers are still an error there.
    const metagen::FileModel component =
        metagen::ParseHeader("namespace sim\n{\nECS_COMPONENT()\nstruct QueueComponent\n" + members + "}\n");
    CHECK_FMT(!component.m_Diagnostics.empty(), "a component with a pointer member is an error");

    // The text after the closing brace is still checked.
    const metagen::FileModel noSemicolon =
        metagen::ParseHeader("namespace sim\n{\nECS_SINGLETON()\nstruct QueueSingleton\n{\n    int* m_Table;\n}\n}\n");
    CHECK_FMT(!noSemicolon.m_Diagnostics.empty(), "a missing ';' after the body is reported");
}

// The names of the outputs: --list-outputs prints what a run would write, and --expect-output (what cmake/Metagen.cmake passes)
// turns a disagreement about a name into an error before anything is written. Two headers with one stem take their include path.
void TestOutputNames()
{
    const fs::path root =
        fs::temp_directory_path() /
        ("metagen_names_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    const fs::path src = root / "src";
    const fs::path out = root / "out";
    fs::create_directories(src / "core");
    fs::create_directories(src / "graph");
    WriteFileContents(src / "core" / "Types.h", "#pragma once\n");
    WriteFileContents(src / "graph" / "Types.h", "#pragma once\n");
    WriteFileContents(src / "Solo.h", "#pragma once\n");
    WriteFileContents(src / "Sim.cpp", "// no systems\n");

    metagen::RunOptions options;
    options.m_Inputs = { (src / "core" / "Types.h").string(), (src / "graph" / "Types.h").string(), (src / "Solo.h").string() };
    options.m_SystemInputs = { (src / "Sim.cpp").string() };
    options.m_OutputDirectory = out.string();
    options.m_Target = "names";
    options.m_IncludeRoot = src.string();
    options.m_EmitComponents = true;

    std::FILE* listing = std::tmpfile();
    CHECK_FMT(listing != nullptr, "tmpfile");
    CHECK_FMT(metagen::ListOutputs(options, listing) == 0, "list-outputs");
    std::rewind(listing);
    std::string text;
    char buffer[512];
    while (std::fgets(buffer, sizeof(buffer), listing) != nullptr)
    {
        text += buffer;
    }
    std::fclose(listing);
    const std::string outText = fs::path(out).lexically_normal().generic_string();
    for (const char* name : { "core_Types.meta.cpp", "graph_Types.meta.cpp", "Solo.meta.cpp", "Sim.systems.inl", "Sim.access.inl",
                              "category/core/Types.category.inl", "category/Solo.category.inl" })
    {
        CHECK_FMT(text.find(outText + "/" + name + "\n") != std::string::npos, "the listing names %s:\n%s", name, text.c_str());
    }
    CHECK_FMT(!fs::exists(out), "listing the outputs creates nothing");

    // The names the build system declared agree: the run goes on. A wrong one (the plain stem for a colliding stem) is an error
    // that names the input, and nothing is written.
    options.m_ExpectedOutputs = { { (src / "core" / "Types.h").string(), (out / "core_Types.meta.cpp").string() },
                                  { (src / "Sim.cpp").string(), (out / "Sim.systems.inl").string() } };
    metagen::RunStats agreed;
    CHECK_FMT(metagen::Run(options, agreed) == 0 && fs::exists(out / "core_Types.meta.cpp"), "agreeing names");
    options.m_ExpectedOutputs = { { (src / "graph" / "Types.h").string(), (out / "Types.meta.cpp").string() } };
    options.m_OutputDirectory = (root / "out_wrong").string();
    metagen::RunStats disagreed;
    CHECK_FMT(metagen::Run(options, disagreed) == 2 && !fs::exists(root / "out_wrong" / "graph_Types.meta.cpp"), "wrong name");

    std::error_code ec;
    fs::remove_all(root, ec);
}

// The driver runs the checks over every SYSTEMS input, with the components of its headers, on every run, and exits 2 on an
// error. A system file that did not change is not parsed again: the facts the checks read come from the cache manifest.
void TestAccessDriver(const fs::path& goldenDirectory)
{
    const fs::path root =
        fs::temp_directory_path() /
        ("metagen_access_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    const fs::path src = root / "src";
    const fs::path out = root / "out";
    fs::create_directories(src);
    fs::copy_file(goldenDirectory / "entities_components.h", src / "entities_components.h");
    const std::string includes = "#include \"systems.access.inl\"\n\nnamespace sim\n{\n";
    const std::string heal = AccessSystem("HealSystem", ".Stage = STAGE_SIMULATE, .Write = { Health }");
    const std::string hurt = AccessSystem("HurtSystem", ".Stage = STAGE_SIMULATE, .Write = { Health }");
    WriteFileContents(src / "systems.cpp", includes + heal + hurt + "}\n");

    metagen::RunOptions options;
    options.m_Inputs = { (src / "entities_components.h").string() };
    options.m_SystemInputs = { (src / "systems.cpp").string() };
    options.m_OutputDirectory = out.string();
    options.m_Target = "acc";
    options.m_IncludeRoot = src.string();
    options.m_Stamp = (out / "acc.stamp").string();
    options.m_EmitComponents = true;

    metagen::RunStats first;
    CHECK_FMT(metagen::Run(options, first) == 2, "unordered writers: exit 2");
    CHECK_FMT(
        first.m_AccessDiagnostics.size() == 1 && first.m_AccessDiagnostics[0].find("error PL0001") != std::string::npos,
        "one PL0001 line, got %zu",
        first.m_AccessDiagnostics.size()
    );
    CHECK_FMT(first.m_Errors >= 1, "counted as an error");

    // Same files again: nothing is parsed, and the finding stays (it is rebuilt from the cached facts).
    metagen::RunStats second;
    CHECK_FMT(
        metagen::Run(options, second) == 2 && second.m_AccessDiagnostics.size() == 1 && second.m_ParsedCount == 0 &&
            second.m_CacheHits == 2,
        "the finding survives a warm run without parsing: %u parsed, %u hits",
        second.m_ParsedCount,
        second.m_CacheHits
    );
    CHECK_FMT(second.m_AccessDiagnostics == first.m_AccessDiagnostics, "the cached facts give the same text as the parse");

    // Ordering one of them fixes the run.
    const std::string hurtAfterHeal = AccessSystem(
        "HurtSystem", ".Stage = STAGE_SIMULATE, .After = \"sim::HealSystem\", .Write = { Health }"
    );
    WriteFileContents(src / "systems.cpp", includes + heal + hurtAfterHeal + "}\n");
    metagen::RunStats fixed;
    CHECK_FMT(metagen::Run(options, fixed) == 0 && fixed.m_AccessDiagnostics.empty(), "ordered: exit 0");
    metagen::RunStats fixedWarm;
    CHECK_FMT(
        metagen::Run(options, fixedWarm) == 0 && fixedWarm.m_AccessDiagnostics.empty() && fixedWarm.m_ParsedCount == 0,
        "ordered, warm: exit 0 without parsing"
    );

    // A component no header of the target declares (a typo) is PL0003, because the run has --components.
    WriteFileContents(src / "systems.cpp", includes + AccessSystem("HealSystem", ".Stage = STAGE_SIMULATE, .Write = { Healt }") + "}\n");
    metagen::RunStats unknown;
    CHECK_FMT(
        metagen::Run(options, unknown) == 2 && unknown.m_AccessDiagnostics.size() == 1 &&
            unknown.m_AccessDiagnostics[0].find("error PL0003") != std::string::npos,
        "unknown component: %zu lines",
        unknown.m_AccessDiagnostics.size()
    );

    // The typo is found again from the cached facts (the written name and namespace are cached, the component set is not).
    metagen::RunStats unknownWarm;
    CHECK_FMT(
        metagen::Run(options, unknownWarm) == 2 && unknownWarm.m_ParsedCount == 0 &&
            unknownWarm.m_AccessDiagnostics == unknown.m_AccessDiagnostics,
        "unknown component, warm: %zu lines",
        unknownWarm.m_AccessDiagnostics.size()
    );

    // Without --components no set is known: metagen does not report the typo (the compiler still rejects it).
    metagen::RunOptions plain = options;
    plain.m_EmitComponents = false;
    plain.m_OutputDirectory = (root / "out_plain").string();
    plain.m_Stamp = (root / "out_plain" / "acc.stamp").string();
    metagen::RunStats noSet;
    CHECK_FMT(metagen::Run(plain, noSet) == 0 && noSet.m_AccessDiagnostics.empty(), "no --components: no PL0003");

    std::error_code ec;
    fs::remove_all(root, ec);
}

// ---- the same checks over systems written with entities::Access<...> parameter types (the form every scene system uses)

// One tagged system of the template form: `TemplateSystem("MoveSystem", ".Stage = STAGE_SIMULATE", "entities::Query<entities::Access<entities::Write<PositionComponent>>> rows")`.
std::string TemplateSystem(const std::string& name, const std::string& designators, const std::string& parameters)
{
    return "//[[meta::system[" + designators + "]]]\nvoid " + name + "(" + parameters + ")\n{\n}\n\n";
}

// What the parameters of one system say, as `List:Type` words in order.
std::string EntriesOf(const std::string& source)
{
    const metagen::FileModel model = metagen::ParseHeader(source);
    CHECK_FMT(
        model.m_Diagnostics.empty() && model.m_Systems.size() == 1,
        "template fixture: %zu systems, %s",
        model.m_Systems.size(),
        model.m_Diagnostics.empty() ? "" : model.m_Diagnostics[0].m_Message.c_str()
    );
    std::string words;
    if (!model.m_Systems.empty())
    {
        for (const metagen::SystemAccessEntry& entry : metagen::AccessEntriesOf(model.m_Systems[0]))
        {
            words += entry.m_List + ":" + entry.m_Type + " ";
        }
    }
    return words;
}

void TestAccessFromParameterTypes()
{
    // Every parameter kind that carries an Access<...>, nested templates, a namespace qualifier, line breaks and a const reference.
    CHECK_FMT(
        EntriesOf(TemplateSystem("A", "", "entities::Entity<entities::Access<entities::Write<Position>, entities::Read<Velocity>>> entity")) ==
            "Write:Position Read:Velocity ",
        "Entity"
    );
    CHECK_FMT(
        EntriesOf(TemplateSystem(
            "A", "", "const entities::Query<\n    entities::Access<\n        entities::Has<Frozen>,\n        entities::Without<ns::Dead>,\n        entities::OptionalRead<Mesh>>>& rows"
        )) == "Has:Frozen Without:ns::Dead OptionalRead:Mesh ",
        "Query, line breaks, qualified type"
    );
    CHECK_FMT(
        EntriesOf(TemplateSystem("A", "", "entities::WorldView<entities::Access<entities::WriteSingleton<Totals>, entities::ReadSingleton<Clock>>> world")) ==
            "WriteSingleton:Totals ReadSingleton:Clock ",
        "WorldView with singletons"
    );
    CHECK_FMT(
        EntriesOf(TemplateSystem("A", "", "entities::ChunkColumns<entities::Access<entities::Write<Position>>> columns, const Clock& clock, Totals& totals")) ==
            "Write:Position ReadSingleton:Clock WriteSingleton:Totals ",
        "ChunkColumns, const R& reads, R& writes"
    );
    CHECK_FMT(EntriesOf(TemplateSystem("A", "", "entities::Commands commands")).empty(), "Commands alone declares nothing");
}

void TestAccessCheckOverParameterTypes()
{
    const std::string move = TemplateSystem(
        "MoveSystem", ".Stage = STAGE_SIMULATE", "entities::Query<entities::Access<entities::Write<PositionComponent>>> rows"
    );
    const std::string drift = TemplateSystem(
        "DriftSystem", ".Stage = STAGE_SIMULATE", "entities::Entity<entities::Access<entities::Write<PositionComponent>, entities::Read<VelocityComponent>>> entity"
    );
    const std::vector<std::string> unordered = CheckSystems(move + drift);
    CHECK_FMT(
        IsSingleFinding(unordered, "error PL0001", "both write component 'PositionComponent'"), "unordered: %zu lines", unordered.size()
    );
    const std::string ordered = TemplateSystem(
        "DriftSystem",
        ".Stage = STAGE_SIMULATE, .After = \"sim::MoveSystem\"",
        "entities::Entity<entities::Access<entities::Write<PositionComponent>, entities::Read<VelocityComponent>>> entity"
    );
    CHECK_FMT(CheckSystems(move + ordered).empty(), "ordered");

    // A singleton taken as `R&` is a write: two stages writing it is warning PL0004.
    const std::string cascade = TemplateSystem(
        "CascadeSystem",
        ".Stage = STAGE_STRUCTURE",
        "entities::Query<entities::Access<entities::Read<ParentComponent>>> objects, OrderSingleton& order"
    );
    const std::string propagate = TemplateSystem(
        "PropagateSystem",
        ".Stage = STAGE_PROPAGATE",
        "entities::Query<entities::Access<entities::Write<WorldComponent>>> objects, OrderSingleton& order"
    );
    const std::vector<std::string> twoStages = CheckSystems(cascade + propagate);
    CHECK_FMT(IsSingleFinding(twoStages, "warning PL0004", "singleton 'OrderSingleton'"), "two stages: %zu lines", twoStages.size());
    // `const R&` reads: no finding next to a writer.
    const std::string reader = TemplateSystem(
        "ReaderSystem", ".Stage = STAGE_PROPAGATE", "entities::Query<entities::Access<entities::Read<WorldComponent>>> objects, const OrderSingleton& order"
    );
    CHECK_FMT(CheckSystems(cascade + reader).empty(), "a const reference only reads");

    // PL0003 reads the same entries: a misspelt component in a Query.
    const std::set<std::string> known{ "sim::PositionComponent" };
    const std::vector<std::string> typo = CheckSystems(
        TemplateSystem("MoveSystem", "", "entities::Query<entities::Access<entities::Write<PositionComponnt>>> rows"), &known
    );
    CHECK_FMT(IsSingleFinding(typo, "error PL0003", "'PositionComponnt'"), "unknown: %zu lines", typo.size());
}

// The row-struct lists (.OptRead, .OptWrite, .OptHas, .Add, .Remove, .Destroy) in the checks: OptWrite is a write (PL0001),
// Add / Remove are staged into the command buffer and never race, Destroy has no component, and a name that is no component
// is still found (PL0003) in an Add list.
void TestAccessRowLists()
{
    const std::string optionalMove = AccessSystem("MoveSystem", ".Stage = STAGE_SIMULATE, .Read = { ClockComponent }, .OptWrite = { PositionComponent }");
    const std::string optionalDrift = AccessSystem("DriftSystem", ".Stage = STAGE_SIMULATE, .Read = { ClockComponent }, .OptWrite = { PositionComponent }");
    CHECK_FMT(
        IsSingleFinding(CheckSystems(optionalMove + optionalDrift), "error PL0001", "both write component 'PositionComponent'"),
        "two OptWrite systems are two writers"
    );
    const std::string adder = AccessSystem("AddSystem", ".Stage = STAGE_SIMULATE, .Read = { ClockComponent }, .Add = { PositionComponent }, .Destroy = true");
    const std::string remover = AccessSystem("RemoveSystem", ".Stage = STAGE_SIMULATE, .Read = { ClockComponent }, .Remove = { PositionComponent }");
    CHECK_FMT(CheckSystems(adder + remover + optionalMove).empty(), "Add, Remove and Destroy are structural, not writes");
    const std::set<std::string> known = { "sim::ClockComponent" };
    CHECK_FMT(
        IsSingleFinding(CheckSystems(adder, &known), "error PL0003", "names component 'PositionComponent'"),
        "an unknown name in an Add list is found"
    );
    // One type in two query lists of one system is a parse error, as with Read and Write.
    const std::string both = AccessSystem("BothSystem", ".Write = { PositionComponent }, .OptRead = { PositionComponent }");
    const metagen::FileModel model = metagen::ParseHeader("namespace sim\n{\n" + both + "}\n");
    CHECK_FMT(!model.m_Diagnostics.empty(), "a type in two query lists is an error");
}

} // namespace

// The compiled-in tests folder and the golden update switch.
fs::path TestsDirectory()
{
    return fs::path(METAGEN_TESTS_DIR);
}

bool ShouldUpdateGolden()
{
    const char* value = std::getenv("METAGEN_UPDATE_GOLDEN");
    return value != nullptr && std::strcmp(value, "1") == 0;
}

TEST_CASE("SharedScanRules") { TestSharedScanRules(); }
TEST_CASE("Scanner") { TestScanner(); }
TEST_CASE("CommentTagLexer") { TestCommentTagLexer(); }
TEST_CASE("RawStringPrefixes") { TestRawStringPrefixes(); }
TEST_CASE("Golden") { TestGolden(TestsDirectory() / "golden", ShouldUpdateGolden()); }
TEST_CASE("ComponentGolden") { TestComponentGolden(TestsDirectory() / "golden", ShouldUpdateGolden()); }
TEST_CASE("SystemGolden") { TestSystemGolden(TestsDirectory() / "systems", ShouldUpdateGolden()); }
TEST_CASE("GoldenModel") { TestGoldenModel(TestsDirectory() / "golden"); }
TEST_CASE("CommentTagModel") { TestCommentTagModel(TestsDirectory() / "golden"); }
TEST_CASE("Malformed") { TestMalformed(TestsDirectory() / "malformed"); }
TEST_CASE("ComponentLint") { TestComponentLint(); }
TEST_CASE("Fuzz") { TestFuzz(TestsDirectory() / "golden"); }
TEST_CASE("Driver") { TestDriver(TestsDirectory() / "golden"); }
TEST_CASE("AccessDiagnosticFormat") { TestAccessDiagnosticFormat(); }
TEST_CASE("AccessWriteWrite") { TestAccessWriteWrite(); }
TEST_CASE("AccessReadWriteUnordered") { TestAccessReadWriteUnordered(); }
TEST_CASE("AccessOrderNamesLikeTheSchedule") { TestAccessOrderNamesLikeTheSchedule(); }
TEST_CASE("AccessStagesThatCannotBeCompared") { TestAccessStagesThatCannotBeCompared(); }
TEST_CASE("AccessWriteWithout") { TestAccessWriteWithout(); }
TEST_CASE("AccessUnknownComponent") { TestAccessUnknownComponent(); }
TEST_CASE("AccessSingletonTwoStages") { TestAccessSingletonTwoStages(); }
TEST_CASE("AccessReadAndWrite") { TestAccessReadAndWrite(); }
TEST_CASE("AccessRowLists") { TestAccessRowLists(); }
TEST_CASE("CategoryOnlySingleton") { TestCategoryOnlySingleton(); }
TEST_CASE("OutputNames") { TestOutputNames(); }
TEST_CASE("AccessDriver") { TestAccessDriver(TestsDirectory() / "golden"); }
TEST_CASE("AccessFromParameterTypes") { TestAccessFromParameterTypes(); }
TEST_CASE("AccessCheckOverParameterTypes") { TestAccessCheckOverParameterTypes(); }
