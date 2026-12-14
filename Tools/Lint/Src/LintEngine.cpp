// Tools/Lint/Src/LintEngine.cpp
// Data layout: one FileTable (structure of arrays: path, what each file is needed for) shared by all rules, one FileFindings
// slot per file filled in parallel, and per-rule index lists into the table that keep each rule's own file order. Judging
// reads the slots in those orders, so the report matches Tools/lint.py line for line.

#include "LintEngine.h"

#include <algorithm>
#include <charconv>
#include <cstdint>
#include <map>
#include <regex>
#include <set>
#include <system_error>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#include "AnonymousNamespaces.h"
#include "CppRules.h"
#include "FileIO.h"
#include "ParallelFor.h"

namespace prismlint
{
	namespace
	{
		constexpr std::uint8_t NEEDS_FUNCTIONS = 1; // function_length, local_types, control_nesting
		constexpr std::uint8_t NEEDS_HOT = 2; // hot_containers
		constexpr std::uint8_t NEEDS_ACRONYMS = 4; // acronym declarations (C++ files of [acronyms])
		// anonymous_namespaces (the .cpp files of its dirs)
		constexpr std::uint8_t NEEDS_ANONYMOUS = 8;
		constexpr std::string_view ANONYMOUS_SUFFIX = ".cpp";
		constexpr std::string_view ANONYMOUS_NAMESPACE_LINE = "anonymous namespaces: ";
		// the file list of anonymous_namespaces, below the root (the same file Tools/check.py anonymous_namespace_report writes)
		constexpr std::string_view ANONYMOUS_LOG = "build/check-logs/lint-anonymous-namespace.log";
		// the second definition of a name in one file is Name#2
		constexpr std::string_view DUPLICATE_MARK = "#";
		// acronym declarations
		constexpr std::string_view CPP_SUFFIXES[] = { ".h", ".hpp", ".cpp", ".inl" };
		constexpr std::size_t TSV_FUNCTION_COLUMNS = 3;
		constexpr std::size_t TSV_ACRONYM_COLUMNS = 3;

		using PathKey = std::pair<std::string, std::string>; // (path, qualified name)

		// What the run executes: built-in switches and the indices of the selected [[regex_rules]].
		struct Selection
		{
			bool m_Hot = false;
			bool m_FunctionLength = false;
			bool m_LocalTypes = false;
			bool m_Nesting = false;
			bool m_Acronyms = false;
			bool m_Anonymous = false;
			std::vector<std::size_t> m_Regex;

			bool NeedsFunctionRows() const
			{
				return m_FunctionLength || m_LocalTypes || m_Nesting;
			}
		};

		// The distinct files of a run, structure of arrays.
		struct FileTable
		{
			std::vector<std::string> m_Paths;
			std::vector<std::uint8_t> m_Needs;
			// per file: selected regex positions that scan it
			std::vector<std::vector<std::uint16_t>> m_RegexRules;
			std::unordered_map<std::string, std::uint32_t> m_Index;

			std::uint32_t Add(const std::string& path, std::uint8_t needs)
			{
				const auto found = m_Index.find(path);

				if (found != m_Index.end())
				{
					m_Needs[found->second] |= needs;

					return found->second;
				}

				const auto index = static_cast<std::uint32_t>(m_Paths.size());
				m_Index.emplace(path, index);
				m_Paths.push_back(path);
				m_Needs.push_back(needs);
				m_RegexRules.emplace_back();

				return index;
			}
		};

		// Everything one worker finds in one file.
		struct FileFindings
		{
			std::vector<FunctionDefinition> m_Definitions;
			std::vector<FunctionDeclaration> m_Declarations;
			std::vector<std::uint32_t> m_FirstLines;
			std::vector<std::uint32_t> m_LastLines;
			std::vector<Nesting> m_Nesting;
			std::vector<std::vector<std::string>> m_LocalTypes;
			std::vector<ContainerUse> m_ContainerUses;
			std::vector<AcronymFinding> m_Acronyms;
			std::vector<std::vector<std::uint32_t>> m_RegexLines; // per selected regex position
			bool m_HasMovableAnonymous = false; // anonymous_namespaces counts the file
			std::string m_Error;
		};

		// One [[regex_rules]] table, compiled once.
		struct CompiledRegex
		{
			const RegexRule* m_Rule = nullptr;
			std::regex m_Pattern;
			std::string m_Error; // the pattern does not compile
		};

		// Every input of a run, gathered before the parallel part.
		struct RunInputs
		{
			Selection m_Selection;
			FileTable m_Files;
			std::vector<std::uint32_t> m_HotFiles;
			std::vector<std::uint32_t> m_FunctionFiles;
			std::vector<std::uint32_t> m_AcronymFiles;
			std::vector<std::uint32_t> m_AnonymousFiles;
			AnonymousNamespaceCheck m_AnonymousCheck;
			std::vector<std::vector<std::uint32_t>> m_RegexFiles; // per selected regex position
			std::vector<CompiledRegex> m_Regex;
			std::set<std::string> m_Filter;
			bool m_HasFilter = false;
		};

		std::string Join(const std::vector<std::string>& items, std::string_view separator)
		{
			std::string out;

			for (const std::string& item : items)
			{
				out += (out.empty() ? "" : std::string(separator)) + item;
			}

			return out;
		}

		bool Contains(const std::vector<std::string>& items, std::string_view item)
		{
			return std::find(items.begin(), items.end(), item) != items.end();
		}

