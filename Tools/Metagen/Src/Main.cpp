// Tools/Metagen/Src/Main.cpp
// metagen command line. Every option and usage: Docs/Metagen/README.md.
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <string>

#include "Metagen.h"
#include "SourceHash.h"

namespace
{
	constexpr int EXIT_USAGE = 2;

	const char* const USAGE =
		"usage: Metagen --out-dir <dir> [options] <inputs...> [@response-file]\n"
		"  inputs                 C++ headers with META_* tags and .meta table files\n"
		"  --out-dir <dir>        where <stem>.meta.cpp, <target>.registry.meta.cpp and the cache go\n"
		"  --target <name>        CMake target name; generated function MetaRegister_<name> (default: metagen)\n"
		"  --include-root <dir>   include inputs under <dir> by their relative path (default: absolute paths)\n"
		"  --depfile <file>       write a Makefile-style depfile for <stamp>\n"
		"  --stamp <file>         touch <file> after every successful run\n"
		"  --jobs <n>             worker threads (default: hardware threads)\n"
		"  --no-cache             ignore and do not write the cache manifest\n"
		"  --check                write nothing; exit 1 when an output is stale\n"
		"  --hlsl-header <file>   also write every .Hlsl struct as one HLSL include (the shaders include it, nothing is hand-copied)\n"
		"  --list-outputs         print \"<input><TAB><output file>\" for every output a run would write, then exit (nothing is read or written)\n"
		"  --expect-output <input> <file>  (repeatable) the name the build system declared for an output; a different name is an error\n"
		"  --time                 print timing and counts\n"
		"  -v, --verbose          print every written file\n"
		"  --version\n"
		"  --source-hash          print the hash of the sources this program was built from (Tools/Common/SourceHash.cmake)\n";

	bool ReadResponseFile(const char* path, std::vector<std::string>& args)
	{
		std::FILE* file = std::fopen(path, "rb");

		if (!file)
		{
			return false;
		}

		std::string text;
		char buffer[4096];
		size_t got = 0;

		while ((got = std::fread(buffer, 1, sizeof(buffer), file)) > 0)
		{
			text.append(buffer, got);
		}

		std::fclose(file);
    // One argument per line or separated by spaces; "quoted" arguments may contain spaces.
		std::string current;
		bool quoted = false;
		bool any = false;

		for (char c : text)
		{
			if (c == '"')
			{
				quoted = !quoted;
				any = true;
			}
			else if (!quoted && (c == ' ' || c == '\n' || c == '\r' || c == '\t'))
			{
				if (any)
				{
					args.push_back(current);
				}

				current.clear();
				any = false;
			}
			else
			{
				current.push_back(c);
				any = true;
			}
		}

		if (any)
		{
			args.push_back(current);
		}

		return true;
	}

	// The options and switches one command line sets.
	struct CommandLine
	{
		metagen::RunOptions m_Options;
		bool m_PrintTime = false;
		bool m_IsListOutputs = false;
	};

	// Replaces every @response-file argument by the arguments inside it. Returns false when a file cannot be read.
	bool ExpandArguments(int argc, char** argv, std::vector<std::string>& args)
	{
		for (int i = 1; i < argc; ++i)
		{
			if (argv[i][0] != '@')
			{
				args.emplace_back(argv[i]);
				continue;
			}

			if (!ReadResponseFile(argv[i] + 1, args))
			{
				std::fprintf(stderr, "Metagen: error: cannot read response file %s\n", argv[i] + 1);

				return false;
			}
		}

		return true;
	}

	// True for the options that take one value.
	bool IsValueOption(const std::string& argument)
	{
		return argument == "--out-dir" ||
			argument == "--target" ||
			argument == "--include-root" ||
			argument == "--depfile" ||
			argument == "--stamp" ||
			argument == "--jobs" ||
			argument == "--hlsl-header";
	}

	// Stores the value of a value option in the run options.
	void ApplyValueOption(const std::string& name, const std::string& value, metagen::RunOptions& options)
	{
		if (name == "--out-dir")
		{
			options.m_OutputDirectory = value;
		}
		else if (name == "--target")
		{
			options.m_Target = value;
		}
		else if (name == "--include-root")
		{
			options.m_IncludeRoot = value;
		}
		else if (name == "--depfile")
		{
			options.m_Depfile = value;
		}
		else if (name == "--stamp")
		{
			options.m_Stamp = value;
		}
		else if (name == "--jobs")
		{
			options.m_JobCount = static_cast<unsigned>(std::strtoul(value.c_str(), nullptr, 10));
		}
		else if (name == "--hlsl-header")
		{
			options.m_HlslHeader = value;
		}
	}

