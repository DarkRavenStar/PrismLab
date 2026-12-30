// Tools/Lint/Src/Main.cpp
// PrismLabLint: the C++ engine of the rules of Tools/LintRules.toml (see Docs/Lint/README.md).
//
// Usage: PrismLabLint [--root <repo>] [--config <LintRules.toml>] [--only a,b] [--file <paths...> | --staged | --changed]
//                      [--update-baseline | --init-baseline | --function-baseline] [--threads N] [--benchmark] [--no-cache]
//                      [--all-matches] [--protocol N] [--version] [--source-hash] [--dump]
//
// Exit codes: 0 every rule passed, 1 a rule failed, 2 a configuration or usage error.

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <map>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#include "LintConfig.h"
#include "LintEngine.h"
#include "SIMDScan.h"
#include "SourceHash.h"
#include "ToolTypes.h"

#ifdef _WIN32
#include <fcntl.h>
#include <io.h>

#define PRISMLINT_POPEN _popen
#define PRISMLINT_PCLOSE _pclose
#define PRISMLINT_POPEN_READ "rb" // binary: staged texts keep their bytes
#else
#define PRISMLINT_POPEN popen
#define PRISMLINT_PCLOSE pclose
#define PRISMLINT_POPEN_READ "r"
#endif

namespace
{
	constexpr int EXIT_PASS = 0;
	constexpr int EXIT_VIOLATIONS = 1;
	constexpr int EXIT_USAGE = 2;
	constexpr std::string_view RULES_FILE = "Tools/LintRules.toml";
	// the incremental cache below the root (Tools/Bin is git-ignored)
	constexpr std::string_view CACHE_FILE = "Tools/Bin/.lint_cache.bin";
	constexpr std::size_t PIPE_CHUNK_BYTES = 65536; // read size of git's output
	// `git ls-files --stage` mode of a submodule entry
	constexpr std::string_view GITLINK_MODE = "160000 ";
	constexpr double MILLISECONDS_PER_SECOND = 1000.0;

	struct Arguments
	{
		std::filesystem::path m_Root;
		std::filesystem::path m_Config;
		prismlint::RunOptions m_Run;
		bool m_IsStaged = false;
		bool m_IsChanged = false;
		bool m_IsBenchmark = false;
		bool m_IsCacheOff = false;
		bool m_IsAllMatches = false;
		bool m_IsVersion = false;
		bool m_IsSourceHash = false;
		bool m_IsHelp = false;
		int m_Protocol = 0; // 0: not checked
	};

	constexpr const char* USAGE =
		"usage: PrismLabLint [--root <repo>] [--config <LintRules.toml>] [--only rule,rule]\n"
		"                     [--file <paths...> | --staged | --changed]\n"
		"                     [--update-baseline | --init-baseline] [--threads N] [--benchmark] [--no-cache] [--protocol N] [--version]\n"
		"                     [--source-hash]\n"
		"--no-cache neither reads nor writes Tools/Bin/.lint_cache.bin (the findings of unchanged files): a full cold run.\n"
		"--source-hash prints the hash of the sources this program was built from (Tools/Common/SourceHash.cmake).\n"
		"--all-matches also prints the matches of a rule within its max_uses (--changed does); an editor uses it with --file.\n"
		"--update-baseline rewrites the baselines of the selected rules (rows only shrink or go; a missing file is an error);\n"
		"--init-baseline also creates a missing one. Both read the whole tree (no --file / --staged).\n"
		"Runs hot_containers, function_length, local_types, control_nesting, acronyms, header_comment_spacing, [[regex_rules]] and\n"
		"nested_anonymous_namespaces (CodeFormat's pass, linked in) of Tools/LintRules.toml.\n"
		"Exit codes: 0 pass, 1 lint failures, 2 configuration or usage error.\n";

	void SplitList(std::string_view text, std::vector<std::string>& out)
	{
		std::size_t start = 0;

		while (start <= text.size())
		{
			const std::size_t comma = std::min(text.find(',', start), text.size());

			if (comma > start)
			{
				out.emplace_back(text.substr(start, comma - start));
			}

			start = comma + 1;
		}
	}

	// The value after an option, or false when it is missing.
	bool TakeValue(int argc, char** argv, int& i, std::string& value)
	{
		if (i + 1 >= argc)
		{
			return false;
		}

		value = argv[++i];

		return true;
	}