		// The enabled rule names in report order, and the disabled ones (selected_rules).
		void ListRules(
			const LintConfig& config,
			std::vector<std::string>& enabled,
			std::vector<std::string>& disabled
		)
		{
			const std::pair<std::string_view, const RuleSwitch*> builtIns[] =
			{
				{ RULE_HOT_CONTAINERS, &config.m_HotContainers },
				{ RULE_FUNCTION_LENGTH, &config.m_FunctionLength },
				{ RULE_LOCAL_TYPES, &config.m_LocalTypes },
				{ RULE_CONTROL_NESTING, &config.m_ControlNesting },
				{ RULE_ACRONYMS, &config.m_Acronyms },
			};

			for (const auto& [name, rule] : builtIns)
			{
				if (rule->m_IsPresent)
				{
					(rule->m_IsEnabled ? enabled : disabled).emplace_back(name);
				}
			}

			for (const RegexRule& rule : config.m_RegexRules)
			{
				(rule.m_IsEnabled ? enabled : disabled).push_back(rule.m_Name);
			}

			if (config.m_AnonymousNamespaces.m_IsPresent)
			{
				(config.m_AnonymousNamespaces.m_IsEnabled ? enabled : disabled)
					.emplace_back(RULE_ANONYMOUS_NAMESPACES);
			}
		}

		// The names to run: every enabled rule, or those of `only` (aliases resolved; a disabled or unknown one is an error).
		bool ResolveNames(
			const LintConfig& config,
			const std::vector<std::string>& only,
			std::vector<std::string>& names,
			std::string& error
		)
		{
			std::vector<std::string> disabled;
			ListRules(config, names, disabled);

			if (only.empty())
			{
				return true;
			}

			std::set<std::string> wanted;

			for (const std::string& name : only)
			{
				wanted.emplace(ResolveRuleAlias(name));
			}

			std::vector<std::string> off;
			std::vector<std::string> unknown;

			for (const std::string& name : wanted)
			{
				if (Contains(disabled, name))
				{
					off.push_back(name);
				}
				else if (!Contains(names, name))
				{
					unknown.push_back(name);
				}
			}

			if (!off.empty())
			{
				error = "lint rule(s) " + Join(off, ", ") +
					" are disabled (enabled = false in Tools/lint_rules.toml): not run";

				return false;
			}

			if (!unknown.empty())
			{
				error =
					"unknown lint rule(s) " + Join(unknown, ", ") + "; known: " + Join(names, ", ");

				return false;
			}

			std::erase_if
			(
				names,
				[&](const std::string& name) { return wanted.count(name) == 0; }
			);

			return true;
		}

		bool SelectRules(
			const LintConfig& config,
			const std::vector<std::string>& only,
			Selection& selection,
			std::string& error
		)
		{
			std::vector<std::string> names;

			if (!ResolveNames(config, only, names, error))
			{
				return false;
			}

			selection.m_Hot = Contains(names, RULE_HOT_CONTAINERS);
			selection.m_FunctionLength = Contains(names, RULE_FUNCTION_LENGTH);
			selection.m_LocalTypes = Contains(names, RULE_LOCAL_TYPES);
			selection.m_Nesting = Contains(names, RULE_CONTROL_NESTING);
			selection.m_Acronyms = Contains(names, RULE_ACRONYMS);
			selection.m_Anonymous = Contains(names, RULE_ANONYMOUS_NAMESPACES);

			for (std::size_t i = 0; i < config.m_RegexRules.size(); ++i)
			{
				if (config.m_RegexRules[i].m_IsEnabled &&
					Contains(names, config.m_RegexRules[i].m_Name))
				{
					selection.m_Regex.push_back(i);
				}
			}

			return true;
		}

		// The sort key of Python's Path ordering: the parts of the path, lower-cased on Windows.
		std::vector<std::string> PathSortKey(const std::string& relative)
		{
			std::vector<std::string> parts;
			std::size_t start = 0;

			while (start <= relative.size())
			{
				const std::size_t slash = std::min(relative.find('/', start), relative.size());
				std::string part = relative.substr(start, slash - start);
#ifdef _WIN32
				std::transform
				(
					part.begin(),
					part.end(),
					part.begin(),
					[](char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c; }
				);
#endif
				parts.push_back(std::move(part));
				start = slash + 1;
			}

			return parts;
		}

		bool HasExemptPart(const std::string& relative, const std::vector<std::string>& exemptParts)
		{
			std::size_t start = 0;

			while (start <= relative.size())
			{
				const std::size_t slash = std::min(relative.find('/', start), relative.size());

				if (Contains(exemptParts, std::string_view(relative).substr(start, slash - start)))
				{
					return true;
				}

				start = slash + 1;
			}

			return false;
		}

		std::string GenericRelative(
			const std::filesystem::path& path,
			const std::filesystem::path& root
		)
		{
			const std::u8string text = path.lexically_relative(root).generic_u8string();

			return std::string(text.begin(), text.end());
		}

		// The files of one folder in Python's sorted(rglob("*")) order.
		bool ScanFolder(
			const std::filesystem::path& root,
			const std::string& folder,
			const std::vector<std::string>& suffixes,
			const std::vector<std::string>& exemptParts,
			std::vector<std::string>& paths,
			std::string& error
		)
		{
			std::error_code code;
			std::vector<std::pair<std::vector<std::string>, std::string>> found;
			auto it = std::filesystem::recursive_directory_iterator(root / folder, code);

			for (const auto end = std::filesystem::recursive_directory_iterator();
				 !code && it != end;
				 it.increment(code))
			{
				std::error_code fileCode;

				if (!it->is_regular_file(fileCode))
				{
					continue;
				}

				std::string relative = GenericRelative(it->path(), root);
				const bool isWanted =
					(suffixes.empty() || Contains(suffixes, FileSuffix(relative))) &&
					!HasExemptPart(relative, exemptParts);

				if (isWanted)
				{
					found.emplace_back(PathSortKey(relative), std::move(relative));
				}
			}

			if (code)
			{
				error = "cannot list " + (root / folder).string() + ": " + code.message();

				return false;
			}

			std::sort(found.begin(), found.end());

			for (auto& entry : found)
			{
				paths.push_back(std::move(entry.second));
			}

			return true;
		}

