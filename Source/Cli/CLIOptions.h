// Source/Cli/CLIOptions.h
// The command line of prismlab_cli as one reflected struct: Source/Reflect turns the fields into flags
// (--cli.import-mtlx=in.mtlx, --help). The spellings in the usage text (--import-mtlx in.mtlx, --version) are aliases listed
// in main.cpp. Attributes read by reflect::ParseCommandLine: tooltip.

#pragma once

#include <span>
#include <string>

#include "Core/BasicTypes.h"
#include "Reflect/CacheLines.h"
#include "Reflect/CommandLine.h"
#include "Reflect/MetaTags.h"

namespace cli
{
	META_STRUCT(options)
	struct CLIOptions
	{
		META_PROPERTY(tooltip = "Print the version and exit")
		bool m_ShowsVersion = false;

		META_PROPERTY(tooltip = "MaterialX file to read, compile and report on")
		std::string m_ImportMtlx;

		META_PROPERTY
		(
			tooltip =
				"Write the material as MaterialX (a conversion to open_pbr_surface) to this file"
		)
		std::string m_ExportMtlx;

		META_PROPERTY(tooltip = "Write the compiled HLSL text to this file")
		std::string m_Hlsl;

		META_PROPERTY(tooltip = "Name of the material to read when the file holds several")
		std::string m_Material;

		META_PROPERTY(tooltip = "Built-in sample material to export when no file is imported")
		std::string m_Sample = "copper";

		META_PROPERTY
		(
			tooltip =
				"Report the cache-line use of reflected structs whose name holds this text, or of all"
		)
		std::string m_CacheLines;

		META_PROPERTY(tooltip = "Cache line size of the report, in bytes")
		u32 m_CacheLineBytes = reflect::DEFAULT_CACHE_LINE_BYTES;
	};
} // namespace cli

namespace reflect
{
	struct Registry;
} // namespace reflect

namespace cli
{
	// The spellings of prismlab_cli's usage text (--import-mtlx in.mtlx, --version) as aliases of the reflected --cli.* flags.
	std::span<const reflect::CommandLineAlias> CLIFlagAliases();

	// Adds CLIOptions to `registry` (before FinalizeRegistry); the generated registration code is part of every build.
	void RegisterCLIReflection(reflect::Registry& registry);
} // namespace cli