	bool ParseOption(int argc, char** argv, int& i, Arguments& arguments, std::string& error)
	{
		const std::string_view option = argv[i];
		std::string value;

		if (option == "--dump")
		{
			arguments.m_Run.m_IsDump = true;

			return true;
		}

		if (option == "--function-baseline")
		{
			arguments.m_Run.m_PrintFunctionBaseline = true;
			arguments.m_Run.m_Only = { "function_length" };

			return true;
		}

		if (option == "--update-baseline" || option == "--init-baseline")
		{
			arguments.m_Run.m_UpdateBaseline = true;
			arguments.m_Run.m_InitBaseline |= option == "--init-baseline";

			return true;
		}

		if (option == "--staged" ||
			option == "--changed" ||
			option == "--benchmark" ||
			option == "--no-cache" ||
			option == "--all-matches" ||
			option == "--version" ||
			option == "--source-hash" ||
			option == "--help" ||
			option == "-h")
		{
			arguments.m_IsStaged |= option == "--staged";
			arguments.m_IsChanged |= option == "--changed";
			arguments.m_IsBenchmark |= option == "--benchmark";
			arguments.m_IsCacheOff |= option == "--no-cache";
			arguments.m_IsAllMatches |= option == "--all-matches";
			arguments.m_IsVersion |= option == "--version";
			arguments.m_IsSourceHash |= option == "--source-hash";
			arguments.m_IsHelp |= option == "--help" || option == "-h";

			return true;
		}

		if (option == "--file")
		{
			arguments.m_Run.m_HasFileFilter = true;

			while (i + 1 < argc)
			{
				const bool isOption = std::string_view(argv[i + 1]).starts_with("--");

				if (isOption)
				{
					break;
				}

				arguments.m_Run.m_Files.emplace_back(argv[++i]);
			}

			return true;
		}

		if (!TakeValue(argc, argv, i, value))
		{
			error = "unknown option or missing value: " + std::string(option);

			return false;
		}

		if (option == "--root")
		{
			arguments.m_Root = value;
		}
		else if (option == "--config")
		{
			arguments.m_Config = value;
		}
		else if (option == "--only")
		{
			SplitList(value, arguments.m_Run.m_Only);
		}
		else if (option == "--threads")
		{
			arguments.m_Run.m_Workers = static_cast<u32>(std::strtoul(value.c_str(), nullptr, 10));
		}
		else if (option == "--protocol")
		{
			arguments.m_Protocol = std::atoi(value.c_str());
		}
		else
		{
			error = "unknown option " + std::string(option);

			return false;
		}

		return true;
	}

	// The nearest folder at or above `start` that holds Tools/LintRules.toml, or empty.
	std::filesystem::path FindRoot(std::filesystem::path start)
	{
		std::error_code code;

		for (; !start.empty(); start = start.parent_path())
		{
			if (std::filesystem::is_regular_file(start / RULES_FILE, code))
			{
				return start;
			}

			if (start == start.parent_path())
			{
				break;
			}
		}

		return {};
	}

	// A --file path as the rules list it: relative to the root, forward slashes.
	std::string RepositoryRelative(const std::filesystem::path& root, const std::string& name)
	{
		std::error_code code;
		std::filesystem::path path(name);
		path = path.is_absolute() ? path : std::filesystem::current_path(code) / path;
		const std::u8string relative = std::filesystem::weakly_canonical(path, code)
										   .lexically_relative(std::filesystem::weakly_canonical(root, code))
										   .generic_u8string();

		return std::string(relative.begin(), relative.end());
	}

	// Everything a shell command prints on stdout, byte for byte. False when it cannot start or exits non-zero.
	bool ReadCommand(const std::string& command, std::string& out)
	{
		std::FILE* pipe = PRISMLINT_POPEN(command.c_str(), PRISMLINT_POPEN_READ);

		if (pipe == nullptr)
		{
			return false;
		}

		char chunk[PIPE_CHUNK_BYTES];
		std::size_t count = 0;

		while ((count = std::fread(chunk, 1, sizeof(chunk), pipe)) > 0)
		{
			out.append(chunk, count);
		}

		return PRISMLINT_PCLOSE(pipe) == 0;
	}

	// The fields of git's -z output (NUL-terminated).
	std::vector<std::string> SplitNul(std::string_view text)
	{
		std::vector<std::string> fields;

		for (std::size_t start = 0; start < text.size();)
		{
			const std::size_t end = std::min(text.find('\0', start), text.size());

			if (end > start)
			{
				fields.emplace_back(text.substr(start, end - start));
			}

			start = end + 1;
		}

		return fields;
	}

	bool ReadChangedFiles(const std::filesystem::path& root, std::vector<std::string>& files, std::string& error)
	{
		const std::string git = "git -c core.quotepath=false -C \"" + root.string() + "\" ";
		std::string names;

		const bool isDiffRead = ReadCommand(git + "diff --name-only --diff-filter=ACMR HEAD -z", names);
		const bool isUntrackedRead = ReadCommand(git + "ls-files --others --exclude-standard -z", names);

		if (!isDiffRead || !isUntrackedRead)
		{
			error = "git diff HEAD / ls-files --others failed in " + root.string();

			return false;
		}

		files = SplitNul(names);
		std::sort(files.begin(), files.end());
		files.erase(std::unique(files.begin(), files.end()), files.end());

		return true;
	}