		// Rows of a tab-separated baseline; # starts a comment line; every row has `columns` fields.
		bool ReadTsv(
			const std::filesystem::path& path,
			std::size_t columns,
			std::vector<std::vector<std::string>>& rows,
			std::string& error
		)
		{
			std::string text;

			if (!toolscommon::ReadFileContents(path.string(), text))
			{
				return true; // a missing baseline is an empty one
			}

			text = NormalizeSource(text);

			for (std::size_t start = 0; start < text.size();)
			{
				const std::size_t end = std::min(text.find('\n', start), text.size());
				const std::string line = text.substr(start, end - start);
				start = end + 1;
				const bool isBlank = line.find_first_not_of(" \t\v\f") == std::string::npos;

				if (isBlank || line.starts_with("#"))
				{
					continue;
				}

				std::vector<std::string> fields;

				for (std::size_t from = 0; from <= line.size();)
				{
					const std::size_t tab = std::min(line.find('\t', from), line.size());
					fields.push_back(line.substr(from, tab - from));
					from = tab + 1;
				}

				if (fields.size() != columns)
				{
					error = "baseline row needs " + std::to_string(columns) +
						" tab-separated fields: '" + line + "' (" + path.string() + ")";

					return false;
				}

				rows.push_back(std::move(fields));
			}

			return true;
		}

		bool AddRuleFiles(
			const std::filesystem::path& root,
			RunInputs& inputs,
			const std::vector<std::string>& dirs,
			const std::vector<std::string>& suffixes,
			const std::vector<std::string>& exemptParts,
			std::uint8_t needs,
			std::vector<std::uint32_t>& list,
			std::string& error
		)
		{
			std::vector<std::string> paths;

			if (!ScanPaths(root, dirs, suffixes, exemptParts, paths, error))
			{
				return false;
			}

			for (const std::string& path : paths)
			{
				if (!inputs.m_HasFilter || inputs.m_Filter.count(path) != 0)
				{
					list.push_back(inputs.m_Files.Add(path, needs));
				}
			}

			return true;
		}

		bool IsCppFile(std::string_view relative)
		{
			return std::find
				   (
					   std::begin(CPP_SUFFIXES),
					   std::end(CPP_SUFFIXES),
					   FileSuffix(relative)
				   ) != std::end(CPP_SUFFIXES);
		}

		// Acronyms read every file of their folders: the name of each, the declarations of the C++ ones.
		bool AddAcronymFiles(
			const std::filesystem::path& root,
			const AcronymRule& rule,
			RunInputs& inputs,
			std::string& error
		)
		{
			std::vector<std::string> paths;

			if (!ScanPaths(root, rule.m_ScanDirs, {}, rule.m_ExemptParts, paths, error))
			{
				return false;
			}

			for (const std::string& path : paths)
			{
				const std::uint8_t needs =
					rule.m_ChecksDeclarations && IsCppFile(path) ? NEEDS_ACRONYMS : 0;

				if (!inputs.m_HasFilter || inputs.m_Filter.count(path) != 0)
				{
					inputs.m_AcronymFiles.push_back(inputs.m_Files.Add(path, needs));
				}
			}

			return true;
		}

		bool AddRegexRules(
			const LintConfig& config,
			const std::filesystem::path& root,
			RunInputs& inputs,
			std::string& error
		)
		{
			for (std::size_t position = 0; position < inputs.m_Selection.m_Regex.size(); ++position)
			{
				CompiledRegex& compiled = inputs.m_Regex.emplace_back();
				compiled.m_Rule = &config.m_RegexRules[inputs.m_Selection.m_Regex[position]];
				std::vector<std::uint32_t>& list = inputs.m_RegexFiles.emplace_back();

				try
				{
					compiled.m_Pattern =
						std::regex(compiled.m_Rule->m_Pattern, std::regex::ECMAScript);
				}
				catch (const std::regex_error& problem)
				{
					compiled.m_Error = problem.what();
					continue;
				}

				const RegexRule& rule = *compiled.m_Rule;

				if (!AddRuleFiles
					(
						root,
						inputs,
						rule.m_Dirs,
						rule.m_Suffixes,
						rule.m_ExemptParts,
						0,
						list,
						error
					))
				{
					return false;
				}

				const auto rulePosition = static_cast<std::uint16_t>(position);

				for (const std::uint32_t file : list)
				{
					std::vector<std::uint16_t>& rules = inputs.m_Files.m_RegexRules[file];

					// positions arrive in order, so a repeat of this rule is always the last entry
					if (rules.empty() || rules.back() != rulePosition)
					{
						rules.push_back(rulePosition);
					}
				}
			}

			return true;
		}

		bool GatherInputs(
			const LintConfig& config,
			const RunOptions& options,
			RunInputs& inputs,
			std::string& error
		)
		{
			const Selection& selection = inputs.m_Selection;
			const std::filesystem::path& root = options.m_Root;
			const HotContainersRule& hot = config.m_HotContainers;
			const FunctionLengthRule& functions = config.m_FunctionLength;
			inputs.m_HasFilter = options.m_HasFileFilter;
			inputs.m_Filter.insert(options.m_Files.begin(), options.m_Files.end());

			if (selection.m_Hot &&
				!AddRuleFiles
				(
					root,
					inputs,
					hot.m_Dirs,
					hot.m_Suffixes,
					hot.m_ExemptParts,
					NEEDS_HOT,
					inputs.m_HotFiles,
					error
				))
			{
				return false;
			}

			const bool areFunctionsListed = !selection.NeedsFunctionRows() ||
				AddRuleFiles
				(
					root,
					inputs,
					functions.m_ScanDirs,
					functions.m_Suffixes,
					functions.m_ExemptParts,
					NEEDS_FUNCTIONS,
					inputs.m_FunctionFiles,
					error
				);

			if (!areFunctionsListed ||
				(selection.m_Acronyms && !AddAcronymFiles(root, config.m_Acronyms, inputs, error)))
			{
				return false;
			}

			const AnonymousNamespacesRule& anonymous = config.m_AnonymousNamespaces;

			if (selection.m_Anonymous &&
				(!PrepareAnonymousNamespaceCheck
				 (
					 root,
					 anonymous.m_PassName,
					 inputs.m_AnonymousCheck,
					 error
				 ) ||
				 !AddRuleFiles
				 (
					 root,
					 inputs,
					 anonymous.m_Dirs,
					 { std::string(ANONYMOUS_SUFFIX) },
					 anonymous.m_ExemptParts,
					 NEEDS_ANONYMOUS,
					 inputs.m_AnonymousFiles,
					 error
				 )))
			{
				return false;
			}

			return AddRegexRules(config, root, inputs, error);
		}

