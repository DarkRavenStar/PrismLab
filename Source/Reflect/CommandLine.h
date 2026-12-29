// Source/Reflect/CommandLine.h
// Command-line flags generated from reflected structs.
//
// Flags:
//   - --<prefix>.<field-name>=<value>.
//   - --help comes from the `tooltip` attribute, range checks from `min` / `max`.
//
// Plain records in, a plain result out; free functions over the registry's type tables.
// No globals.
//
// USAGE:
//   editor::Options options;                                    // a reflected struct (META_STRUCT)
//   const reflect::CommandLineTarget targets[] = { { "editor", "editor::Options", &options } };
//   const reflect::CommandLineAlias aliases[] = { { "scene", "editor.scene" } };   // --scene=pbr still works
//   reflect::CommandLineResult result = reflect::ParseCommandLine(registry, argc, argv, targets, aliases);
//   if (result.m_WantsHelp) { std::puts(reflect::CommandLineHelp(registry, targets).c_str()); }
//   if (!result.m_IsOk) { std::fprintf(stderr, "%s\n", result.m_Error.c_str()); }
//
// Flag names:
//   - The field name without the `m_` prefix, CamelCase turned into kebab-case.
//     "m_WorkerThreadCount" -> "worker-thread-count".
//   - A nested struct field adds a path segment (--editor.zoom.min=0.5).
//
// Values:
//   - A bool takes no value (--editor.is-smoke) or true/false/1/0/on/off/yes/no.
//   - Both "--flag=value" and "--flag value" are accepted.
//   - After a bare bool flag, a next word that reads as a bool is its value, not a positional argument.
//   - Enums take a value name (case-insensitive) or a number: a declared value.
//   - A Flags enum takes any number that fits, for a combination.
//
// Limits: arrays and vectors are not supported (the parse reports it).
//
// Who calls it: Source/Editor/EditorArguments.cpp and Source/CLI/Main.cpp (their option structs), tests.

#pragma once

#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "Core/BasicTypes.h"
#include "Reflect/Registry.h"

namespace reflect
{
	// One option group: flags starting with `m_Prefix` + '.' write into `m_Object`, which is a `m_TypeName` struct.
	struct CommandLineTarget
	{
		std::string_view m_Prefix;
		std::string_view m_TypeName;
		void* m_Object = nullptr;
	};

	// An alias, another spelling of a flag: "--<m_Flag>" means "--<m_Target>" ("jobs" -> "jobs.worker-thread-count").
	struct CommandLineAlias
	{
		std::string_view m_Flag;
		std::string_view m_Target;
	};

	struct CommandLineResult
	{
		bool m_IsOk = true;
		bool m_WantsHelp = false; // --help was seen
		std::string m_Error; // first problem, one line, when !m_IsOk
		// The first flag whose value was given and is empty (a script's variable that is not set), as written; text fields take it.
		std::string m_FlagWithoutValue;
		std::vector<std::string> m_Positional; // arguments that do not start with "--"
	};

	// argv[0] is skipped. Stops at the first error; fields set before it keep their values.
	[[nodiscard]] CommandLineResult ParseCommandLine
	(
		const Registry& registry,
		int argc,
		const char* const* argv,
		std::span<const CommandLineTarget> targets,
		std::span<const CommandLineAlias> aliases = {}
	);

	// One line per settable flag: "--prefix.name=<type>  tooltip [min..max]", recursing into nested structs.
	std::string CommandLineHelp(const Registry& registry, std::span<const CommandLineTarget> targets);

	// "m_WorkerThreadCount" -> "worker-thread-count"; an acronym stays one word: "m_UIScale" -> "ui-scale", "m_HasBC7" -> "has-bc7".
	std::string FlagNameOfField(std::string_view fieldName);
} // namespace reflect