	// The staged files (added, copied, modified; a rename counts as its new path) and their texts in the git index, so an
	// unstaged edit of the working tree cannot hide a staged violation. Paths come raw (-z, core.quotepath=false); each text
	// is read by the blob id `git ls-files --stage` gives the path, which is what `git show :<path>` prints and needs no path
	// on a command line.
	bool ReadStagedFiles
	(
		const std::filesystem::path& root,
		std::vector<std::string>& files,
		std::map<std::string, std::string>& contents,
		std::string& error
	)
	{
		const std::string git = "git -c core.quotepath=false -C \"" + root.string() + "\" ";
		std::string names;
		std::string stage;

		const bool isDiffRead = ReadCommand(git + "diff --cached --name-only --diff-filter=ACM --no-renames -z", names);
		const bool isStageRead = isDiffRead ? ReadCommand(git + "ls-files --stage -z", stage) : false;

		if (!isDiffRead || !isStageRead)
		{
			error = "git diff --cached / ls-files --stage failed in " + root.string();

			return false;
		}

		// "<mode> <blob> <stage> TAB <path>": stage 0 is the merged index entry
		std::map<std::string, std::string> blobs;

		for (const std::string& entry : SplitNul(stage))
		{
			const std::size_t tab = entry.find('\t');
			const std::size_t blob = entry.find(' ');
			const std::size_t number = entry.rfind(' ', tab);

			// a submodule (gitlink) entry names a commit, not a text: nothing to lint
			const bool hasSeparators = tab != std::string::npos && blob != std::string::npos && number > blob;

			if (!hasSeparators)
			{
				continue;
			}

			const bool isStageZero = entry.substr(number + 1, tab - number - 1) == "0";
			const bool isGitlink = entry.starts_with(GITLINK_MODE);

			if (isStageZero && !isGitlink)
			{
				blobs[entry.substr(tab + 1)] = entry.substr(blob + 1, number - blob - 1);
			}
		}

		for (const std::string& path : SplitNul(names))
		{
			const auto blob = blobs.find(path);

			if (blob == blobs.end())
			{
				continue; // a submodule
			}

			std::string& text = contents[path];

			if (!ReadCommand(git + "cat-file blob " + blob->second, text))
			{
				error = "cannot read the staged text of " + path + " from the git index";

				return false;
			}

			files.push_back(path);
		}

		return true;
	}

	bool ParseArguments(int argc, char** argv, Arguments& arguments, std::string& error)
	{
		for (int i = 1; i < argc; ++i)
		{
			if (!ParseOption(argc, argv, i, arguments, error))
			{
				return false;
			}
		}

		if (arguments.m_IsSourceHash || arguments.m_IsHelp || arguments.m_IsVersion)
		{
			return true; // these answers need no checkout: Tools/ToolSources.py asks from any folder
		}

		std::error_code code;
		arguments.m_Root = arguments.m_Root.empty()
			? FindRoot(std::filesystem::current_path(code))
			: arguments.m_Root;

		if (arguments.m_Root.empty())
		{
			error = "no Tools/LintRules.toml at or above the current folder: pass --root";

			return false;
		}

		arguments.m_Config = arguments.m_Config.empty() ? arguments.m_Root / RULES_FILE : arguments.m_Config;
		arguments.m_Run.m_Root = arguments.m_Root;
		arguments.m_Run.m_ToolHash = TOOL_SOURCE_HASH;

		if (!arguments.m_IsCacheOff)
		{
			arguments.m_Run.m_CachePath = arguments.m_Root / CACHE_FILE;
		}

		for (std::string& file : arguments.m_Run.m_Files)
		{
			file = RepositoryRelative(arguments.m_Root, file);
		}

		if ((arguments.m_IsStaged && arguments.m_Run.m_HasFileFilter) ||
			(arguments.m_IsChanged && (arguments.m_IsStaged || arguments.m_Run.m_HasFileFilter)))
		{
			error = "--file, --staged and --changed exclude each other";

			return false;
		}

		if (arguments.m_IsStaged)
		{
			const bool areStagedFilesRead =
				ReadStagedFiles(arguments.m_Root, arguments.m_Run.m_Files, arguments.m_Run.m_Contents, error);

			if (!areStagedFilesRead)
			{
				return false;
			}
		}

		if (arguments.m_IsChanged && arguments.m_Run.m_UpdateBaseline)
		{
			error = "--changed cannot be combined with --update-baseline or --init-baseline";

			return false;
		}

		if (arguments.m_IsChanged)
		{
			const bool isRead = ReadChangedFiles(arguments.m_Root, arguments.m_Run.m_Files, error);

			if (!isRead)
			{
				return false;
			}
		}

		arguments.m_Run.m_HasFileFilter |= arguments.m_IsStaged || arguments.m_IsChanged;
		arguments.m_Run.m_PrintAllMatches = arguments.m_IsChanged || arguments.m_IsAllMatches;
		arguments.m_Run.m_HasContents = arguments.m_IsStaged;

		return true;
	}