		void RunRegex(
			const SourceFile& file,
			const CompiledRegex& compiled,
			std::vector<std::uint32_t>& lines,
			std::string& error
		)
		{
			const std::string& text = compiled.m_Rule->m_IsCodeOnly ? file.m_Code : file.m_Text;

			try
			{
				for (auto it = std::sregex_iterator(text.begin(), text.end(), compiled.m_Pattern);
					 it != std::sregex_iterator();
					 ++it)
				{
					lines.push_back(file.LineOf(static_cast<std::size_t>(it->position())));
				}
			}
			catch (const std::regex_error& problem)
			{
				error = compiled.m_Rule->m_Name +
					": the pattern failed on this file: " + problem.what();
			}
		}

		std::string_view LastNamePart(std::string_view qualified)
		{
			const std::size_t separator = qualified.rfind("::");

			return separator == std::string_view::npos ? qualified
													   : qualified.substr(separator + 2);
		}

		// The type and function part of acronym_findings for one file.
		void FindAcronymDeclarations(
			const SourceFile& file,
			const FileFindings& scan,
			const std::vector<std::string>& preferred,
			std::vector<AcronymFinding>& found
		)
		{
			for (const NamedDeclaration& named : FindTypeDeclarations(file))
			{
				std::string problem = AcronymProblem(named.m_Name, preferred);

				if (!problem.empty())
				{
					found.push_back
					(
						{ "type", named.m_Name, file.LineOf(named.m_Offset), std::move(problem) }
					);
				}
			}

			std::vector<std::pair<std::string_view, std::uint32_t>> functions;

			for (std::size_t i = 0; i < scan.m_Definitions.size(); ++i)
			{
				functions.emplace_back
				(
					scan.m_Definitions[i].m_Name,
					file.LineOf(scan.m_Definitions[i].m_Open)
				);
			}

			for (const FunctionDeclaration& declaration : scan.m_Declarations)
			{
				functions.emplace_back(declaration.m_Name, declaration.m_Line);
			}

			std::stable_sort
			(
				functions.begin(),
				functions.end(),
				[](const auto& a, const auto& b) { return a.second < b.second; }
			);

			for (const auto& [qualified, line] : functions)
			{
				std::string_view name = LastNamePart(qualified);
				name.remove_prefix(std::min(name.find_first_not_of("~ "), name.size()));
				std::string problem = AcronymProblem(name, preferred);

				if (!problem.empty())
				{
					found.push_back({ "function", std::string(name), line, std::move(problem) });
				}
			}
		}

		void MeasureFunctions(
			const SourceFile& file,
			const Selection& selection,
			FileFindings& findings
		)
		{
			for (const FunctionDefinition& function : findings.m_Definitions)
			{
				findings.m_FirstLines.push_back(file.LineOf(function.m_Open));
				findings.m_LastLines.push_back(file.LineOf(function.m_Close));
				findings.m_Nesting.push_back
				(
					selection.m_Nesting ? ControlNesting(file, function) : Nesting{}
				);

				findings.m_LocalTypes.push_back
				(
					selection.m_LocalTypes ? LocalTypeNames(file, function)
										   : std::vector<std::string>{}
				);
			}
		}

		// Reads one file and computes everything the selected rules need from it.
		void AnalyseFile(
			const LintConfig& config,
			const RunOptions& options,
			const RunInputs& inputs,
			std::uint32_t index,
			FileFindings& findings
		)
		{
			const std::uint8_t needs = inputs.m_Files.m_Needs[index];
			const std::vector<std::uint16_t>& regexRules = inputs.m_Files.m_RegexRules[index];

			if (needs == 0 && regexRules.empty())
			{
				return; // only its name is checked
			}

			SourceFile file;
			bool isRead = false;
			const std::string& path = inputs.m_Files.m_Paths[index];
			std::string bytes;

			if (options.m_HasContents)
			{
				const auto content = options.m_Contents.find(path);
				isRead = content != options.m_Contents.end();
				bytes = isRead ? content->second : std::string();
			}
			else
			{
				isRead = toolscommon::ReadFileContents((options.m_Root / path).string(), bytes);
			}

			if (!isRead)
			{
				findings.m_Error = "cannot read " + path;

				return;
			}

			if ((needs & NEEDS_ANONYMOUS) != 0)
			{
				// codeformat reads the stored bytes (CR LF kept), so the pass sees them too
				std::string anonymousError;

				if (!HasMovableAnonymousNamespace
					(
						inputs.m_AnonymousCheck,
						path,
						bytes,
						findings.m_HasMovableAnonymous,
						anonymousError
					))
				{
					findings.m_Error = anonymousError;

					return;
				}
			}

			if ((needs & ~NEEDS_ANONYMOUS) == 0 && regexRules.empty())
			{
				return;
			}

			file.m_Text = NormalizeSource(bytes);

			PrepareSource(file, (needs & (NEEDS_FUNCTIONS | NEEDS_ACRONYMS)) != 0);

			if ((needs & (NEEDS_FUNCTIONS | NEEDS_ACRONYMS)) != 0)
			{
				ScanFunctions(file, findings.m_Definitions, findings.m_Declarations);
			}

			if ((needs & NEEDS_FUNCTIONS) != 0)
			{
				MeasureFunctions(file, inputs.m_Selection, findings);
			}

			if ((needs & NEEDS_HOT) != 0)
			{
				findings.m_ContainerUses = FindContainerUses(file, config.m_HotContainers.m_Banned);
			}

			if ((needs & NEEDS_ACRONYMS) != 0)
			{
				FindAcronymDeclarations
				(
					file,
					findings,
					config.m_Acronyms.m_Preferred,
					findings.m_Acronyms
				);
			}

			findings.m_RegexLines.resize(inputs.m_Regex.size());

			for (const std::uint16_t position : regexRules)
			{
				RunRegex
				(
					file,
					inputs.m_Regex[position],
					findings.m_RegexLines[position],
					findings.m_Error
				);
			}
		}

