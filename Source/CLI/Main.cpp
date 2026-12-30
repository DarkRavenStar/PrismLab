// Source/CLI/Main.cpp
// PrismLab command line tool (headless).
//
// USAGE:
//   PrismLabCLI --version
//   PrismLabCLI --import-mtlx <in.mtlx> [--material <name>] [--export-mtlx <out.mtlx>] [--hlsl <out.hlsl>]
//       Reads a MaterialX file (open_pbr_surface, standard_surface, gltf_pbr), prints what could not be mapped, compiles the
//       result and optionally writes it back as MaterialX (a conversion to open_pbr_surface) and/or the HLSL text.
//       The conversion is written even when the material does not compile (the exit code is then 1).
//   PrismLabCLI --export-mtlx <out.mtlx> [--sample copper]
//       Writes the built-in sample material as MaterialX.
//
// Exit code: 0 success, 1 the operation failed (messages on stderr), 2 usage error.

#include <cstdio>
#include <filesystem>
#include <span>
#include <string>
#include <system_error>
#include <vector>

#include "App/Version.h"
#include "CLI/CLIOptions.h"
#include "CLI/FileFlagGuard.h"
#include "Material/Compiler.h"
#include "Material/HLSLBackend.h"
#include "Material/MaterialX.h"
#include "Material/NodeCatalog.h"
#include "Platform/FileRead.h"
#include "Platform/FileWrite.h"
#include "Platform/ProcessArguments.h"
#include "Reflect/CacheLines.h"
#include "Reflect/CommandLine.h"
#include "Reflect/Registry.h"
#include "Render/RenderReflection.h"
#include "Scene/SceneJSON.h"

#if defined(_WIN32)
#include <windows.h>
#endif

namespace
{
	constexpr int EXIT_OK = 0;
	constexpr int EXIT_FAILED = 1;
	constexpr int EXIT_USAGE = 2;
	constexpr const char* USAGE =
		"usage: PrismLabCLI --version\n"
		"       PrismLabCLI --import-mtlx <in.mtlx> [--material <name>] [--export-mtlx <out.mtlx>] [--hlsl <out.hlsl>]\n"
		"       PrismLabCLI --export-mtlx <out.mtlx> [--sample copper]\n"
		"       PrismLabCLI --cache-lines <type name part | all> [--cache-line-bytes <bytes>]\n";

	struct Arguments
	{
		const char* m_ImportPath = nullptr;
		const char* m_ExportPath = nullptr;
		const char* m_HlslPath = nullptr;
		const char* m_Material = "";
		const char* m_Sample = "copper";
	};

	// True when both names lead to the same file, whether or not it exists yet. False when one of them is not given.
	bool IsSameFile(const char* first, const char* second)
	{
		if (first == nullptr || second == nullptr)
		{
			return false;
		}

		const std::filesystem::path firstPath(reinterpret_cast<const char8_t*>(first));
		const std::filesystem::path secondPath(reinterpret_cast<const char8_t*>(second));
		std::error_code error;

		if (std::filesystem::equivalent(firstPath, secondPath, error))
		{
			return true;
		}

		// resolved as far as it exists: a linked folder gives one file two names
		const std::filesystem::path firstFull =
			std::filesystem::weakly_canonical(std::filesystem::absolute(firstPath, error), error).lexically_normal();

		const std::filesystem::path secondFull =
			std::filesystem::weakly_canonical(std::filesystem::absolute(secondPath, error), error).lexically_normal();

#if defined(_WIN32)
		// names that differ only in case are one file, also before it exists
		return CompareStringOrdinal(firstFull.c_str(), -1, secondFull.c_str(), -1, TRUE) == CSTR_EQUAL;
#else
		return firstFull == secondFull;
#endif
	}

	// Atomic, like the editor's saves: a failed export never leaves half a file where a good one was, nor a temporary file
	// beside it, since the same command makes the content again. Prints why it failed.
	bool WriteFile(const char* path, const std::string& text)
	{
		const std::span<const u8> bytes(reinterpret_cast<const u8*>(text.data()), text.size());
		const platform::PlatformStatus status =
			platform::WriteFileAtomically(path, bytes, platform::FailedReplaceOp::REMOVE_TEMPORARY);

		if (status == platform::PlatformStatus::OK)
		{
			return true;
		}

		std::fprintf(stderr, "error: cannot write %s: %s\n", path, platform::GetPlatformStatusName(status));

		return false;
	}

	void PrintReport(const material::Report& report)
	{
		static const char* const SEVERITY_NAMES[] = { "info", "warning", "error" };

		for (const material::Message& message : report.m_Messages)
		{
			std::fprintf(stderr, "%s: %s\n", SEVERITY_NAMES[static_cast<u32>(message.m_Severity)], message.m_Text.c_str());
		}
	}

