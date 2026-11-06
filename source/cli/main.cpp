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
#include <material/Compiler.h>
#include <material/HlslBackend.h>
#include <material/MaterialX.h>
#include <material/NodeCatalog.h>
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
    bool isOk = material::BuildGraph(description, catalogue, g, defaults) == graph::Error::NONE;
    material::Ir ir;
    std::vector<material::Diagnostic> diagnostics;
    isOk = isOk && material::Lower(g, catalogue, defaults, { .m_BakeDefaults = true }, ir, diagnostics);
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
        material::Optimize(ir);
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
        if (isCompiled && arguments.m_HlslPath && !WriteFile(arguments.m_HlslPath, hlsl))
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
}  // namespace

int main(int argc, char** argv)
{
    Arguments arguments;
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
    if (!arguments.m_ImportPath && !arguments.m_ExportPath)
    {
        std::printf("%s", USAGE);
        return argc >= 2 ? EXIT_USAGE : EXIT_OK;
    }
    return RunMaterialX(arguments);
}