		// One rule's lines of the report: failures, then notes, then its summary.
		struct RuleReport
		{
			std::vector<std::string> m_Failures;
			std::vector<std::string> m_Notes;
		};

		void Emit(RunReport& report, const RuleReport& rule, const std::string& summary)
		{
			report.m_FailedRules += rule.m_Failures.empty() ? 0 : 1;

			for (const std::string& line : rule.m_Failures)
			{
				report.m_Output += line + "\n";
			}

			for (const std::string& line : rule.m_Notes)
			{
				report.m_Output += line + "\n";
			}

			report.m_Output += summary + "\n";
		}

		// One function as the judges see it (function_rows of Tools/lint.py).
		struct FunctionRow
		{
			const std::string* m_Path = nullptr;
			// qualified, with #N from the second definition of a name in one file
			std::string m_Name;
			std::int64_t m_Lines = 0;
			std::uint32_t m_First = 0;
			const std::vector<std::string>* m_LocalTypes = nullptr;
			Nesting m_Nesting;
		};

		std::vector<FunctionRow> BuildRows(
			const RunInputs& inputs,
			const std::vector<FileFindings>& findings
		)
		{
			std::vector<FunctionRow> rows;

			for (const std::uint32_t file : inputs.m_FunctionFiles)
			{
				const FileFindings& found = findings[file];
				std::map<std::string, int> seen;

				for (std::size_t i = 0; i < found.m_Definitions.size(); ++i)
				{
					const std::string& name = found.m_Definitions[i].m_Name;
					const int count = ++seen[name];
					FunctionRow row;
					row.m_Path = &inputs.m_Files.m_Paths[file];
					row.m_Name = count == 1
						? name
						: name + std::string(DUPLICATE_MARK) + std::to_string(count);

					row.m_Lines =
						static_cast<std::int64_t>(found.m_LastLines[i]) - found.m_FirstLines[i] + 1;
					row.m_First = found.m_FirstLines[i];
					row.m_LocalTypes = &found.m_LocalTypes[i];
					row.m_Nesting = found.m_Nesting[i];
					rows.push_back(std::move(row));
				}
			}

			return rows;
		}

		// A note about a baseline or allowance row is only given when its file was scanned (always, without --file).
		bool IsNoted(const RunInputs& inputs, const std::string& path)
		{
			return !inputs.m_HasFilter || inputs.m_Filter.count(path) != 0;
		}

		RuleReport JudgeFunctionLength(
			const RunInputs& inputs,
			const std::vector<FunctionRow>& rows,
			const std::map<PathKey, std::int64_t>& baseline,
			std::int64_t maxLines
		)
		{
			RuleReport out;
			std::map<PathKey, std::int64_t> longest;

			for (const FunctionRow& row : rows)
			{
				const PathKey key(*row.m_Path, row.m_Name);
				std::int64_t& current = longest[key];
				current = std::max(current, row.m_Lines);
				const auto allowed = baseline.find(key);
				const std::string where =
					*row.m_Path + ":" + std::to_string(row.m_First) + ": " + row.m_Name;

				if (row.m_Lines > maxLines && allowed == baseline.end())
				{
					out.m_Failures.push_back
					(
						where + " is " + std::to_string(row.m_Lines) + " lines, over the " +
						std::to_string(maxLines) + "-line limit: split it"
					);
				}
				else if (row.m_Lines > maxLines && row.m_Lines > allowed->second)
				{
					out.m_Failures.push_back
					(
						where + " grew to " + std::to_string(row.m_Lines) +
						" lines, its baseline allows " + std::to_string(allowed->second) +
						": shrink it"
					);
				}
			}

			for (const auto& [key, allowed] : baseline)
			{
				const auto current = longest.find(key);
				const std::string where = key.first + ": " + key.second;

				if (!IsNoted(inputs, key.first))
				{
					continue;
				}

				if (current == longest.end() || current->second <= maxLines)
				{
					out.m_Notes.push_back
					(
						where +
						" is gone or fits now: drop its row from the function_length baseline"
					);
				}
				else if (current->second < allowed)
				{
					out.m_Notes.push_back
					(
						where + " shrank to " + std::to_string(current->second) +
						" lines: lower its function_length baseline row from " +
						std::to_string(allowed)
					);
				}
			}

			return out;
		}

		std::map<PathKey, std::int64_t> AllowanceMap(const std::vector<Allowance>& allowances)
		{
			std::map<PathKey, std::int64_t> out;

			for (const Allowance& row : allowances)
			{
				out[PathKey(row.m_Path, row.m_Name)] = row.m_Max;
			}

			return out;
		}

		std::int64_t AllowanceOf(const std::map<PathKey, std::int64_t>& allowed, const PathKey& key)
		{
			const auto found = allowed.find(key);

			return found == allowed.end() ? 0 : found->second;
		}

		RuleReport JudgeLocalTypes(
			const std::vector<FunctionRow>& rows,
			const std::map<PathKey, std::int64_t>& allowed
		)
		{
			RuleReport out;
			std::map<PathKey, std::int64_t> counts;

			for (const FunctionRow& row : rows)
			{
				const PathKey key(*row.m_Path, row.m_Name);

				for (const std::string& typeName : *row.m_LocalTypes)
				{
					if (++counts[key] > AllowanceOf(allowed, key))
					{
						out.m_Failures.push_back
						(
							*row.m_Path + ":" + std::to_string(row.m_First) + ": " + row.m_Name +
							" defines the local type " + typeName +
							": move it to the anonymous namespace"
						);
					}
				}
			}

			return out;
		}

