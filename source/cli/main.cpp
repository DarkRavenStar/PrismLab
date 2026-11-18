// source/cli/main.cpp
// PrismLab command line tool (headless).
// USAGE:
//   prismlab_cli --version
//   prismlab_cli --import-mtlx <in.mtlx> [--material <name>] [--export-mtlx <out.mtlx>] [--hlsl <out.hlsl>]
//       Reads a MaterialX file (open_pbr_surface, standard_surface, gltf_pbr), prints what could not be mapped, compiles the
//       result and optionally writes it back as MaterialX (a conversion to open_pbr_surface) and/or the HLSL text.
//   prismlab_cli --export-mtlx <out.mtlx> [--sample copper]
//       Writes the built-in sample material as MaterialX.
// Exit code: 0 success, 1 the operation failed (messages on stderr), 2 usage error.
#include <cstdio>
#include <cstring>
#include <string>

#include <app/Version.h>
#include <cli/CliOptions.h>
#include <material/Compiler.h>
#include <material/HlslBackend.h>
#include <material/MaterialX.h>
#include <material/NodeCatalog.h>
#include <reflect/CommandLine.h>
#include <reflect/Registry.h>

namespace
{
constexpr int EXIT_OK = 0;
constexpr int EXIT_FAILED = 1;
constexpr int EXIT_USAGE = 2;
constexpr const char* USAGE =
    "usage: prismlab_cli --version\n"
    "       prismlab_cli --import-mtlx <in.mtlx> [--material <name>] [--export-mtlx <out.mtlx>] [--hlsl <out.hlsl>]\n"
    "       prismlab_cli --export-mtlx <out.mtlx> [--sample copper]\n";

struct Arguments
{
    const char* m_ImportPath = nullptr;
    const char* m_ExportPath = nullptr;
    const char* m_HlslPath = nullptr;
    const char* m_Material = "";
    const char* m_Sample = "copper";
};

bool ReadFile(const char* path, std::string& text)
{
    std::FILE* file = std::fopen(path, "rb");
    if (!file)
    {
        return false;
    }
    char buffer[4096];
    size_t count = 0;
    text.clear();
    while ((count = std::fread(buffer, 1, sizeof(buffer), file)) > 0)
    {
        text.append(buffer, count);
    }
    std::fclose(file);
    return true;
}

bool WriteFile(const char* path, const std::string& text)
{
    std::FILE* file = std::fopen(path, "wb");
    if (!file)
    {
        return false;
    }
    const bool isComplete = std::fwrite(text.data(), 1, text.size(), file) == text.size();
    return std::fclose(file) == 0 && isComplete;
}

void PrintReport(const material::Report& report)
{
    static const char* const SEVERITY_NAMES[] = { "info", "warning", "error" };
    for (const material::Message& message : report.m_Messages)
    {
        std::fprintf
        (
            stderr,
            "%s: %s\n",
            SEVERITY_NAMES[static_cast<unsigned>(message.m_Severity)],
            message.m_Text.c_str()
        );
    }
}

// Lowers and compiles a description; prints diagnostics. HLSL text goes to `hlsl` when the graph compiles.
bool Compile(
    const material::MaterialDescription& description,
    const material::NodeCatalog& catalogue,
    std::string& hlsl
)
{
    graph::Graph g = graph::CreateGraph({ .m_TypeRules = material::MakeTypeRules() });
    material::SocketDefaults defaults;
    u32 failedLink = material::NO_FAILED_LINK;
    const graph::Error buildError = material::BuildGraph(description, catalogue, g, defaults, &failedLink);
    bool isOk = buildError == graph::Error::NONE;
    if (!isOk)
    {
        // Without this message the user would read "compile: failed (see messages above)" and find none.
        if (failedLink != material::NO_FAILED_LINK)
        {
            std::fprintf
            (
                stderr,
                "error: link %u of the material cannot be built: %s\n",
                failedLink,
                graph::ErrorName(buildError)
            );
        }
        else
        {
            std::fprintf(stderr, "error: the material graph cannot be built: %s\n", graph::ErrorName(buildError));
        }
    }
    material::Ir ir;
    std::vector<material::Diagnostic> diagnostics;
    isOk = isOk && material::Lower(g, catalogue, defaults, { .m_BakeDefaults = true }, ir, diagnostics);
    if (isOk)
    {
        material::Optimize(ir);
        // After folding: 0 ^ -1 is infinite only once it is folded to a constant.
        isOk = material::CheckFiniteConstants(ir, diagnostics);
    }
    for (const material::Diagnostic& diagnostic : diagnostics)
    {
        std::fprintf
        (
            stderr,
            "compile: %s: %s\n",
            material::DiagnosticCodeName(diagnostic.m_Code),
            diagnostic.m_Message.c_str()
        );
    }
    if (isOk)
    {
        hlsl = material::EmitHlsl(ir);
    }
    graph::DestroyGraph(g);
    return isOk;
}

int RunMaterialX(const Arguments& arguments)
{
    reflect::Registry registry = reflect::MakeRegistry();
    material::NodeCatalog catalogue;
    std::string errors;
    if (!material::RegisterNodeRecords(registry) || !material::BuildNodeCatalog(registry, catalogue, &errors))
    {
        std::fprintf(stderr, "error: this build has no material node catalogue\n%s", errors.c_str());
        return EXIT_FAILED;
    }
    material::MaterialDescription description;
    if (arguments.m_ImportPath)
    {
        std::string text;
        if (!ReadFile(arguments.m_ImportPath, text))
        {
            std::fprintf(stderr, "error: cannot read %s\n", arguments.m_ImportPath);
            return EXIT_FAILED;
        }
        material::Report report;
        const bool isImported =
            material::ImportMaterialX(text, catalogue, { .m_MaterialName = arguments.m_Material }, description, report);
        PrintReport(report);
        if (!isImported)
        {
            return EXIT_FAILED;
        }
        std::printf
        (
            "imported %s: %zu nodes, %zu links, %u warnings\n",
            arguments.m_ImportPath,
            description.m_Nodes.size(),
            description.m_Links.size(),
            report.Count(material::Severity::WARNING)
        );
        std::string hlsl;
        const bool isCompiled = Compile(description, catalogue, hlsl);
        std::printf("compile: %s\n", isCompiled ? "ok" : "failed (see messages above)");
        if (!isCompiled)
        {
            return EXIT_FAILED;  // scripts and CI read the exit code: the header promises 1 for a failed operation
        }
        if (arguments.m_HlslPath && !WriteFile(arguments.m_HlslPath, hlsl))
        {
            std::fprintf(stderr, "error: cannot write %s\n", arguments.m_HlslPath);
            return EXIT_FAILED;
        }
    }
    else
    {
        description = material::MakeSampleDescription(catalogue, arguments.m_Sample);
        if (description.m_Nodes.empty())
        {
            std::fprintf(stderr, "error: unknown sample %s (known: copper)\n", arguments.m_Sample);
            return EXIT_FAILED;
        }
    }
    if (arguments.m_ExportPath)
    {
        std::string text;
        material::Report exportReport;
        const bool isExported = material::ExportMaterialX(description, catalogue, text, exportReport);
        PrintReport(exportReport);
        if (!isExported || !WriteFile(arguments.m_ExportPath, text))
        {
            std::fprintf(stderr, "error: cannot write %s\n", arguments.m_ExportPath);
            return EXIT_FAILED;
        }
        std::printf("exported %s\n", arguments.m_ExportPath);
    }
    return EXIT_OK;
}
#if !defined(PRISMLAB_HAS_REFLECT)
// The pre-reflection parser, kept for builds without a host metagen: each option takes one value.
// Returns -1 when the arguments parsed and the program should carry on, else the exit code.
int ParseByHand(int argc, char** argv, Arguments& arguments)
{
    for (int i = 1; i < argc; i += 2)  // each option takes one value (--version returns at once)
    {
        const char* argument = argv[i];
        const char* next = i + 1 < argc ? argv[i + 1] : nullptr;
        if (std::strcmp(argument, "--version") == 0)
        {
            std::printf("prismlab %s\n", app::Version());
            return EXIT_OK;
        }
        if (next && std::strcmp(argument, "--import-mtlx") == 0)
        {
            arguments.m_ImportPath = next;
        }
        else if (next && std::strcmp(argument, "--export-mtlx") == 0)
        {
            arguments.m_ExportPath = next;
        }
        else if (next && std::strcmp(argument, "--hlsl") == 0)
        {
            arguments.m_HlslPath = next;
        }
        else if (next && std::strcmp(argument, "--material") == 0)
        {
            arguments.m_Material = next;
        }
        else if (next && std::strcmp(argument, "--sample") == 0)
        {
            arguments.m_Sample = next;
        }
        else
        {
            std::printf("%s", USAGE);
            return EXIT_USAGE;
        }
    }
    return -1;
}
#else
// Flags generated from cli::CliOptions (engine/reflect/CommandLine.h); the spellings of the usage text stay as aliases.
int ParseReflected(int argc, char** argv, cli::CliOptions& storage, Arguments& arguments)
{
    reflect::Registry registry = reflect::MakeRegistry();
    std::string errors;
    if (!cli::RegisterCliReflection(registry) || !reflect::FinalizeRegistry(registry, &errors))
    {
        std::fprintf(stderr, "error: reflection registry: %s\n", errors.c_str());
        return EXIT_FAILED;
    }
    const reflect::CommandLineTarget targets[] = { { "cli", "cli::CliOptions", &storage } };
    const reflect::CommandLineAlias aliases[] = {
        { "version", "cli.shows-version" },
        { "import-mtlx", "cli.import-mtlx" },
        { "export-mtlx", "cli.export-mtlx" },
        { "hlsl", "cli.hlsl" },
        { "material", "cli.material" },
        { "sample", "cli.sample" },
    };
    const reflect::CommandLineResult result = reflect::ParseCommandLine(registry, argc, argv, targets, aliases);
    if (result.m_WantsHelp)
    {
        std::printf("%s\n%s", USAGE, reflect::CommandLineHelp(registry, targets).c_str());
        return EXIT_OK;
    }
    if (!result.m_IsOk)
    {
        std::fprintf(stderr, "error: %s\n%s", result.m_Error.c_str(), USAGE);
        return EXIT_USAGE;
    }
    if (storage.m_ShowsVersion)
    {
        std::printf("prismlab %s\n", app::Version());
        return EXIT_OK;
    }
    arguments.m_ImportPath = storage.m_ImportMtlx.empty() ? nullptr : storage.m_ImportMtlx.c_str();
    arguments.m_ExportPath = storage.m_ExportMtlx.empty() ? nullptr : storage.m_ExportMtlx.c_str();
    arguments.m_HlslPath = storage.m_Hlsl.empty() ? nullptr : storage.m_Hlsl.c_str();
    arguments.m_Material = storage.m_Material.c_str();
    arguments.m_Sample = storage.m_Sample.c_str();
    return -1;
}
#endif
}  // namespace

int main(int argc, char** argv)
{
    Arguments arguments;
#if defined(PRISMLAB_HAS_REFLECT)
    cli::CliOptions storage;
    const int parseResult = ParseReflected(argc, argv, storage, arguments);
#else
    const int parseResult = ParseByHand(argc, argv, arguments);
#endif
    if (parseResult >= 0)
    {
        return parseResult;
    }
    if (!arguments.m_ImportPath && !arguments.m_ExportPath)
    {
        std::printf("%s", USAGE);
        return argc >= 2 ? EXIT_USAGE : EXIT_OK;
    }
    return RunMaterialX(arguments);
}