	int Fail(const std::string& message)
	{
		std::fprintf(stderr, "PrismLabLint: %s\n", message.c_str());

		return EXIT_USAGE;
	}
} // namespace

int main(int argc, char** argv)
{
#ifdef _WIN32
	// LF on every platform: the report and a printed baseline are compared and written byte for byte
	_setmode(_fileno(stdout), _O_BINARY);
#endif

	const auto start = std::chrono::steady_clock::now();
	Arguments arguments;
	std::string error;

	if (!ParseArguments(argc, argv, arguments, error))
	{
		return Fail(error + "\n" + USAGE);
	}

	if (arguments.m_IsSourceHash)
	{
		std::puts(TOOL_SOURCE_HASH);

		return EXIT_PASS;
	}

	if (arguments.m_IsHelp || arguments.m_IsVersion)
	{
		std::printf("%s", arguments.m_IsHelp ? USAGE : "");
		std::printf("PrismLabLint protocol %d (byte scan: %s)\n", prismlint::PROTOCOL_VERSION, simdscan::BACKEND);

		return EXIT_PASS;
	}

	if (arguments.m_Protocol != 0 && arguments.m_Protocol != prismlint::PROTOCOL_VERSION)
	{
		return Fail
		(
			"protocol " + std::to_string(arguments.m_Protocol) + " requested, this binary speaks " +
			std::to_string(prismlint::PROTOCOL_VERSION) + ": rebuild Tools/Lint"
		);
	}

	prismlint::LintConfig config;
	const auto configStart = std::chrono::steady_clock::now();

	if (!prismlint::LoadConfig(arguments.m_Config, arguments.m_Root, config, error))
	{
		return Fail(error);
	}

	const double configMilliseconds =
		std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - configStart).count();

	prismlint::RunReport report;

	if (!prismlint::RunLint(config, arguments.m_Run, report, error))
	{
		return Fail(error);
	}

	std::fwrite(report.m_Output.data(), 1, report.m_Output.size(), stdout);

	if (arguments.m_Run.m_PrintFunctionBaseline)
	{
		// the baseline text only: Tools/Check.py --function-baseline prints it as is
		return EXIT_PASS;
	}

	std::printf("lint: %s (%d failed rules)\n", report.m_FailedRules != 0 ? "FAIL" : "PASS", report.m_FailedRules);

	if (arguments.m_IsBenchmark)
	{
		const double milliseconds = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();

		const double perSecond = milliseconds > 0 ? report.m_FileCount * MILLISECONDS_PER_SECOND / milliseconds : 0;
		std::printf
		(
			"benchmark: %zu files, %.1f ms wall, %.0f files/s (byte scan: %s)\n",
			report.m_FileCount,
			milliseconds,
			perSecond,
			simdscan::BACKEND
		);

		const prismlint::PhaseTimings& phases = report.m_Timings;
		std::printf
		(
			"cache: %s, %zu hits (files never opened), %zu misses (read and parsed)\n"
			"phases (wall ms): config %.2f, discovery %.2f, cache load %.2f, analysis %.2f (%u workers), cache write %.2f, judge %.2f, total %.2f\n"
			"analysis (summed over workers, ms): read %.2f, rules %.2f, nested_anonymous_namespaces %.2f "
			"(%zu files parsed, %zu skipped by the namespace pre-filter)\n",
			!report.m_IsCacheRead       ? "off"
				: report.m_IsCacheSaved ? "read, rewritten"
				: "read",
			report.m_CacheHits,
			report.m_CacheMisses,
			configMilliseconds,
			phases.m_DiscoveryMs,
			phases.m_CacheLoadMs,
			phases.m_AnalysisWallMs,
			phases.m_Workers,
			phases.m_CacheWriteMs,
			phases.m_JudgeMs,
			milliseconds,
			phases.m_ReadCpuMs,
			phases.m_RulesCpuMs,
			phases.m_AnonymousCpuMs,
			phases.m_AnonymousParsed,
			phases.m_AnonymousSkipped
		);
	}

	return report.m_FailedRules != 0 ? EXIT_VIOLATIONS : EXIT_PASS;
}