		RuleReport JudgeNesting(
			const RunInputs& inputs,
			const std::vector<FunctionRow>& rows,
			const std::map<PathKey, std::int64_t>& allowed,
			std::int64_t maxDepth
		)
		{
			RuleReport out;
			std::map<PathKey, std::int64_t> deepest;

			for (const FunctionRow& row : rows)
			{
				const PathKey key(*row.m_Path, row.m_Name);
				const std::int64_t depth = row.m_Nesting.m_Depth;
				deepest[key] = std::max(deepest[key], depth);

				if (depth > std::max(maxDepth, AllowanceOf(allowed, key)))
				{
					out.m_Failures.push_back
					(
						*row.m_Path + ":" +
						std::to_string(row.m_First + row.m_Nesting.m_LineOffset) + ": " +
						row.m_Name + " nests control flow " + std::to_string(depth) +
						" deep, over the " + std::to_string(maxDepth) +
						"-level limit: flatten it with early return / continue or a helper"
					);
				}
			}

			for (const auto& [key, depth] : allowed)
			{
				const std::int64_t now = AllowanceOf(deepest, key);

				if (IsNoted(inputs, key.first) && now < depth)
				{
					out.m_Notes.push_back
					(
						key.first + ": " + key.second + " nests " + std::to_string(now) +
						" deep now: lower or drop its [control_nesting] allowance"
					);
				}
			}

			return out;
		}

		void ReportFunctionRules(
			const LintConfig& config,
			const RunInputs& inputs,
			const std::vector<FunctionRow>& rows,
			const std::map<PathKey, std::int64_t>& baseline,
			RunReport& report
		)
		{
			const Selection& selection = inputs.m_Selection;
			const FunctionLengthRule& lengths = config.m_FunctionLength;

			if (selection.m_FunctionLength)
			{
				const auto over = std::count_if
				(
					rows.begin(),
					rows.end(),
					[&](const FunctionRow& row) { return row.m_Lines > lengths.m_MaxLines; }
				);

				Emit
				(
					report,
					JudgeFunctionLength(inputs, rows, baseline, lengths.m_MaxLines),
					"functions: " + std::to_string(rows.size()) + " in " +
						std::to_string(inputs.m_FunctionFiles.size()) + " files, " +
						std::to_string(over) + " over " + std::to_string(lengths.m_MaxLines) +
						" lines (" + std::to_string(baseline.size()) + " baseline rows)"
				);
			}

			if (selection.m_LocalTypes)
			{
				std::size_t total = 0;

				for (const FunctionRow& row : rows)
				{
					total += row.m_LocalTypes->size();
				}

				Emit
				(
					report,
					JudgeLocalTypes(rows, AllowanceMap(config.m_LocalTypes.m_Allowed)),
					"local types: " + std::to_string(total) + " function-local types (" +
						std::to_string(AllowanceMap(config.m_LocalTypes.m_Allowed).size()) +
						" allowed)"
				);
			}

			if (selection.m_Nesting)
			{
				const std::map<PathKey, std::int64_t> allowed =
					AllowanceMap(config.m_ControlNesting.m_Allowed);

				std::uint32_t deepest = 0;

				for (const FunctionRow& row : rows)
				{
					deepest = std::max(deepest, row.m_Nesting.m_Depth);
				}

				Emit
				(
					report,
					JudgeNesting(inputs, rows, allowed, config.m_ControlNesting.m_MaxDepth),
					"control nesting: deepest " + std::to_string(deepest) + " (limit " +
						std::to_string(config.m_ControlNesting.m_MaxDepth) + ", " +
						std::to_string(allowed.size()) + " allowed deeper)"
				);
			}
		}

		bool ReadFunctionBaseline(
			const std::filesystem::path& path,
			std::map<PathKey, std::int64_t>& baseline,
			std::string& error
		)
		{
			std::vector<std::vector<std::string>> rows;

			if (!ReadTsv(path, TSV_FUNCTION_COLUMNS, rows, error))
			{
				return false;
			}

			for (const std::vector<std::string>& row : rows)
			{
				std::int64_t count = 0;

				if (!ParseBaselineCount(row[2], count))
				{
					error = "baseline count is not a whole number: '" + row[2] + "' (" +
						path.string() + ")";

					return false;
				}

				baseline[PathKey(row[0], row[1])] = count;
			}

			return true;
		}

		using AcronymKey = std::tuple<std::string, std::string, std::string>; // (path, kind, name)

		void ReportAcronyms(
			const LintConfig& config,
			const RunInputs& inputs,
			const std::vector<FileFindings>& findings,
			const std::set<AcronymKey>& baseline,
			RunReport& report
		)
		{
			const AcronymRule& rule = config.m_Acronyms;
			RuleReport out;
			std::set<AcronymKey> current;
			std::size_t total = 0;

			for (const std::uint32_t file : inputs.m_AcronymFiles)
			{
				const std::string& path = inputs.m_Files.m_Paths[file];
				std::vector<AcronymFinding> found;
				const std::string stem = FileStem(path);
				std::string problem =
					rule.m_ChecksFilenames ? AcronymProblem(stem, rule.m_Preferred) : std::string();

				if (!problem.empty())
				{
					found.push_back({ "file", stem, 1, std::move(problem) });
				}

				found.insert
				(
					found.end(),
					findings[file].m_Acronyms.begin(),
					findings[file].m_Acronyms.end()
				);

				total += found.size();

				for (const AcronymFinding& item : found)
				{
					const AcronymKey key(path, item.m_Kind, item.m_Name);
					current.insert(key);

					if (baseline.count(key) == 0)
					{
						out.m_Failures.push_back
						(
							path + ":" + std::to_string(item.m_Line) + ": " + item.m_Kind + " " +
							item.m_Name + ": " + item.m_Problem
						);
					}
				}
			}

			const std::string label = std::filesystem::path(rule.m_Baseline).filename().string();

			for (const AcronymKey& key : baseline)
			{
				if (current.count(key) == 0 && IsNoted(inputs, std::get<0>(key)))
				{
					out.m_Notes.push_back
					(
						std::get<0>(key) + ": " + std::get<1>(key) + " " + std::get<2>(key) +
						" is fixed: drop its row from " + label
					);
				}
			}

			Emit
			(
				report,
				out,
				"acronyms: " + std::to_string(total) +
					" title-case acronyms in PascalCase names (" + std::to_string(baseline.size()) +
					" baseline rows)"
			);
		}

