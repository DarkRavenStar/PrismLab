// Source/CLI/Tests/CLIOptionsTests.cpp
// The command line of PrismLabCLI: the reflected CLIOptions parsed by reflect::ParseCommandLine with the usage text's aliases.
//
// What is checked:
//   - main() turns a failed parse into exit code 2. The CTest case prismlab_cli_unknown_flag runs the real program for that.
//   - Here the parse itself is checked.
//
// Editor flags:
//   - The editor's --ui-scale and --scene belong to PrismLabEditor (Editor/Tests/UIScaleTests.cpp).
//   - So for the CLI they are unknown flags.

#include <string>
#include <vector>

#include "doctest/doctest.h"

#include "CLI/CLIOptions.h"
#include "Reflect/CommandLine.h"
#include "Reflect/Registry.h"

namespace
{
	constexpr u32 CUSTOM_CACHE_LINE_BYTES = 128;

	struct Parsed
	{
		cli::CLIOptions m_Options;
		reflect::CommandLineResult m_Result;
	};

	const reflect::Registry& CommandLineRegistry()
	{
		static const reflect::Registry registry = []
		{
			reflect::Registry created = reflect::MakeRegistry();
			std::string errors;
			cli::RegisterCLIReflection(created);
			REQUIRE_MESSAGE(reflect::FinalizeRegistry(created, &errors), errors);

			return created;
		}();

		return registry;
	}

	// Parses `arguments` (without the program name) the way PrismLabCLI's main does.
	Parsed Parse(const std::vector<const char*>& arguments)
	{
		Parsed parsed;
		std::vector<const char*> argv = { "PrismLabCLI" };
		argv.insert(argv.end(), arguments.begin(), arguments.end());
		const reflect::CommandLineTarget targets[] =
		{
			{
				.m_Prefix = "cli",
				.m_TypeName = "cli::CLIOptions",
				.m_Object = &parsed.m_Options,
			},
		};

		parsed.m_Result = reflect::ParseCommandLine
		(
			CommandLineRegistry(),
			static_cast<int>(argv.size()),
			argv.data(),
			targets,
			cli::CLIFlagAliases()
		);

		return parsed;
	}
} // namespace

TEST_CASE("CLIOptions without arguments keep their defaults")
{
	const Parsed parsed = Parse({});
	CHECK(parsed.m_Result.m_IsOk);
	CHECK_FALSE(parsed.m_Result.m_WantsHelp);
	CHECK_FALSE(parsed.m_Options.m_ShowsVersion);
	CHECK(parsed.m_Options.m_ImportMtlx.empty());
	CHECK(parsed.m_Options.m_ExportMtlx.empty());
	CHECK(parsed.m_Options.m_Hlsl.empty());
	CHECK(parsed.m_Options.m_Material.empty());
	CHECK(parsed.m_Options.m_Sample == "copper");
	CHECK(parsed.m_Options.m_CacheLines.empty());
	CHECK(parsed.m_Options.m_CacheLineBytes == reflect::DEFAULT_CACHE_LINE_BYTES);
}

TEST_CASE("CLIOptions read the spellings of the usage text")
{
	const Parsed parsed = Parse
	(
		{
			"--import-mtlx",
			"in.mtlx",
			"--export-mtlx",
			"out.mtlx",
			"--hlsl",
			"out.hlsl",
			"--material",
			"Copper",
			"--sample",
			"gold",
		}
	);

	REQUIRE(parsed.m_Result.m_IsOk);
	CHECK(parsed.m_Options.m_ImportMtlx == "in.mtlx");
	CHECK(parsed.m_Options.m_ExportMtlx == "out.mtlx");
	CHECK(parsed.m_Options.m_Hlsl == "out.hlsl");
	CHECK(parsed.m_Options.m_Material == "Copper");
	CHECK(parsed.m_Options.m_Sample == "gold");
}

TEST_CASE("CLIOptions read the reflected --cli.* spelling and --flag=value")
{
	const Parsed parsed = Parse({ "--cli.import-mtlx=a.mtlx", "--hlsl=b.hlsl", "--version" });
	REQUIRE(parsed.m_Result.m_IsOk);
	CHECK(parsed.m_Options.m_ImportMtlx == "a.mtlx");
	CHECK(parsed.m_Options.m_Hlsl == "b.hlsl");
	CHECK(parsed.m_Options.m_ShowsVersion);
}

TEST_CASE("CLIOptions cache-line flags take a name and a number of bytes")
{
	const Parsed parsed = Parse({ "--cache-lines", "cli::", "--cache-line-bytes", "128" });
	REQUIRE(parsed.m_Result.m_IsOk);
	CHECK(parsed.m_Options.m_CacheLines == "cli::");
	CHECK(parsed.m_Options.m_CacheLineBytes == CUSTOM_CACHE_LINE_BYTES);
	CHECK_FALSE(Parse({ "--cache-line-bytes", "many" }).m_Result.m_IsOk);
}

TEST_CASE("CLIOptions --help is reported, not an error")
{
	const Parsed parsed = Parse({ "--help" });
	CHECK(parsed.m_Result.m_IsOk);
	CHECK(parsed.m_Result.m_WantsHelp);
	const reflect::CommandLineTarget targets[] =
	{
		{
			.m_Prefix = "cli",
			.m_TypeName = "cli::CLIOptions",
			.m_Object = nullptr,
		},
	};

	CHECK(reflect::CommandLineHelp(CommandLineRegistry(), targets).find("--cli.import-mtlx") != std::string::npos);
}

TEST_CASE("CLIOptions an unknown flag fails the parse and names the flag (main exits with 2)")
{
	const Parsed parsed = Parse({ "--no-such-flag" });
	CHECK_FALSE(parsed.m_Result.m_IsOk);
	CHECK(parsed.m_Result.m_Error.find("no-such-flag") != std::string::npos);
}

TEST_CASE("CLIOptions the editor's --ui-scale and --scene are not CLI flags")
{
	const Parsed uiScale = Parse({ "--ui-scale", "2" });
	CHECK_FALSE(uiScale.m_Result.m_IsOk);
	CHECK(uiScale.m_Result.m_Error.find("ui-scale") != std::string::npos);

	const Parsed scene = Parse({ "--scene=stress" });
	CHECK_FALSE(scene.m_Result.m_IsOk);
	CHECK(scene.m_Result.m_Error.find("scene") != std::string::npos);
}

TEST_CASE("CLIOptions a flag that needs a value and has none fails the parse")
{
	CHECK_FALSE(Parse({ "--import-mtlx" }).m_Result.m_IsOk);
}

TEST_CASE("CLIOptions keep the fields set before a bad flag")
{
	const Parsed parsed = Parse({ "--hlsl", "out.hlsl", "--bogus" });
	CHECK_FALSE(parsed.m_Result.m_IsOk);
	CHECK(parsed.m_Options.m_Hlsl == "out.hlsl");
}