	bool Compile(const material::MaterialDescription& description, const material::NodeCatalog& catalogue, std::string& hlsl)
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

		material::IR ir;
		std::vector<material::Diagnostic> diagnostics;
		isOk = isOk &&
			material::Lower(g, catalogue, defaults, { .m_BakeDefaults = true }, ir, diagnostics);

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
			// the file is read on its own: it declares the texture slots it samples
			const material::HLSLOptions options = { .m_DeclareTextures = true };
			hlsl = material::EmitHLSL(ir, options);
		}

		graph::DestroyGraph(g);

		return isOk;
	}

	// How far --import-mtlx got. After COMPILE_FAILED the description is still usable: --export-mtlx converts it, and the exit
	// code is 1.
	enum class ImportResult : u8
	{
		FAILED,
		COMPILE_FAILED,
		COMPILED,
	};

	// --import-mtlx: imports the file into `description`, compiles it and writes the HLSL when asked.
	[[nodiscard]] ImportResult ImportAndCompile
	(
		const Arguments& arguments,
		const material::NodeCatalog& catalogue,
		material::MaterialDescription& description
	)
	{
		std::string text;

		if (!platform::TryReadWholeFile(arguments.m_ImportPath, text, material::MAXIMUM_MATERIALX_FILE_BYTES))
		{
			std::fprintf(stderr, "error: cannot read %s\n", arguments.m_ImportPath);

			return ImportResult::FAILED;
		}

		material::Report report;
		const bool isImported =
			material::ImportMaterialX(text, catalogue, { .m_MaterialName = arguments.m_Material }, description, report);

		PrintReport(report);

		if (!isImported)
		{
			return ImportResult::FAILED;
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
			// scripts and CI read the exit code: the header promises 1 for a failed operation
			return ImportResult::COMPILE_FAILED;
		}

		if (arguments.m_HlslPath == nullptr)
		{
			return ImportResult::COMPILED;
		}

		const bool isHlslWritten = WriteFile(arguments.m_HlslPath, hlsl);

		if (!isHlslWritten)
		{
			return ImportResult::FAILED;
		}

		return ImportResult::COMPILED;
	}

	// --export-mtlx: writes `description` as MaterialX. False on failure.
	bool ExportDescription
	(
		const Arguments& arguments,
		const material::NodeCatalog& catalogue,
		const material::MaterialDescription& description
	)
	{
		std::string text;
		material::Report exportReport;
		const bool isExported = material::ExportMaterialX(description, catalogue, text, exportReport);

		PrintReport(exportReport);

		if (!isExported)
		{
			std::fprintf(stderr, "error: cannot write %s\n", arguments.m_ExportPath);

			return false;
		}

		const bool isWritten = WriteFile(arguments.m_ExportPath, text);

		if (!isWritten)
		{
			return false;
		}

		std::printf("exported %s\n", arguments.m_ExportPath);

		return true;
	}

	int RunMaterialX(const Arguments& arguments)
	{
		reflect::Registry registry = reflect::MakeRegistry();
		material::NodeCatalog catalogue;
		std::string errors;

		material::RegisterNodeRecords(registry);

		if (!material::BuildNodeCatalog(registry, catalogue, &errors))
		{
			std::fprintf(stderr, "error: this build has no material node catalogue\n%s", errors.c_str());

			return EXIT_FAILED;
		}

		material::MaterialDescription description;
		bool isCompileFailed = false;

		if (arguments.m_ImportPath)
		{
			const ImportResult imported = ImportAndCompile(arguments, catalogue, description);

			if (imported == ImportResult::FAILED)
			{
				return EXIT_FAILED;
			}

			isCompileFailed = imported == ImportResult::COMPILE_FAILED;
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

		if (arguments.m_ExportPath != nullptr)
		{
			const bool isExportDone = ExportDescription(arguments, catalogue, description);

			if (!isExportDone)
			{
				return EXIT_FAILED;
			}
		}

		return isCompileFailed ? EXIT_FAILED : EXIT_OK;
	}

	// The report over every module this program links; the editor's own types are not among them.
	int RunCacheLineReport(const std::string& filter, u32 lineBytes)
	{
		reflect::Registry registry = reflect::MakeRegistry();
		std::string errors;
		scene::RegisterSceneReflection(registry);
		cli::RegisterCLIReflection(registry);
		material::RegisterNodeRecords(registry);
		render::RegisterRenderReflection(registry);

		if (!reflect::FinalizeRegistry(registry, &errors))
		{
			std::fprintf(stderr, "error: reflection registry: %s\n", errors.c_str());

			return EXIT_FAILED;
		}

		const std::string report = reflect::CacheLineReport(registry, filter, lineBytes);

		if (report.empty())
		{
			std::fprintf(stderr, "error: no reflected struct matches %s, or the line size is 0\n", filter.c_str());

			return EXIT_FAILED;
		}

		std::fputs(report.c_str(), stdout);

		return EXIT_OK;
	}

	// Flags generated from cli::CLIOptions (Source/Reflect/CommandLine.h); the spellings of the usage text stay as aliases.
	int ParseReflected(int argc, char** argv, cli::CLIOptions& storage, Arguments& arguments)
	{
		reflect::Registry registry = reflect::MakeRegistry();
		std::string errors;

		cli::RegisterCLIReflection(registry);

		if (!reflect::FinalizeRegistry(registry, &errors))
		{
			std::fprintf(stderr, "error: reflection registry: %s\n", errors.c_str());

			return EXIT_FAILED;
		}

		const reflect::CommandLineTarget targets[] =
		{
			{
				.m_Prefix = "cli",
				.m_TypeName = "cli::CLIOptions",
				.m_Object = &storage,
			},
		};

		// The paths of the engine are UTF-8, which argv is not on Windows.
		const std::vector<std::string> utf8Arguments = platform::ReadUTF8Arguments(argc, argv);
		std::vector<const char*> argumentTexts;

		for (const std::string& argument : utf8Arguments)
		{
			argumentTexts.push_back(argument.c_str());
		}

		const int argumentCount = static_cast<int>(argumentTexts.size());
		const reflect::CommandLineResult result =
			reflect::ParseCommandLine(registry, argumentCount, argumentTexts.data(), targets, cli::CLIFlagAliases());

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

		// An argument no flag takes is a mistake in the command line (a forgotten flag name, a flag with one dash): going on
		// would export the built-in sample over the output file and report success.
		if (!result.m_Positional.empty())
		{
			std::fprintf(stderr, "error: unexpected argument %s\n%s", result.m_Positional.front().c_str(), USAGE);

			return EXIT_USAGE;
		}

		// The same for a lost file name: an import would become the sample, an output would not be written.
		const char* const flagWithoutName = cli::FindFlagWithoutFileName(argc, argv, storage);

		if (flagWithoutName != nullptr)
		{
			std::fprintf(stderr, "error: %s needs a file name\n%s", flagWithoutName, USAGE);

			return EXIT_USAGE;
		}

		if (storage.m_ShowsVersion)
		{
			std::printf("PrismLabCLI %s\n", app::Version());

			return EXIT_OK;
		}

		arguments.m_ImportPath = storage.m_ImportMtlx.empty() ? nullptr : storage.m_ImportMtlx.c_str();

		arguments.m_ExportPath = storage.m_ExportMtlx.empty() ? nullptr : storage.m_ExportMtlx.c_str();

		arguments.m_HlslPath = storage.m_Hlsl.empty() ? nullptr : storage.m_Hlsl.c_str();
		arguments.m_Material = storage.m_Material.c_str();
		arguments.m_Sample = storage.m_Sample.c_str();

		return -1;
	}
} // namespace