		void ReportRegex(
			const RunInputs& inputs,
			const std::vector<FileFindings>& findings,
			std::size_t position,
			RunReport& report
		)
		{
			const CompiledRegex& compiled = inputs.m_Regex[position];
			const RegexRule& rule = *compiled.m_Rule;
			RuleReport out;

			if (!compiled.m_Error.empty())
			{
				out.m_Failures.push_back
				(
					rule.m_Name + ": invalid pattern '" + rule.m_Pattern +
					"' in Tools/lint_rules.toml: " + compiled.m_Error
				);

				Emit(report, out, rule.m_Name + ": not run");

				return;
			}

			std::vector<std::string> found;

			for (const std::uint32_t file : inputs.m_RegexFiles[position])
			{
				for (const std::uint32_t line : findings[file].m_RegexLines[position])
				{
					found.push_back
					(
						inputs.m_Files.m_Paths[file] + ":" + std::to_string(line) + ": " +
						rule.m_Message
					);
				}
			}

			const auto limit = static_cast<std::size_t>(std::max<std::int64_t>(rule.m_MaxUses, 0));

			if (found.size() > limit)
			{
				out.m_Failures = found;
			}
			else if (found.size() < limit)
			{
				out.m_Notes.push_back
				(
					rule.m_Name + ": " + std::to_string(found.size()) +
					" matches now: lower its max_uses from " + std::to_string(rule.m_MaxUses)
				);
			}

			Emit
			(
				report,
				out,
				rule.m_Name + ": " + std::to_string(found.size()) + " matches (" +
					std::to_string(rule.m_MaxUses) + " allowed)"
			);
		}

		void ReportHot(
			const LintConfig& config,
			const RunInputs& inputs,
			const std::vector<FileFindings>& findings,
			RunReport& report
		)
		{
			std::map<PathKey, std::int64_t> caps;

			for (const UseCap& cap : config.m_HotContainers.m_Caps)
			{
				caps[PathKey(cap.m_Path, cap.m_Name)] = cap.m_Count;
			}

			RuleReport out;

			for (const std::uint32_t file : inputs.m_HotFiles)
			{
				const std::string& path = inputs.m_Files.m_Paths[file];
				std::map<std::string, std::int64_t> seen;

				for (const ContainerUse& use : findings[file].m_ContainerUses)
				{
					if (++seen[use.m_Name] > AllowanceOf(caps, PathKey(path, use.m_Name)))
					{
						out.m_Failures.push_back
						(
							path + ":" + std::to_string(use.m_Line) + ": std::" + use.m_Name +
							" is banned in hot modules (see CONTRIBUTING.md)"
						);
					}
				}
			}

			const std::size_t count = out.m_Failures.size();
			Emit
			(
				report,
				out,
				"hot containers: " + std::to_string(count) + " banned uses in " +
					std::to_string(config.m_HotContainers.m_Dirs.size()) + " hot modules"
			);
		}

		bool ReadAcronymBaseline(
			const std::filesystem::path& path,
			std::set<AcronymKey>& baseline,
			std::string& error
		)
		{
			std::vector<std::vector<std::string>> rows;

			if (!ReadTsv(path, TSV_ACRONYM_COLUMNS, rows, error))
			{
				return false;
			}

			for (const std::vector<std::string>& row : rows)
			{
				baseline.emplace(row[0], row[1], row[2]);
			}

			return true;
		}

		std::string JoinTypes(const std::vector<std::string>& names)
		{
			return Join(names, ",");
		}

		// The rows parity.py compares: F path name lines first depth offset local-types; A path kind name line problem;
		// H path line name (every use, before caps).
		void Dump(
			const LintConfig& config,
			const RunInputs& inputs,
			const std::vector<FileFindings>& findings,
			RunReport& report
		)
		{
			for (const FunctionRow& row : BuildRows(inputs, findings))
			{
				report.m_Output += "F\t" + *row.m_Path + "\t" + row.m_Name + "\t" +
					std::to_string(row.m_Lines) + "\t" + std::to_string(row.m_First) + "\t" +
					std::to_string(row.m_Nesting.m_Depth) + "\t" +
					std::to_string(row.m_Nesting.m_LineOffset) + "\t" +
					JoinTypes(*row.m_LocalTypes) + "\n";
			}

			for (const std::uint32_t file : inputs.m_AcronymFiles)
			{
				const std::string& path = inputs.m_Files.m_Paths[file];
				const std::string stem = FileStem(path);
				const std::string problem = config.m_Acronyms.m_ChecksFilenames
					? AcronymProblem(stem, config.m_Acronyms.m_Preferred)
					: std::string();

				if (!problem.empty())
				{
					report.m_Output += "A\t" + path + "\tfile\t" + stem + "\t1\t" + problem + "\n";
				}

				for (const AcronymFinding& item : findings[file].m_Acronyms)
				{
					report.m_Output += "A\t" + path + "\t" + item.m_Kind + "\t" + item.m_Name +
						"\t" + std::to_string(item.m_Line) + "\t" + item.m_Problem + "\n";
				}
			}

			for (const std::uint32_t file : inputs.m_HotFiles)
			{
				for (const ContainerUse& use : findings[file].m_ContainerUses)
				{
					report.m_Output += "H\t" + inputs.m_Files.m_Paths[file] + "\t" +
						std::to_string(use.m_Line) + "\t" + use.m_Name + "\n";
				}
			}

			for (const std::uint32_t file : inputs.m_AnonymousFiles)
			{
				if (findings[file].m_HasMovableAnonymous)
				{
					report.m_Output += "N\t" + inputs.m_Files.m_Paths[file] + "\n";
				}
			}
		}