	// Sets a switch that takes no value. Returns false when the argument is not such a switch.
	bool ApplyFlag(const std::string& argument, CommandLine& commandLine)
	{
		if (argument == "--list-outputs")
		{
			commandLine.m_IsListOutputs = true;
		}
		else if (argument == "--no-cache")
		{
			commandLine.m_Options.m_UseCache = false;
		}
		else if (argument == "--check")
		{
			commandLine.m_Options.m_IsCheckOnly = true;
		}
		else if (argument == "--time")
		{
			commandLine.m_PrintTime = true;
		}
		else if (argument == "-v" || argument == "--verbose")
		{
			commandLine.m_Options.m_IsVerbose = true;
		}
		else
		{
			return false;
		}

		return true;
	}

	// Handles the argument at `index` (and the values after it). Returns false when the program must stop; exitCode is its result.
	bool ParseArgument(const std::vector<std::string>& args, size_t& index, CommandLine& commandLine, int& exitCode)
	{
		const std::string& argument = args[index];

		if (IsValueOption(argument))
		{
			if (index + 1 >= args.size())
			{
				std::fprintf(stderr, "Metagen: error: %s needs a value\n", argument.c_str());
				exitCode = EXIT_USAGE;

				return false;
			}

			ApplyValueOption(argument, args[++index], commandLine.m_Options);

			return true;
		}

		if (argument == "--expect-output")
		{
			if (index + 2 >= args.size())
			{
				std::fprintf(stderr, "Metagen: error: --expect-output needs an input and a file\n");
				exitCode = EXIT_USAGE;

				return false;
			}

			commandLine.m_Options.m_ExpectedOutputs.emplace_back(args[index + 1], args[index + 2]);
			index += 2;

			return true;
		}

		if (ApplyFlag(argument, commandLine))
		{
			return true;
		}

		if (argument == "--version")
		{
			std::printf("%.*s\n", static_cast<int>(metagen::TOOL_VERSION.size()), metagen::TOOL_VERSION.data());

			exitCode = 0;

			return false;
		}

		if (argument == "--source-hash")
		{
			std::puts(TOOL_SOURCE_HASH);
			exitCode = 0;

			return false;
		}

		if (argument == "-h" || argument == "--help")
		{
			std::fputs(USAGE, stdout);
			exitCode = 0;

			return false;
		}

		const bool hasArgument = !argument.empty();
		const char firstCharacter = hasArgument ? argument[0] : '\0';

		if (firstCharacter == '-')
		{
			std::fprintf(stderr, "Metagen: error: unknown option %s\n%s", argument.c_str(), USAGE);
			exitCode = EXIT_USAGE;

			return false;
		}

		commandLine.m_Options.m_Inputs.push_back(argument);

		return true;
	}
} // namespace

int main(int argc, char** argv)
{
	std::vector<std::string> args;

	if (!ExpandArguments(argc, argv, args))
	{
		return EXIT_USAGE;
	}

	CommandLine commandLine;
	commandLine.m_Options.m_ToolHash = TOOL_SOURCE_HASH;
	int exitCode = 0;

	for (size_t i = 0; i < args.size(); ++i)
	{
		if (!ParseArgument(args, i, commandLine, exitCode))
		{
			return exitCode;
		}
	}

	const metagen::RunOptions& options = commandLine.m_Options;

	if (options.m_OutputDirectory.empty())
	{
		std::fputs(USAGE, stderr);

		return EXIT_USAGE;
	}

	if (commandLine.m_IsListOutputs)
	{
		return metagen::ListOutputs(options, stdout);
	}

	metagen::RunStats stats;
	const int code = metagen::Run(options, stats);

	if (commandLine.m_PrintTime)
	{
		std::printf
		(
			"Metagen: %u files, %u cache hits, %u parsed, %u written, %u errors, %.3f ms\n",
			stats.m_FileCount,
			stats.m_CacheHits,
			stats.m_ParsedCount,
			stats.m_WrittenCount,
			stats.m_Errors,
			stats.m_Seconds * 1000.0
		);
	}

	return code;
}