int main(int argc, char** argv)
{
	Arguments arguments;
	cli::CLIOptions storage;
	const int parseResult = ParseReflected(argc, argv, storage, arguments);

	if (parseResult >= 0)
	{
		return parseResult;
	}

	if (!storage.m_CacheLines.empty())
	{
		return RunCacheLineReport(storage.m_CacheLines, storage.m_CacheLineBytes);
	}

	if (arguments.m_HlslPath && !arguments.m_ImportPath)
	{
		std::fprintf(stderr, "error: --hlsl needs --import-mtlx\n%s", USAGE);

		return EXIT_USAGE;
	}

	const bool isHlslOverImport = IsSameFile(arguments.m_HlslPath, arguments.m_ImportPath);
	const bool isHlslOverExport = IsSameFile(arguments.m_HlslPath, arguments.m_ExportPath);

	if (isHlslOverImport || isHlslOverExport)
	{
		std::fprintf(stderr, "error: --hlsl names the same file as %s\n", isHlslOverImport ? "the input" : "--export-mtlx");

		return EXIT_USAGE;
	}

	// A name without its file is a forgotten --import-mtlx: the built-in sample would replace the output file.
	if (arguments.m_Material[0] != '\0' && !arguments.m_ImportPath)
	{
		std::fprintf(stderr, "error: --material needs --import-mtlx\n%s", USAGE);

		return EXIT_USAGE;
	}

	if (!arguments.m_ImportPath && !arguments.m_ExportPath)
	{
		std::printf("%s", USAGE);

		return argc >= 2 ? EXIT_USAGE : EXIT_OK;
	}

	return RunMaterialX(arguments);
}