		// The anonymous_namespaces line (judge_anonymous_namespaces of Tools/lint.py): more files than max_allowed fails, fewer
		// asks to lower it. A run over the whole tree also writes the file list to ANONYMOUS_LOG, as Tools/check.py does.
		void ReportAnonymous(
			const LintConfig& config,
			const RunOptions& options,
			const RunInputs& inputs,
			const std::vector<FileFindings>& findings,
			RunReport& report
		)
		{
			std::string listed;
			std::int64_t count = 0;

			for (const std::uint32_t file : inputs.m_AnonymousFiles)
			{
				if (findings[file].m_HasMovableAnonymous)
				{
					listed +=
						(options.m_Root / inputs.m_Files.m_Paths[file]).make_preferred().string() +
						"\n";
					++count;
				}
			}

			if (!options.m_HasFileFilter && !options.m_HasContents)
			{
				const std::filesystem::path log = options.m_Root / ANONYMOUS_LOG;
				std::error_code code;
				std::filesystem::create_directories(log.parent_path(), code);
				// the list is a convenience: the report line below stands without it
				static_cast<void>(toolscommon::WriteFileContents(log.string(), listed));
			}

			const std::int64_t maxAllowed = config.m_AnonymousNamespaces.m_MaxAllowed;
			std::string line = std::string(ANONYMOUS_NAMESPACE_LINE) + std::to_string(count) +
				" .cpp files have one inside a named namespace";

			if (count > maxAllowed)
			{
				line += ", " + std::to_string(maxAllowed) +
					" allowed: move the new one out (list in " + std::string(ANONYMOUS_LOG) + ")";
				report.m_FailedRules += 1;
			}
			else if (count < maxAllowed)
			{
				line +=
					": lower [anonymous_namespaces] max_allowed in Tools/lint_rules.toml from " +
					std::to_string(maxAllowed) + " to " + std::to_string(count);
			}
			else
			{
				line += ", as many as allowed";
			}

			report.m_Output += line + "\n";
		}

		bool Judge(
			const LintConfig& config,
			const RunOptions& options,
			const RunInputs& inputs,
			const std::vector<FileFindings>& findings,
			RunReport& report,
			std::string& error
		)
		{
			const Selection& selection = inputs.m_Selection;
			std::map<PathKey, std::int64_t> functionBaseline;
			std::set<AcronymKey> acronymBaseline;
			const bool isFunctionBaselineRead = !selection.m_FunctionLength ||
				ReadFunctionBaseline
				(
					options.m_Root / config.m_FunctionLength.m_Baseline,
					functionBaseline,
					error
				);

			if (!isFunctionBaselineRead ||
				(selection.m_Acronyms &&
				 !ReadAcronymBaseline
				 (
					 options.m_Root / config.m_Acronyms.m_Baseline,
					 acronymBaseline,
					 error
				 )))
			{
				return false;
			}

			if (options.m_IsDump)
			{
				Dump(config, inputs, findings, report);

				return true;
			}

			if (selection.m_Hot)
			{
				ReportHot(config, inputs, findings, report);
			}

			ReportFunctionRules
			(
				config,
				inputs,
				BuildRows(inputs, findings),
				functionBaseline,
				report
			);

			if (selection.m_Acronyms)
			{
				ReportAcronyms(config, inputs, findings, acronymBaseline, report);
			}

			for (std::size_t position = 0; position < inputs.m_Regex.size(); ++position)
			{
				ReportRegex(inputs, findings, position, report);
			}

			if (selection.m_Anonymous)
			{
				ReportAnonymous(config, options, inputs, findings, report);
			}

			return true;
		}
	} // namespace

	bool ParseBaselineCount(std::string_view field, std::int64_t& count)
	{
		const char* const end = field.data() + field.size();
		const std::from_chars_result parsed = std::from_chars(field.data(), end, count);

		return !field.empty() && parsed.ec == std::errc() && parsed.ptr == end;
	}

	bool ScanPaths(
		const std::filesystem::path& root,
		const std::vector<std::string>& dirs,
		const std::vector<std::string>& suffixes,
		const std::vector<std::string>& exemptParts,
		std::vector<std::string>& paths,
		std::string& error
	)
	{
		std::vector<std::string> missing;

		for (const std::string& folder : dirs)
		{
			std::error_code code;

			if (!std::filesystem::is_directory(root / folder, code))
			{
				missing.push_back("'" + folder + "'");
			}
		}

		if (!missing.empty())
		{
			error = "folder(s) " + Join(missing, ", ") + " do not exist under " + root.string();

			return false;
		}

		for (const std::string& folder : dirs)
		{
			if (!ScanFolder(root, folder, suffixes, exemptParts, paths, error))
			{
				return false;
			}
		}

		// overlapping folders (["Source", "Source/UI"]) list a file once, where it first appears
		std::unordered_set<std::string> seen;
		paths.erase
		(
			std::remove_if
			(
				paths.begin(),
				paths.end(),
				[&seen](const std::string& path) { return !seen.insert(path).second; }
			),
			paths.end()
		);

		return true;
	}

	bool RunLint(
		const LintConfig& config,
		const RunOptions& options,
		RunReport& report,
		std::string& error
	)
	{
		RunInputs inputs;

		if (!SelectRules(config, options.m_Only, inputs.m_Selection, error) ||
			!GatherInputs(config, options, inputs, error))
		{
			return false;
		}

		const std::size_t fileCount = inputs.m_Files.m_Paths.size();
		std::vector<FileFindings> findings(fileCount);
		const unsigned workers = toolscommon::ResolveWorkerCount(options.m_Workers, fileCount);
		toolscommon::ParallelFor
		(
			fileCount,
			workers,
			[&](std::size_t index, unsigned)
			{
				AnalyseFile
				(
					config,
					options,
					inputs,
					static_cast<std::uint32_t>(index),
					findings[index]
				);
			}
		);

		for (const FileFindings& found : findings)
		{
			if (!found.m_Error.empty())
			{
				error = found.m_Error;

				return false;
			}
		}

		report = RunReport{};
		report.m_FileCount = fileCount;

		return Judge(config, options, inputs, findings, report, error);
	}
} // namespace prismlint
