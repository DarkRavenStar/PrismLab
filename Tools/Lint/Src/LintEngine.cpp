// Tools/Lint/Src/LintEngine.cpp
// Data layout: one FileTable (structure of arrays: path, what each file is needed for) shared by all rules, one FileFindings
// slot per file filled in parallel, and per-rule index lists into the table that keep each rule's own file order. Judging
// reads the slots in those orders, so the order of the report does not depend on the threads.

#include "LintEngine.h"

#include <algorithm>
#include <atomic>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <map>
#include <numeric>
#include <regex>
#include <set>
#include <system_error>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#include "AnonymousNamespaces.h"
#include "CppRules.h"
#include "CppScan.h"
#include "FastRead.h"
#include "FastWalk.h"
#include "FileIO.h"
#include "LintCache.h"
#include "ParallelFor.h"
#include "ToolTypes.h"

namespace prismlint
{
	namespace
	{
		// The NEEDS_ bits say what a file is needed for; they are the bits of the `computed` mask of a cache record.
		// NEEDS_FUNCTIONS: function_length, local_types, control_nesting
		constexpr u8 NEEDS_FUNCTIONS = COMPUTED_FUNCTIONS;
		constexpr u8 NEEDS_HOT = COMPUTED_HOT; // hot_containers
		// acronym declarations (C++ files of [acronyms])
		constexpr u8 NEEDS_ACRONYMS = COMPUTED_ACRONYMS;
		// nested_anonymous_namespaces (the .cpp files of its dirs)
		constexpr u8 NEEDS_ANONYMOUS = COMPUTED_ANONYMOUS;
		constexpr u8 NEEDS_HEADER_COMMENT = COMPUTED_HEADER_COMMENT;
		constexpr std::string_view CODEFORMAT_FILE_NAME = ".codeformat";
		constexpr std::string_view ANONYMOUS_SUFFIX = ".cpp";
		constexpr std::string_view ANONYMOUS_NAMESPACE_LINE = "anonymous namespaces: ";
		// the file list of nested_anonymous_namespaces, below the root
		constexpr std::string_view ANONYMOUS_LOG = "Build/CheckLogs/LintAnonymousNamespace.log";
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
			bool m_HeaderComment = false;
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
			std::vector<u8> m_Needs;
			std::vector<FileStamp> m_Stamps; // per file: (mtime, size) from the directory listing
			// per file: selected regex positions that scan it
			std::vector<std::vector<u16>> m_RegexRules;
			std::unordered_map<std::string, u32> m_Index;

			u32 Add(const std::string& path, u8 needs, const FileStamp& stamp)
			{
				const auto found = m_Index.find(path);

				if (found != m_Index.end())
				{
					m_Needs[found->second] |= needs;

					return found->second;
				}

				const auto index = static_cast<u32>(m_Paths.size());
				m_Index.emplace(path, index);
				m_Paths.push_back(path);
				m_Needs.push_back(needs);
				m_Stamps.push_back(stamp);
				m_RegexRules.emplace_back();

				return index;
			}
		};

		// One [[regex_rules]] table, compiled once.
		struct CompiledRegex
		{
			const RegexRule* m_Rule = nullptr;
			std::regex m_Pattern;
			std::string m_Error; // the pattern does not compile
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

		// The sort key of Python's Path ordering: the parts of the path joined by a byte below every name byte, lower-cased on
		// Windows, so comparing two keys as strings compares their part lists.
		constexpr char PATH_PART_SEPARATOR = 1;

		std::string PathSortKey(std::string_view relative)
		{
			std::string key(relative);

			for (char& c : key)
			{
				if (c == '/')
				{
					c = PATH_PART_SEPARATOR;
				}
#ifdef _WIN32
				else if (c >= 'A' && c <= 'Z')
				{
					c = static_cast<char>(c - 'A' + 'a');
				}
#endif
			}

			return key;
		}

		bool HasExemptPart(std::string_view relative, const std::vector<std::string>& exemptParts)
		{
			if (exemptParts.empty())
			{
				return false;
			}

			std::size_t start = 0;

			while (start <= relative.size())
			{
				const std::size_t slash = std::min(relative.find('/', start), relative.size());

				if (Contains(exemptParts, relative.substr(start, slash - start)))
				{
					return true;
				}

				start = slash + 1;
			}

			return false;
		}

		// A folder as the rules name it, in the form its files' relative paths start with: forward slashes, no "./", no trailing
		// slash; empty for the root itself. False for a folder outside the root.
		bool NormalFolder(const std::string& folder, std::string& name)
		{
			const std::u8string text = std::filesystem::path(folder).lexically_normal().generic_u8string();

			name.assign(text.begin(), text.end());

			while (!name.empty())
			{
				if (name.back() != '/')
				{
					break;
				}

				name.pop_back();
			}

			if (name == ".")
			{
				name.clear();
			}

			const bool isParent = name.starts_with("..");

			if (isParent)
			{
				return false;
			}

			const bool isAbsolute = std::filesystem::path(name).is_absolute();

			return !isAbsolute;
		}

		// Whether the files of folder `inner` are among those of folder `outer` (both NormalFolder forms).
		bool IsInside(const std::string& inner, const std::string& outer)
		{
			const bool isOuterEmpty = outer.empty();

			if (isOuterEmpty || inner == outer)
			{
				return true;
			}

			const bool isInnerLonger = inner.size() > outer.size();

			if (!isInnerLonger)
			{
				return false;
			}

			const bool hasOuterPrefix = inner.starts_with(outer);

			const char nextCharacter = inner[outer.size()];

			return hasOuterPrefix && nextCharacter == '/';
		}

		// Every regular file under one folder: (sort key, path relative to the root), in Python's sorted(rglob("*")) order.
		struct WalkedFile
		{
			std::string m_Key; // PathSortKey of m_Path
			std::string m_Path; // relative to the root, forward slashes
			// as the directory listing gave them (no extra file access)
			FileStamp m_Stamp;

			bool operator<(const WalkedFile& other) const
			{
				return m_Key < other.m_Key;
			}
		};

		struct WalkedFolder
		{
			std::string m_Folder; // NormalFolder form
			std::vector<WalkedFile> m_Files;
			std::string m_Error;
		};

		// The folders of a run, each walked once (in parallel); a folder inside another is answered from the other's walk, so
		// "Source", "Source/UI" and "Source/Render" cost one directory scan.
		class TreeIndex
		{
		public:
			using Entry = WalkedFile;

			// Whether root/folder is a directory, asked of the file system once per folder.
			bool IsDirectory(const std::filesystem::path& root, const std::string& folder) const
			{
				const auto found = m_Directories.find(folder);

				if (found != m_Directories.end())
				{
					return found->second;
				}

				const bool isDirectory = toolscommon::IsDirectory(root / folder);
				m_Directories.emplace(folder, isDirectory);

				return isDirectory;
			}

			// Lists the folders (those that exist; a missing one is for ScanIndexed to name).
			bool Walk(const std::filesystem::path& root, const std::vector<std::string>& folders, std::string& error)
			{
				m_Walks.clear();
				std::vector<std::string> names;

				for (const std::string& folder : folders)
				{
					std::string name;

					if (!NormalFolder(folder, name))
					{
						error = "folder '" + folder + "' is outside " + root.string();

						return false;
					}

					if (std::find(names.begin(), names.end(), name) == names.end())
					{
						names.push_back(std::move(name));
					}
				}

				for (const std::string& name : names)
				{
					const bool isCovered = std::any_of
					(
						names.begin(),
						names.end(),
						[&](const std::string& other)
						{
							if (other == name)
							{
								return false;
							}

							return IsInside(name, other);
						}
					);

					const bool isUncoveredFolder = isCovered ? false : IsDirectory(root, name);

					if (isUncoveredFolder)
					{
						m_Walks.emplace_back().m_Folder = name;
					}
				}

				// one listing of all folders: every directory is a task of the walk's worker pool
				std::vector<std::string> tops;

				for (const WalkedFolder& walked : m_Walks)
				{
					tops.push_back(walked.m_Folder);
				}

				std::vector<toolscommon::WalkedEntry> entries;

				if (!toolscommon::WalkFolders(root, tops, 0, entries, error))
				{
					return false;
				}

				for (toolscommon::WalkedEntry& entry : entries)
				{
					std::string key = PathSortKey(entry.m_Path);
					m_Walks[entry.m_Top].m_Files.push_back
					(
						{
							std::move(key),
							std::move(entry.m_Path),
							FileStamp
							{
								entry.m_MtimeNs,
								entry.m_Size,
							},
						}
					);
				}

				toolscommon::ParallelFor
				(
					m_Walks.size(),
					toolscommon::ResolveWorkerCount(0, m_Walks.size()),
					[&](std::size_t i, u32)
					{
						std::sort(m_Walks[i].m_Files.begin(), m_Walks[i].m_Files.end());
					}
				);

				return true;
			}

			const std::vector<WalkedFolder>& Walks() const
			{
				return m_Walks;
			}

			// The files of `folder` in order, appended to `files`. False when no walk covers the folder.
			bool Files(const std::string& folder, std::vector<const Entry*>& files) const
			{
				std::string name;

				if (!NormalFolder(folder, name))
				{
					return false;
				}

				for (const WalkedFolder& walked : m_Walks)
				{
					if (!IsInside(name, walked.m_Folder))
					{
						continue;
					}

					const std::string directory = name + "/";
					const bool isNameEmpty = name.empty();

					for (const Entry& file : walked.m_Files)
					{
						const bool isUnderDirectory = file.m_Path.starts_with(directory);

						if (isNameEmpty || name == walked.m_Folder || isUnderDirectory)
						{
							files.push_back(&file);
						}
					}

					return true;
				}

				return false;
			}

		private:
			std::vector<WalkedFolder> m_Walks;
			mutable std::unordered_map<std::string, bool> m_Directories;
		};

		// A wanted file: its path from the root and the stamp the walk read.
		struct ScannedFile
		{
			std::string m_Path;
			FileStamp m_Stamp;
		};

		// The wanted files of one folder, in the order of PathSortKey.
		bool ScanFolder
		(
			const std::filesystem::path& root,
			const TreeIndex& tree,
			const std::string& folder,
			const std::vector<std::string>& suffixes,
			const std::vector<std::string>& exemptParts,
			std::vector<ScannedFile>& scanned,
			std::string& error
		)
		{
			std::vector<const TreeIndex::Entry*> files;

			if (!tree.Files(folder, files))
			{
				// not walked up front: a walk of its own
				TreeIndex own;

				if (!own.Walk(root, { folder }, error))
				{
					return false;
				}

				return ScanFolder(root, own, folder, suffixes, exemptParts, scanned, error);
			}

			for (const TreeIndex::Entry* file : files)
			{
				const std::string& relative = file->m_Path;

				const bool isSuffixMatch = suffixes.empty() ? true : Contains(suffixes, FileSuffix(relative));

				if (!isSuffixMatch)
				{
					continue;
				}

				const bool isExempt = HasExemptPart(relative, exemptParts);

				if (isExempt)
				{
					continue;
				}

				scanned.push_back({ relative, file->m_Stamp });
			}

			return true;
		}

		// ScanPaths over an index: the folders must exist; overlapping folders list a file once, where it first appears.
		bool ScanIndexed
		(
			const std::filesystem::path& root,
			const TreeIndex& tree,
			const std::vector<std::string>& dirs,
			const std::vector<std::string>& suffixes,
			const std::vector<std::string>& exemptParts,
			std::vector<ScannedFile>& scanned,
			std::string& error
		)
		{
			std::vector<std::string> missing;

			for (const std::string& folder : dirs)
			{
				if (!tree.IsDirectory(root, folder))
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
				if (!ScanFolder(root, tree, folder, suffixes, exemptParts, scanned, error))
				{
					return false;
				}
			}

			// overlapping folders (["Source", "Source/UI"]) list a file once, where it first appears
			std::unordered_set<std::string> seen;
			seen.reserve(scanned.size());
			scanned.erase
			(
				std::remove_if
				(
					scanned.begin(),
					scanned.end(),
					[&seen](const ScannedFile& file) { return !seen.insert(file.m_Path).second; }
				),
				scanned.end()
			);

			return true;
		}

		// Every input of a run, gathered before the parallel part.
		struct RunInputs
		{
			Selection m_Selection;
			FileTable m_Files;
			std::vector<u32> m_HotFiles;
			std::vector<u32> m_FunctionFiles;
			std::vector<u32> m_AcronymFiles;
			std::vector<u32> m_AnonymousFiles;
			std::vector<u32> m_HeaderCommentFiles;
			AnonymousNamespaceCheck m_AnonymousCheck;
			std::vector<std::vector<u32>> m_RegexFiles; // per selected regex position
			std::vector<CompiledRegex> m_Regex;
			std::set<std::string> m_Filter;
			bool m_HasFilter = false;
			bool m_PrintAllMatches = false;
			TreeIndex m_Tree; // the folders of every selected rule, walked once
			// the root as UTF-8 with forward slashes, no trailing slash: a file opens at root + '/' + path
			std::string m_RootUTF8;
			// --benchmark: nanoseconds the workers spent per step, summed (each worker adds its own at the end of a file)
			mutable std::atomic<u64> m_ReadNs{ 0 };
			mutable std::atomic<u64> m_AnonymousNs{ 0 };
			mutable std::atomic<u64> m_RulesNs{ 0 };
		};

		// The given file indices, biggest file first: the workers take them in this order, so the last files left for them are
		// small ones and no worker is still reading a large one when the others are done.
		std::vector<u32> LargestFirst(const RunInputs& inputs, std::vector<u32> order)
		{
			std::stable_sort
			(
				order.begin(),
				order.end(),
				[&inputs](u32 a, u32 b)
				{
					return inputs.m_Files.m_Stamps[a].m_Size > inputs.m_Files.m_Stamps[b].m_Size;
				}
			);

			return order;
		}

		using Clock = std::chrono::steady_clock;
		constexpr double NANOSECONDS_PER_MILLISECOND = 1e6;

		u64 ElapsedNs(Clock::time_point since)
		{
			return static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - since).count());
		}

		double ToMs(u64 nanoseconds)
		{
			return static_cast<double>(nanoseconds) / NANOSECONDS_PER_MILLISECOND;
		}

		// The enabled rule names in report order, and the disabled ones.
		void ListRules(const LintConfig& config, std::vector<std::string>& enabled, std::vector<std::string>& disabled)
		{
			const std::pair<std::string_view, const RuleSwitch*> builtIns[] =
			{
				{ RULE_HOT_CONTAINERS, &config.m_HotContainers },
				{ RULE_FUNCTION_LENGTH, &config.m_FunctionLength },
				{ RULE_LOCAL_TYPES, &config.m_LocalTypes },
				{ RULE_CONTROL_NESTING, &config.m_ControlNesting },
				{ RULE_ACRONYMS, &config.m_Acronyms },
				{ RULE_HEADER_COMMENT, &config.m_HeaderComment },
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
				(config.m_AnonymousNamespaces.m_IsEnabled ? enabled : disabled).emplace_back(RULE_ANONYMOUS_NAMESPACES);
			}
		}

		// The names to run: every enabled rule, or those of `only` (aliases resolved; a disabled or unknown one is an error).
		bool ResolveNames
		(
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
				error = "lint rule(s) " + Join(off, ", ") + " are disabled (enabled = false in Tools/LintRules.toml): not run";

				return false;
			}

			if (!unknown.empty())
			{
				error = "unknown lint rule(s) " + Join(unknown, ", ") + "; known: " + Join(names, ", ");

				return false;
			}

			std::erase_if
			(
				names,
				[&](const std::string& name) { return wanted.count(name) == 0; }
			);

			return true;
		}

		bool SelectRules
		(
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
			selection.m_HeaderComment = Contains(names, RULE_HEADER_COMMENT);

			for (std::size_t i = 0; i < config.m_RegexRules.size(); ++i)
			{
				const RegexRule& rule = config.m_RegexRules[i];

				if (!rule.m_IsEnabled)
				{
					continue;
				}

				const bool isNamed = Contains(names, rule.m_Name);

				if (isNamed)
				{
					selection.m_Regex.push_back(i);
				}
			}

			return true;
		}

		// How an existing baseline file looks, so a rewrite keeps it: the comment block above its rows and its line ending.
		struct BaselineLayout
		{
			bool m_IsPresent = false;
			// the leading comment / blank lines as stored (line endings included)
			std::string m_Header;
			bool m_IsCrlf = false;
		};

		BaselineLayout LayoutOf(const std::string& text)
		{
			BaselineLayout layout;
			layout.m_IsPresent = true;
			const std::size_t firstBreak = text.find('\n');
			layout.m_IsCrlf = firstBreak != std::string::npos && firstBreak > 0 && text[firstBreak - 1] == '\r';
			std::size_t start = 0;

			while (start < text.size())
			{
				const std::size_t end = std::min(text.find('\n', start), text.size());
				const std::string_view line = std::string_view(text).substr(start, end - start);
				const bool isBlank = line.find_first_not_of(" \t\v\f\r") == std::string_view::npos;

				const bool isComment = line.starts_with("#");

				if (!isBlank && !isComment)
				{
					break;
				}

				start = std::min(end + 1, text.size());
			}

			layout.m_Header = text.substr(0, start);

			return layout;
		}

		// Rows of a tab-separated baseline; # starts a comment line; every row has `columns` fields. `layout` tells whether the
		// file exists (a missing baseline is an empty one) and how it is laid out.
		bool ReadTSV
		(
			const std::filesystem::path& path,
			std::size_t columns,
			std::vector<std::vector<std::string>>& rows,
			BaselineLayout& layout,
			std::string& error
		)
		{
			std::string text;
			layout = BaselineLayout{};

			if (!toolscommon::ReadFileContents(path.string(), text))
			{
				return true; // a missing baseline is an empty one
			}

			layout = LayoutOf(text);
			text = NormalizeSource(text);

			for (std::size_t start = 0; start < text.size();)
			{
				const std::size_t end = std::min(text.find('\n', start), text.size());
				const std::string line = text.substr(start, end - start);
				start = end + 1;
				const bool isBlank = line.find_first_not_of(" \t\v\f") == std::string::npos;

				const bool isComment = line.starts_with("#");

				if (isBlank || isComment)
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
					error = "baseline row needs " + std::to_string(columns) + " tab-separated fields: '" + line + "' (" +
						path.string() + ")";

					return false;
				}

				rows.push_back(std::move(fields));
			}

			return true;
		}

		bool AddRuleFiles
		(
			const std::filesystem::path& root,
			RunInputs& inputs,
			const std::vector<std::string>& dirs,
			const std::vector<std::string>& suffixes,
			const std::vector<std::string>& exemptParts,
			u8 needs,
			std::vector<u32>& list,
			std::string& error
		)
		{
			std::vector<ScannedFile> scanned;

			if (!ScanIndexed(root, inputs.m_Tree, dirs, suffixes, exemptParts, scanned, error))
			{
				return false;
			}

			for (const ScannedFile& file : scanned)
			{
				const bool isInFilter = inputs.m_HasFilter ? inputs.m_Filter.count(file.m_Path) != 0 : true;

				if (isInFilter)
				{
					list.push_back(inputs.m_Files.Add(file.m_Path, needs, file.m_Stamp));
				}
			}

			return true;
		}

		bool IsCppFile(std::string_view relative)
		{
			return std::find(std::begin(CPP_SUFFIXES), std::end(CPP_SUFFIXES), FileSuffix(relative)) != std::end(CPP_SUFFIXES);
		}

		// Acronyms read every file of their folders: the name of each, the declarations of the C++ ones.
		bool AddAcronymFiles(const std::filesystem::path& root, const AcronymRule& rule, RunInputs& inputs, std::string& error)
		{
			std::vector<ScannedFile> scanned;

			if (!ScanIndexed(root, inputs.m_Tree, rule.m_ScanDirs, {}, rule.m_ExemptParts, scanned, error))
			{
				return false;
			}

			for (const ScannedFile& file : scanned)
			{
				const u8 needs = rule.m_ChecksDeclarations && IsCppFile(file.m_Path) ? NEEDS_ACRONYMS : 0;

				const bool isInFilter = inputs.m_HasFilter ? inputs.m_Filter.count(file.m_Path) != 0 : true;

				if (isInFilter)
				{
					inputs.m_AcronymFiles.push_back(inputs.m_Files.Add(file.m_Path, needs, file.m_Stamp));
				}
			}

			return true;
		}

		bool AddRegexRules(const LintConfig& config, const std::filesystem::path& root, RunInputs& inputs, std::string& error)
		{
			for (std::size_t position = 0; position < inputs.m_Selection.m_Regex.size(); ++position)
			{
				CompiledRegex& compiled = inputs.m_Regex.emplace_back();
				compiled.m_Rule = &config.m_RegexRules[inputs.m_Selection.m_Regex[position]];
				std::vector<u32>& list = inputs.m_RegexFiles.emplace_back();

				try
				{
					if (!compiled.m_Rule->m_Pattern.empty())
					{
						compiled.m_Pattern = std::regex(compiled.m_Rule->m_Pattern, std::regex::ECMAScript);
					}
				}
				catch (const std::regex_error& problem)
				{
					compiled.m_Error = problem.what();
					continue;
				}

				const RegexRule& rule = *compiled.m_Rule;

				if (!AddRuleFiles(root, inputs, rule.m_Dirs, rule.m_Suffixes, rule.m_ExemptParts, 0, list, error))
				{
					return false;
				}

				const auto rulePosition = static_cast<u16>(position);

				for (const u32 file : list)
				{
					std::vector<u16>& rules = inputs.m_Files.m_RegexRules[file];

					// positions arrive in order, so a repeat of this rule is always the last entry
					const bool isRepeat = rules.empty() ? false : rules.back() == rulePosition;

					if (!isRepeat)
					{
						rules.push_back(rulePosition);
					}
				}
			}

			return true;
		}

		// --update-baseline of a rule whose baseline file is missing is refused (a deleted baseline must never turn today's
		// violations into accepted debt); --init-baseline creates it. Neither runs on a subset of the files: a row of a file that was
		// not scanned would look fixed and be dropped.
		bool CheckBaselineRequest
		(
			const LintConfig& config,
			const RunOptions& options,
			const Selection& selection,
			std::string& error
		)
		{
			if (!options.m_UpdateBaseline)
			{
				return true;
			}

			if (options.m_HasFileFilter)
			{
				error =
					"--update-baseline and --init-baseline read the whole tree: they cannot be combined with --file or --staged";

				return false;
			}

			std::vector<std::string> missing;
			const std::pair<bool, const std::string*> baselines[] =
			{
				{ selection.m_FunctionLength, &config.m_FunctionLength.m_Baseline },
				{ selection.m_Acronyms, &config.m_Acronyms.m_Baseline },
			};

			for (const auto& [isSelected, baseline] : baselines)
			{
				std::error_code ignored;

				const bool isBaselineMissing =
					isSelected ? !std::filesystem::is_regular_file(options.m_Root / *baseline, ignored) : false;

				if (isBaselineMissing)
				{
					missing.push_back(*baseline);
				}
			}

			const bool hasMissing = !missing.empty();

			if (hasMissing && !options.m_InitBaseline)
			{
				error = "baseline file(s) " + Join(missing, ", ") +
					" missing: restore them (git checkout), or pass --init-baseline to create a brand-new baseline holding every "
					"current violation";

				return false;
			}

			return true;
		}

		// Walks every folder the selected rules read, once each and in parallel (a folder that does not exist is left to the rule's
		// own check, which names it).
		bool WalkRuleFolders(const LintConfig& config, const std::filesystem::path& root, RunInputs& inputs, std::string& error)
		{
			const Selection& selection = inputs.m_Selection;
			std::vector<std::string> wanted;
			const auto add = [&](const std::vector<std::string>& dirs)
			{
				wanted.insert(wanted.end(), dirs.begin(), dirs.end());
			};

			if (selection.m_Hot)
			{
				add(config.m_HotContainers.m_Dirs);
			}

			if (selection.NeedsFunctionRows())
			{
				add(config.m_FunctionLength.m_ScanDirs);
			}

			if (selection.m_Acronyms)
			{
				add(config.m_Acronyms.m_ScanDirs);
			}

			if (selection.m_Anonymous)
			{
				add(config.m_AnonymousNamespaces.m_Dirs);
			}

			if (selection.m_HeaderComment)
			{
				add(config.m_HeaderComment.m_Dirs);
			}

			for (const std::size_t rule : selection.m_Regex)
			{
				add(config.m_RegexRules[rule].m_Dirs);
			}

			return inputs.m_Tree.Walk(root, wanted, error);
		}

		// The files of the anonymous-namespace rule: its check is prepared first, then the folders it reads are listed.
		bool AddAnonymousNamespaceFiles
		(
			const LintConfig& config,
			const std::filesystem::path& root,
			RunInputs& inputs,
			std::string& error
		)
		{
			const AnonymousNamespacesRule& anonymous = config.m_AnonymousNamespaces;
			const bool isCheckPrepared =
				PrepareAnonymousNamespaceCheck(root, anonymous.m_PassName, inputs.m_AnonymousCheck, error);

			if (!isCheckPrepared)
			{
				return false;
			}

			return AddRuleFiles
			(
				root,
				inputs,
				anonymous.m_Dirs,
				{ std::string(ANONYMOUS_SUFFIX) },
				anonymous.m_ExemptParts,
				NEEDS_ANONYMOUS,
				inputs.m_AnonymousFiles,
				error
			);
		}

		bool GatherInputs(const LintConfig& config, const RunOptions& options, RunInputs& inputs, std::string& error)
		{
			const Selection& selection = inputs.m_Selection;
			const std::filesystem::path& root = options.m_Root;
			const HotContainersRule& hot = config.m_HotContainers;
			const FunctionLengthRule& functions = config.m_FunctionLength;
			inputs.m_HasFilter = options.m_HasFileFilter;
			inputs.m_PrintAllMatches = options.m_PrintAllMatches;
			inputs.m_Filter.insert(options.m_Files.begin(), options.m_Files.end());

			if (!WalkRuleFolders(config, root, inputs, error))
			{
				return false;
			}

			if (selection.m_Hot)
			{
				const bool areHotFilesListed = AddRuleFiles
				(
					root,
					inputs,
					hot.m_Dirs,
					hot.m_Suffixes,
					hot.m_ExemptParts,
					NEEDS_HOT,
					inputs.m_HotFiles,
					error
				);

				if (!areHotFilesListed)
				{
					return false;
				}
			}

			if (selection.NeedsFunctionRows())
			{
				const bool areFunctionsListed = AddRuleFiles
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

				if (!areFunctionsListed)
				{
					return false;
				}
			}

			if (selection.m_Acronyms)
			{
				const bool areAcronymFilesListed = AddAcronymFiles(root, config.m_Acronyms, inputs, error);

				if (!areAcronymFilesListed)
				{
					return false;
				}
			}

			if (selection.m_Anonymous)
			{
				const bool areAnonymousFilesListed = AddAnonymousNamespaceFiles(config, root, inputs, error);

				if (!areAnonymousFilesListed)
				{
					return false;
				}
			}

			if (selection.m_HeaderComment)
			{
				const HeaderCommentRule& header = config.m_HeaderComment;
				const bool areHeaderFilesListed = AddRuleFiles
				(
					root,
					inputs,
					header.m_Dirs,
					header.m_Suffixes,
					header.m_ExemptParts,
					NEEDS_HEADER_COMMENT,
					inputs.m_HeaderCommentFiles,
					error
				);

				if (!areHeaderFilesListed)
				{
					return false;
				}
			}

			return AddRegexRules(config, root, inputs, error);
		}

		bool HasHeaderCommentViolation(std::string_view text)
		{
			std::size_t pos = 0;

			if (text.starts_with(toolscommon::UTF8_BYTE_ORDER_MARK))
			{
				pos = toolscommon::UTF8_BYTE_ORDER_MARK.size();
			}

			const std::size_t first = pos;
			const std::size_t textSize = text.size();

			while (text.substr(pos, 2) == "//")
			{
				const std::size_t end = text.find('\n', pos);

				if (end == std::string_view::npos)
				{
					return false;
				}

				pos = end + 1;
			}

			if (pos == first || pos == textSize)
			{
				return false;
			}

			while (pos < textSize && (text[pos] == ' ' || text[pos] == '\t'))
			{
				++pos;
			}

			return pos < textSize && text[pos] != '\n' && !(text[pos] == '\r' && pos + 1 < textSize && text[pos + 1] == '\n');
		}

		// A first-line rule: the file starts with the rule's line, `{path}` replaced by the file's path, or (after a
		// `#!` line) has it as its second line. A file that does not is one finding, on the line that should hold it.
		void RunFirstLine(const SourceFile& file, const RegexRule& rule, const std::string& path, std::vector<u32>& lines)
		{
			std::string expected = rule.m_FirstLine;
			const std::size_t at = expected.find("{path}");

			if (at != std::string::npos)
			{
				expected.replace(at, 6, path);
			}

			std::string_view text = file.m_Text;
			text.remove_prefix(!text.empty() && text.front() == BYTE_ORDER_MARK_STAND_IN ? 1 : 0);
			u32 line = 1;

			if (text.starts_with("#!"))
			{
				const std::size_t newline = text.find('\n');
				text.remove_prefix(newline == std::string_view::npos ? text.size() : newline + 1);
				line = 2;
			}

			const std::size_t end = std::min(text.size(), text.find('\n'));

			if (text.substr(0, end) != expected)
			{
				lines.push_back(line);
			}
		}

		void RunRegex
		(
			const SourceFile& file,
			const CompiledRegex& compiled,
			const std::string& path,
			std::vector<u32>& lines,
			std::string& error
		)
		{
			if (!compiled.m_Rule->m_FirstLine.empty())
			{
				RunFirstLine(file, *compiled.m_Rule, path, lines);

				return;
			}

			const std::string& text = compiled.m_Rule->m_IsCodeOnly ? file.m_Code : file.m_Text;

			try
			{
				for (auto it = std::sregex_iterator(text.begin(), text.end(), compiled.m_Pattern); it != std::sregex_iterator();
					 ++it)
				{
					lines.push_back(file.LineOf(static_cast<std::size_t>(it->position())));
				}
			}
			catch (const std::regex_error& problem)
			{
				error = compiled.m_Rule->m_Name + ": the pattern failed on this file: " + problem.what();
			}
		}

		std::string_view LastNamePart(std::string_view qualified)
		{
			const std::size_t separator = qualified.rfind("::");

			return separator == std::string_view::npos
				? qualified
				: qualified.substr(separator + 2);
		}

		// The acronym findings of the type and function declarations of one file.
		void FindAcronymDeclarations
		(
			const SourceFile& file,
			const std::vector<FunctionDefinition>& definitions,
			const std::vector<FunctionDeclaration>& declarations,
			const std::vector<std::string>& preferred,
			std::vector<AcronymFinding>& found
		)
		{
			for (const NamedDeclaration& named : FindTypeDeclarations(file))
			{
				std::string problem = AcronymProblem(named.m_Name, preferred);

				if (!problem.empty())
				{
					found.push_back({ "type", named.m_Name, file.LineOf(named.m_Offset), std::move(problem) });
				}
			}

			std::vector<std::pair<std::string_view, u32>> functions;

			for (const FunctionDefinition& definition : definitions)
			{
				functions.emplace_back(definition.m_Name, file.LineOf(definition.m_Open));
			}

			for (const FunctionDeclaration& declaration : declarations)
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

		void MeasureFunctions
		(
			const SourceFile& file,
			const Selection& selection,
			const std::vector<FunctionDefinition>& definitions,
			FileFindings& findings
		)
		{
			findings.m_Functions.reserve(definitions.size());

			for (const FunctionDefinition& function : definitions)
			{
				FunctionFact& fact = findings.m_Functions.emplace_back();
				fact.m_Name = function.m_Name;
				fact.m_FirstLine = file.LineOf(function.m_Open);
				fact.m_LastLine = file.LineOf(function.m_Close);

				if (selection.m_Nesting)
				{
					fact.m_Nesting = ControlNesting(file, function);
				}

				if (selection.m_LocalTypes)
				{
					fact.m_LocalTypes = LocalTypeNames(file, function);
				}
			}
		}

		// Reads one file and computes everything the selected rules need from it. bytes is the buffer of the calling worker, reused
		// between files. It is no thread_local: MinGW GCC 16 corrupts the heap when a thread that owns such a string ends.
		void AnalyseFile
		(
			const LintConfig& config,
			const RunOptions& options,
			const RunInputs& inputs,
			u32 index,
			std::string& bytes,
			FileFindings& findings
		)
		{
			const u8 needs = inputs.m_Files.m_Needs[index];
			const std::vector<u16>& regexRules = inputs.m_Files.m_RegexRules[index];

			const bool areRegexRulesEmpty = regexRules.empty();

			if (needs == 0 && areRegexRulesEmpty)
			{
				return; // only its name is checked
			}

			SourceFile file;
			bool isRead = false;
			const Clock::time_point readStart = Clock::now();
			const std::string& path = inputs.m_Files.m_Paths[index];

			// the one read of the file: every rule below reads these bytes
			if (options.m_HasContents)
			{
				const auto content = options.m_Contents.find(path);
				isRead = content != options.m_Contents.end();
				bytes = isRead ? content->second : std::string();
			}
			else
			{
				isRead = toolscommon::ReadFileInto(inputs.m_RootUTF8 + "/" + path, bytes);
			}

			inputs.m_ReadNs += ElapsedNs(readStart);

			if (!isRead)
			{
				findings.m_Error = "cannot read " + path;

				return;
			}

			Clock::time_point stepStart = Clock::now();

			if ((needs & NEEDS_HEADER_COMMENT) != 0)
			{
				findings.m_HasHeaderCommentViolation = HasHeaderCommentViolation(bytes);
			}

			file.m_Text = NormalizeSource(bytes);
			const u8 needsStructure = needs & (NEEDS_FUNCTIONS | NEEDS_ACRONYMS | NEEDS_ANONYMOUS);

			PrepareSource(file, needsStructure != 0);
			// Scanner-backed policy tables need directive-free code, but not the structural offset arrays.
			bool needsCompound = false;

			for (const u16 position : regexRules)
			{
				needsCompound |= !inputs.m_Regex[position].m_Rule->m_Scanner.empty();
			}

			if (needsCompound && needsStructure == 0)
			{
				file.m_Stripped = StripPreprocessor(file.m_Code);
			}

			inputs.m_RulesNs += ElapsedNs(stepStart);

			if ((needs & NEEDS_ANONYMOUS) != 0)
			{
				// codeformat reads the stored bytes (CR LF kept), so the pass sees them too; it runs only on a file whose own
				// blanked text can hold an anonymous namespace inside a named one
				stepStart = Clock::now();
				std::string anonymousError;
				const bool isPossible = MayHaveNestedAnonymousNamespace(file.m_Stripped, file.m_Braces);

				if (!HasMovableAnonymousNamespace
				(
					inputs.m_AnonymousCheck,
					path,
					bytes,
					isPossible,
					findings.m_HasMovableAnonymous,
					anonymousError
				))
				{
					findings.m_Error = anonymousError;

					return;
				}

				inputs.m_AnonymousNs += ElapsedNs(stepStart);
			}

			if ((needs & ~(NEEDS_ANONYMOUS | NEEDS_HEADER_COMMENT)) == 0 && areRegexRulesEmpty)
			{
				return;
			}

			stepStart = Clock::now();

			std::vector<FunctionDefinition> definitions;
			std::vector<FunctionDeclaration> declarations;

			if ((needs & (NEEDS_FUNCTIONS | NEEDS_ACRONYMS)) != 0)
			{
				ScanFunctions(file, definitions, declarations);
			}

			if ((needs & NEEDS_FUNCTIONS) != 0)
			{
				MeasureFunctions(file, inputs.m_Selection, definitions, findings);
			}

			if ((needs & NEEDS_HOT) != 0)
			{
				findings.m_ContainerUses = FindContainerUses(file, config.m_HotContainers.m_Banned);
			}

			if ((needs & NEEDS_ACRONYMS) != 0)
			{
				FindAcronymDeclarations(file, definitions, declarations, config.m_Acronyms.m_Preferred, findings.m_Acronyms);
			}

			findings.m_RegexLines.resize(inputs.m_Regex.size());
			const CompoundExpressions compound = needsCompound ? FindCompoundExpressions(file) : CompoundExpressions{};

			for (const u16 position : regexRules)
			{
				const std::string& scanner = inputs.m_Regex[position].m_Rule->m_Scanner;

				if (!scanner.empty())
				{
					findings.m_RegexLines[position] =
						scanner == "compound_condition" ? compound.m_Conditions : compound.m_Returns;
				}
				else
				{
					RunRegex(file, inputs.m_Regex[position], path, findings.m_RegexLines[position], findings.m_Error);
				}
			}

			inputs.m_RulesNs += ElapsedNs(stepStart);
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

		// One function as the judges see it.
		struct FunctionRow
		{
			const std::string* m_Path = nullptr;
			// qualified, with #N from the second definition of a name in one file; views the findings, or an owned name
			std::string_view m_Name;
			i64 m_Lines = 0;
			u32 m_First = 0;
			const std::vector<std::string>* m_LocalTypes = nullptr;
			Nesting m_Nesting;
		};

		// The rows of the function rules. `owned` keeps the names made for repeated definitions at stable addresses.
		std::vector<FunctionRow> BuildRows
		(
			const RunInputs& inputs,
			const std::vector<FileFindings>& findings,
			std::deque<std::string>& owned
		)
		{
			std::vector<FunctionRow> rows;
			std::size_t total = 0;

			for (const u32 file : inputs.m_FunctionFiles)
			{
				total += findings[file].m_Functions.size();
			}

			rows.reserve(total);
			std::unordered_map<std::string_view, int> seen;

			for (const u32 file : inputs.m_FunctionFiles)
			{
				const FileFindings& found = findings[file];
				seen.clear();

				for (const FunctionFact& fact : found.m_Functions)
				{
					const std::string& name = fact.m_Name;
					const int count = ++seen[name];
					FunctionRow row;
					row.m_Path = &inputs.m_Files.m_Paths[file];
					row.m_Name = name;

					if (count != 1)
					{
						row.m_Name = owned.emplace_back(name + std::string(DUPLICATE_MARK) + std::to_string(count));
					}

					row.m_Lines = static_cast<i64>(fact.m_LastLine) - fact.m_FirstLine + 1;
					row.m_First = fact.m_FirstLine;
					row.m_LocalTypes = &fact.m_LocalTypes;
					row.m_Nesting = fact.m_Nesting;
					rows.push_back(row);
				}
			}

			return rows;
		}

		// An allowance counts the whole tree, so only a run on the whole tree can say that it may go down.
		bool CanLowerAllowance(const RunInputs& inputs, std::size_t count, i64 allowance)
		{
			return !inputs.m_HasFilter && static_cast<i64>(count) < allowance;
		}

		// A note about a baseline or allowance row is only given when its file was scanned (always, without --file).
		bool IsNoted(const RunInputs& inputs, const std::string& path)
		{
			return inputs.m_HasFilter ? inputs.m_Filter.count(path) != 0 : true;
		}

		// The rows of a baseline or allowance table, numbered in their sorted key order (the order of the notes), with a hash
		// lookup of a (path, name) pair that allocates nothing. Used by one thread (the judge).
		class KeyTable
		{
		public:
			static constexpr std::size_t NONE = static_cast<std::size_t>(-1);
			// below every byte of a path or a name
			static constexpr char KEY_SEPARATOR = 1;

			explicit KeyTable(const std::map<PathKey, i64>& ordered)
			{
				m_Keys.reserve(ordered.size());
				m_Values.reserve(ordered.size());
				m_Slots.reserve(ordered.size());

				for (const auto& [key, value] : ordered)
				{
					Compose(key.first, key.second);
					m_Slots.emplace(m_Scratch, m_Keys.size());
					m_Keys.push_back(&key);
					m_Values.push_back(value);
				}
			}

			std::size_t Size() const
			{
				return m_Keys.size();
			}

			const PathKey& KeyAt(std::size_t slot) const
			{
				return *m_Keys[slot];
			}

			i64 ValueAt(std::size_t slot) const
			{
				return m_Values[slot];
			}

			std::size_t Find(std::string_view path, std::string_view name) const
			{
				if (m_Slots.empty())
				{
					return NONE;
				}

				Compose(path, name);
				const auto found = m_Slots.find(m_Scratch);

				return found == m_Slots.end() ? NONE : found->second;
			}

		private:
			void Compose(std::string_view path, std::string_view name) const
			{
				m_Scratch.assign(path);
				m_Scratch.push_back(KEY_SEPARATOR);
				m_Scratch.append(name);
			}

			std::vector<const PathKey*> m_Keys;
			std::vector<i64> m_Values;
			std::unordered_map<std::string, std::size_t> m_Slots;
			mutable std::string m_Scratch;
		};

		RuleReport JudgeFunctionLength
		(
			const RunInputs& inputs,
			const std::vector<FunctionRow>& rows,
			const std::map<PathKey, i64>& baseline,
			i64 maxLines
		)
		{
			RuleReport out;
			const KeyTable table(baseline);
			// the longest definition of each baseline row; -1: the function was not found
			std::vector<i64> longest(table.Size(), -1);

			for (const FunctionRow& row : rows)
			{
				const std::size_t slot = table.Find(*row.m_Path, row.m_Name);

				if (slot != KeyTable::NONE)
				{
					longest[slot] = std::max(longest[slot], row.m_Lines);
				}

				if (row.m_Lines <= maxLines)
				{
					continue;
				}

				const std::string where = *row.m_Path + ":" + std::to_string(row.m_First) + ": " + std::string(row.m_Name);

				if (slot == KeyTable::NONE)
				{
					out.m_Failures.push_back
					(
						where + " is " + std::to_string(row.m_Lines) + " lines, over the " + std::to_string(maxLines) +
						"-line limit: split it"
					);
				}
				else if (row.m_Lines > table.ValueAt(slot))
				{
					out.m_Failures.push_back
					(
						where + " grew to " + std::to_string(row.m_Lines) + " lines, its baseline allows " +
						std::to_string(table.ValueAt(slot)) + ": shrink it"
					);
				}
			}

			for (std::size_t slot = 0; slot < table.Size(); ++slot)
			{
				const PathKey& key = table.KeyAt(slot);
				const std::string where = key.first + ": " + key.second;

				if (!IsNoted(inputs, key.first))
				{
					continue;
				}

				if (longest[slot] < 0 || longest[slot] <= maxLines)
				{
					out.m_Notes.push_back(where +
						" is gone or fits now: drop its row from the function_length baseline");
				}
				else if (longest[slot] < table.ValueAt(slot))
				{
					out.m_Notes.push_back
					(
						where + " shrank to " + std::to_string(longest[slot]) +
						" lines: lower its function_length baseline row from " + std::to_string(table.ValueAt(slot))
					);
				}
			}

			return out;
		}

		std::map<PathKey, i64> AllowanceMap(const std::vector<Allowance>& allowances)
		{
			std::map<PathKey, i64> out;

			for (const Allowance& row : allowances)
			{
				out[PathKey(row.m_Path, row.m_Name)] = row.m_Max;
			}

			return out;
		}

		i64 AllowanceOf(const std::map<PathKey, i64>& allowed, const PathKey& key)
		{
			const auto found = allowed.find(key);

			return found == allowed.end() ? 0 : found->second;
		}

		RuleReport JudgeLocalTypes(const std::vector<FunctionRow>& rows, const std::map<PathKey, i64>& allowed)
		{
			RuleReport out;
			const KeyTable table(allowed);
			std::vector<i64> counts(table.Size(), 0);

			for (const FunctionRow& row : rows)
			{
				if (row.m_LocalTypes->empty())
				{
					continue;
				}

				const std::size_t slot = table.Find(*row.m_Path, row.m_Name);
				const i64 allowance = slot == KeyTable::NONE ? 0 : table.ValueAt(slot);

				for (const std::string& typeName : *row.m_LocalTypes)
				{
					// a function without an allowance fails on its first local type
					const i64 count = slot == KeyTable::NONE ? 1 : ++counts[slot];

					if (count > allowance)
					{
						out.m_Failures.push_back
						(
							*row.m_Path + ":" + std::to_string(row.m_First) + ": " + std::string(row.m_Name) +
							" defines the local type " + typeName + ": move it to the anonymous namespace"
						);
					}
				}
			}

			return out;
		}

		RuleReport JudgeNesting
		(
			const RunInputs& inputs,
			const std::vector<FunctionRow>& rows,
			const std::map<PathKey, i64>& allowed,
			i64 maxDepth
		)
		{
			RuleReport out;
			const KeyTable table(allowed);
			std::vector<i64> deepest(table.Size(), 0);

			for (const FunctionRow& row : rows)
			{
				const i64 depth = row.m_Nesting.m_Depth;
				const std::size_t slot = table.Find(*row.m_Path, row.m_Name);

				if (slot != KeyTable::NONE)
				{
					deepest[slot] = std::max(deepest[slot], depth);
				}

				const i64 allowance = slot == KeyTable::NONE ? 0 : table.ValueAt(slot);

				if (depth > std::max(maxDepth, allowance))
				{
					out.m_Failures.push_back
					(
						*row.m_Path + ":" + std::to_string(row.m_First + row.m_Nesting.m_LineOffset) + ": " +
						std::string(row.m_Name) + " nests control flow " + std::to_string(depth) + " deep, over the " +
						std::to_string(maxDepth) + "-level limit: flatten it with early return / continue or a helper"
					);
				}
			}

			for (std::size_t slot = 0; slot < table.Size(); ++slot)
			{
				const PathKey& key = table.KeyAt(slot);

				const bool isNoted = IsNoted(inputs, key.first);

				if (!isNoted)
				{
					continue;
				}

				if (deepest[slot] < table.ValueAt(slot))
				{
					out.m_Notes.push_back
					(
						key.first + ": " + key.second + " nests " + std::to_string(deepest[slot]) +
						" deep now: lower or drop its [control_nesting] allowance"
					);
				}
			}

			return out;
		}

		void ReportFunctionRules
		(
			const LintConfig& config,
			const RunInputs& inputs,
			const std::vector<FunctionRow>& rows,
			const std::map<PathKey, i64>& baseline,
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
					"functions: " + std::to_string(rows.size()) + " in " + std::to_string(inputs.m_FunctionFiles.size()) +
						" files, " + std::to_string(over) + " over " + std::to_string(lengths.m_MaxLines) + " lines (" +
						std::to_string(baseline.size()) + " baseline rows)"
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
						std::to_string(AllowanceMap(config.m_LocalTypes.m_Allowed).size()) + " allowed)"
				);
			}

			if (selection.m_Nesting)
			{
				const std::map<PathKey, i64> allowed = AllowanceMap(config.m_ControlNesting.m_Allowed);

				u32 deepest = 0;

				for (const FunctionRow& row : rows)
				{
					deepest = std::max(deepest, row.m_Nesting.m_Depth);
				}

				Emit
				(
					report,
					JudgeNesting(inputs, rows, allowed, config.m_ControlNesting.m_MaxDepth),
					"control nesting: deepest " + std::to_string(deepest) + " (limit " +
						std::to_string(config.m_ControlNesting.m_MaxDepth) + ", " + std::to_string(allowed.size()) +
						" allowed deeper)"
				);
			}
		}

		bool ReadFunctionBaseline
		(
			const std::filesystem::path& path,
			std::map<PathKey, i64>& baseline,
			BaselineLayout& layout,
			std::string& error
		)
		{
			std::vector<std::vector<std::string>> rows;

			if (!ReadTSV(path, TSV_FUNCTION_COLUMNS, rows, layout, error))
			{
				return false;
			}

			for (const std::vector<std::string>& row : rows)
			{
				i64 count = 0;

				if (!ParseBaselineCount(row[2], count))
				{
					error = "baseline count is not a whole number: '" + row[2] + "' (" + path.string() + ")";

					return false;
				}

				baseline[PathKey(row[0], row[1])] = count;
			}

			return true;
		}

		using AcronymKey = std::tuple<std::string, std::string, std::string>; // (path, kind, name)

		// What --update-baseline and --init-baseline write: the header lines of a baseline file, so a rewritten file
		// differs from the old one only in its rows.
		constexpr std::string_view FUNCTION_BASELINE_HEADER_FIRST = "# Functions over ";
		constexpr std::string_view FUNCTION_BASELINE_HEADER_REST =
			" lines that existed before the limit (Tools/Lint.py function_length). A listed function may\n"
			"# not grow past its count; lower a count when the function shrinks and drop the row when it fits. Never add rows.\n";
		constexpr std::string_view ACRONYM_BASELINE_HEADER =
			"# PascalCase names that spell an acronym in title case and are allowed for now (path, kind, name).\n"
			"# Rename them and drop their rows; never add rows (python -IB Tools/Lint.py --update-baseline only removes).\n";

		// The folders above a file whose name spells a preferred acronym in title case (a folder Cli instead of CLI).
		// A folder is reported with the first file found below it: `reportedFolders` holds the folders already looked at in this
		// run, so a folder of fifty files yields one finding. The finding names the folder path, type "folder".
		void AddFolderFindings
		(
			const AcronymRule& rule,
			const std::string& path,
			std::set<std::string>& reportedFolders,
			std::vector<AcronymFinding>& found
		)
		{
			std::size_t begin = 0;

			for (std::size_t end = path.find('/'); end != std::string::npos; end = path.find('/', begin))
			{
				const std::string folder = path.substr(0, end);
				const std::string name = path.substr(begin, end - begin);
				begin = end + 1;

				if (!reportedFolders.insert(folder).second)
				{
					continue;
				}

				std::string problem = AcronymProblem(name, rule.m_Preferred);

				if (!problem.empty())
				{
					found.push_back({ "folder", folder, 1, std::move(problem) });
				}
			}
		}

		// The findings of one acronym file as the rule counts them: its file name first, then the declarations.
		// Its folders come first of all (see AddFolderFindings), when the rule checks names.
		std::vector<AcronymFinding> AcronymFindingsOf
		(
			const AcronymRule& rule,
			const std::string& path,
			const FileFindings& scanned,
			std::set<std::string>& reportedFolders
		)
		{
			std::vector<AcronymFinding> found;

			if (rule.m_ChecksFilenames)
			{
				AddFolderFindings(rule, path, reportedFolders, found);
			}

			const std::string stem = FileStem(path);
			std::string problem = rule.m_ChecksFilenames ? AcronymProblem(stem, rule.m_Preferred) : std::string();

			if (!problem.empty())
			{
				found.push_back({ "file", stem, 1, std::move(problem) });
			}

			found.insert(found.end(), scanned.m_Acronyms.begin(), scanned.m_Acronyms.end());

			return found;
		}

		bool WriteBaseline(const std::filesystem::path& path, const std::string& text, std::string& error)
		{
			std::error_code ignored;
			std::filesystem::create_directories(path.parent_path(), ignored);

			if (toolscommon::WriteIfChanged(path.string(), text, false) < 0)
			{
				error = "cannot write the baseline " + path.string();

				return false;
			}

			return true;
		}

		// The longest definition of every function over the limit.
		std::map<PathKey, i64> FunctionsOverLimit(const std::vector<FunctionRow>& rows, i64 maxLines)
		{
			std::map<PathKey, i64> current;

			for (const FunctionRow& row : rows)
			{
				if (row.m_Lines > maxLines)
				{
					i64& longest = current[PathKey(*row.m_Path, std::string(row.m_Name))];
					longest = std::max(longest, row.m_Lines);
				}
			}

			return current;
		}

		// The rows of a function baseline (name -> lines, all over maxLines), the longest function first.
		std::string FunctionBaselineRows(const std::map<PathKey, i64>& rows, i64 maxLines)
		{
			std::vector<std::pair<i64, PathKey>> sorted;

			for (const auto& [key, lines] : rows)
			{
				if (lines > maxLines)
				{
					sorted.emplace_back(lines, key);
				}
			}

			std::sort
			(
				sorted.begin(),
				sorted.end(),
				[](const auto& a, const auto& b)
				{
					return a.first != b.first ? a.first > b.first : a.second < b.second;
				}
			);

			std::string text;

			for (const auto& [lines, key] : sorted)
			{
				text += key.first + "\t" + key.second + "\t" + std::to_string(lines) + "\n";
			}

			return text;
		}

		std::string DefaultFunctionBaselineHeader(i64 maxLines)
		{
			return std::string(FUNCTION_BASELINE_HEADER_FIRST) + std::to_string(maxLines) +
				std::string(FUNCTION_BASELINE_HEADER_REST);
		}

		// The baseline file text of `rows`: the header, then the longest function first.
		std::string FormatFunctionBaseline(const std::map<PathKey, i64>& rows, i64 maxLines)
		{
			return DefaultFunctionBaselineHeader(maxLines) + FunctionBaselineRows(rows, maxLines);
		}

		// The text a rewritten baseline file gets: an existing file keeps its own comment block and line ending (only its rows
		// change); a new one gets `defaultHeader`. `rows` uses LF.
		std::string ComposeBaseline(const BaselineLayout& layout, const std::string& defaultHeader, const std::string& rows)
		{
			std::string text = layout.m_IsPresent ? layout.m_Header : defaultHeader;
			std::string body = rows;

			if (layout.m_IsCrlf)
			{
				body.clear();

				for (const char c : rows)
				{
					body += c == '\n' ? "\r\n" : std::string(1, c);
				}
			}

			const bool isLineOpen = text.empty() ? false : text.back() != '\n';

			if (layout.m_IsPresent && isLineOpen)
			{
				text += layout.m_IsCrlf ? "\r\n" : "\n"; // a header cut off at the end of the file
			}

			return text + body;
		}

		std::string MissingBaselineMessage(const std::string& baseline)
		{
			return "baseline file " + baseline +
				" missing: restore it (git checkout), or pass --init-baseline to create a brand-new baseline holding every "
				"current violation";
		}

		// --update-baseline for function_length.
		//
		// Rows:
		//   - Every function over the limit at its current count, but only those the baseline already holds.
		//   - All of them when the file is being created.
		//   - Never above their old count, longest first.
		//   - Rows only shrink or go.
		//
		// The file:
		//   - `layout` is what the judge saw when it read the file. The disk is not asked again.
		//   - A file that was missing then is created only by --init-baseline.
		//   - The file keeps its comment block and line ending and is not rewritten when no row changed.
		//   - `baseline` becomes what was written.
		bool UpdateFunctionBaseline
		(
			const LintConfig& config,
			const RunOptions& options,
			const std::vector<FunctionRow>& rows,
			const BaselineLayout& layout,
			std::map<PathKey, i64>& baseline,
			std::string& error
		)
		{
			const std::string& baselineFile = config.m_FunctionLength.m_Baseline;

			if (!layout.m_IsPresent && !options.m_InitBaseline)
			{
				error = MissingBaselineMessage(baselineFile);

				return false;
			}

			const i64 maxLines = config.m_FunctionLength.m_MaxLines;
			std::map<PathKey, i64> kept;

			for (const auto& [key, lines] : FunctionsOverLimit(rows, maxLines))
			{
				const auto old = baseline.find(key);

				const bool isUnlisted = old == baseline.end();

				if (layout.m_IsPresent && isUnlisted)
				{
					// a function over the limit that the baseline never listed is not added
					continue;
				}

				kept[key] = old == baseline.end() ? lines : std::min(lines, old->second);
			}

			std::erase_if
			(
				kept,
				[maxLines](const auto& row) { return row.second <= maxLines; }
			);

			const bool isChanged = !layout.m_IsPresent || kept != baseline;
			const std::string text =
				ComposeBaseline(layout, DefaultFunctionBaselineHeader(maxLines), FunctionBaselineRows(kept, maxLines));

			baseline = std::move(kept);

			if (!isChanged)
			{
				return true;
			}

			return WriteBaseline(options.m_Root / baselineFile, text, error);
		}

		// --update-baseline for acronyms: the rows that still exist (all current ones when the file is being created, which only
		// --init-baseline may do). The file keeps its comment block and line ending and is not rewritten when no row went.
		bool UpdateAcronymBaseline
		(
			const LintConfig& config,
			const RunOptions& options,
			const RunInputs& inputs,
			const std::vector<FileFindings>& findings,
			const BaselineLayout& layout,
			std::set<AcronymKey>& baseline,
			std::string& error
		)
		{
			const std::string& baselineFile = config.m_Acronyms.m_Baseline;

			if (!layout.m_IsPresent && !options.m_InitBaseline)
			{
				error = MissingBaselineMessage(baselineFile);

				return false;
			}

			std::set<AcronymKey> current;

			std::set<std::string> reportedFolders;

			for (const u32 file : inputs.m_AcronymFiles)
			{
				const std::string& name = inputs.m_Files.m_Paths[file];

				for (const AcronymFinding& item : AcronymFindingsOf(config.m_Acronyms, name, findings[file], reportedFolders))
				{
					current.emplace(name, item.m_Entity, item.m_Name);
				}
			}

			std::set<AcronymKey> kept;

			for (const AcronymKey& key : current)
			{
				const bool isKept = layout.m_IsPresent ? baseline.count(key) != 0 : true;

				if (isKept)
				{
					kept.insert(key);
				}
			}

			std::string rows;

			for (const AcronymKey& key : kept)
			{
				rows += std::get<0>(key) + "\t" + std::get<1>(key) + "\t" + std::get<2>(key) + "\n";
			}

			const bool isChanged = !layout.m_IsPresent || kept != baseline;
			const std::string text = ComposeBaseline(layout, std::string(ACRONYM_BASELINE_HEADER), rows);

			baseline = std::move(kept);

			if (!isChanged)
			{
				return true;
			}

			return WriteBaseline(options.m_Root / baselineFile, text, error);
		}

		void ReportAcronyms
		(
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

			std::set<std::string> reportedFolders;

			for (const u32 file : inputs.m_AcronymFiles)
			{
				const std::string& path = inputs.m_Files.m_Paths[file];
				const std::vector<AcronymFinding> found = AcronymFindingsOf(rule, path, findings[file], reportedFolders);

				total += found.size();

				for (const AcronymFinding& item : found)
				{
					const AcronymKey key(path, item.m_Entity, item.m_Name);
					current.insert(key);

					if (baseline.count(key) == 0)
					{
						const std::string where = path + ":" + std::to_string(item.m_Line);
						out.m_Failures.push_back(where + ": " + item.m_Entity + " " + item.m_Name + ": " + item.m_Problem);
					}
				}
			}

			const std::string label = std::filesystem::path(rule.m_Baseline).filename().string();

			for (const AcronymKey& key : baseline)
			{
				const bool isFixed = current.count(key) == 0;
				const bool isNoted = IsNoted(inputs, std::get<0>(key));

				if (isFixed && isNoted)
				{
					out.m_Notes.push_back
					(
						std::get<0>(key) + ": " + std::get<1>(key) + " " + std::get<2>(key) + " is fixed: drop its row from " +
						label
					);
				}
			}

			Emit
			(
				report,
				out,
				"acronyms: " + std::to_string(total) + " title-case acronyms in PascalCase names (" +
					std::to_string(baseline.size()) + " baseline rows)"
			);
		}

		void ReportHeaderComment
		(
			const LintConfig& config,
			const RunInputs& inputs,
			const std::vector<FileFindings>& findings,
			RunReport& report
		)
		{
			RuleReport out;
			std::vector<std::string> found;

			for (const u32 file : inputs.m_HeaderCommentFiles)
			{
				if (findings[file].m_HasHeaderCommentViolation)
				{
					found.push_back(inputs.m_Files.m_Paths[file] + ":1: add a blank line after the header comment");
				}
			}

			const i64 maxUses = config.m_HeaderComment.m_MaxUses;

			if (found.size() > static_cast<std::size_t>(std::max<i64>(maxUses, 0)))
			{
				out.m_Failures = found;
			}
			else if (CanLowerAllowance(inputs, found.size(), maxUses))
			{
				out.m_Notes.push_back
				(
					"header_comment_spacing: " + std::to_string(found.size()) + " matches now: lower its max_uses from " +
					std::to_string(maxUses)
				);
			}

			const bool hasNoFailures = out.m_Failures.empty();

			if (inputs.m_PrintAllMatches && hasNoFailures)
			{
				out.m_Notes.insert(out.m_Notes.end(), found.begin(), found.end());
			}

			Emit
			(
				report,
				out,
				"header_comment_spacing: " + std::to_string(found.size()) + " matches (" + std::to_string(maxUses) + " allowed)"
			);
		}

		void ReportRegex
		(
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
					rule.m_Name + ": invalid pattern '" + rule.m_Pattern + "' in Tools/LintRules.toml: " + compiled.m_Error
				);

				Emit(report, out, rule.m_Name + ": not run");

				return;
			}

			std::vector<std::string> found;

			for (const u32 file : inputs.m_RegexFiles[position])
			{
				for (const u32 line : findings[file].m_RegexLines[position])
				{
					found.push_back(inputs.m_Files.m_Paths[file] + ":" + std::to_string(line) + ": " + rule.m_Message);
				}
			}

			const auto limit = static_cast<std::size_t>(std::max<i64>(rule.m_MaxUses, 0));

			if (found.size() > limit)
			{
				out.m_Failures = found;
			}
			else if (CanLowerAllowance(inputs, found.size(), rule.m_MaxUses))
			{
				out.m_Notes.push_back
				(
					rule.m_Name + ": " + std::to_string(found.size()) + " matches now: lower its max_uses from " +
					std::to_string(rule.m_MaxUses)
				);
			}

			const bool hasNoFailures = out.m_Failures.empty();

			if (inputs.m_PrintAllMatches && hasNoFailures)
			{
				out.m_Notes.insert(out.m_Notes.end(), found.begin(), found.end());
			}

			Emit
			(
				report,
				out,
				rule.m_Name + ": " + std::to_string(found.size()) + " matches (" + std::to_string(rule.m_MaxUses) + " allowed)"
			);
		}

		void ReportHot
		(
			const LintConfig& config,
			const RunInputs& inputs,
			const std::vector<FileFindings>& findings,
			RunReport& report
		)
		{
			std::map<PathKey, i64> caps;

			for (const UseCap& cap : config.m_HotContainers.m_Caps)
			{
				caps[PathKey(cap.m_Path, cap.m_Name)] = cap.m_Count;
			}

			RuleReport out;

			for (const u32 file : inputs.m_HotFiles)
			{
				const std::string& path = inputs.m_Files.m_Paths[file];
				std::map<std::string, i64> seen;

				for (const ContainerUse& use : findings[file].m_ContainerUses)
				{
					if (++seen[use.m_Name] > AllowanceOf(caps, PathKey(path, use.m_Name)))
					{
						out.m_Failures.push_back
						(
							path + ":" + std::to_string(use.m_Line) + ": std::" + use.m_Name +
							" is banned in hot modules (see Docs/CONTRIBUTING.md)"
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

		bool ReadAcronymBaseline
		(
			const std::filesystem::path& path,
			std::set<AcronymKey>& baseline,
			BaselineLayout& layout,
			std::string& error
		)
		{
			std::vector<std::vector<std::string>> rows;

			if (!ReadTSV(path, TSV_ACRONYM_COLUMNS, rows, layout, error))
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

		// The per-file rows --dump prints: F path name lines first depth offset local-types; A path kind name line problem;
		// H path line name (every use, before caps).
		void Dump
		(
			const LintConfig& config,
			const RunInputs& inputs,
			const std::vector<FileFindings>& findings,
			RunReport& report
		)
		{
			std::deque<std::string> ownedNames;

			for (const FunctionRow& row : BuildRows(inputs, findings, ownedNames))
			{
				report.m_Output += "F\t" + *row.m_Path + "\t" + std::string(row.m_Name) + "\t" + std::to_string(row.m_Lines) +
					"\t" + std::to_string(row.m_First) + "\t" + std::to_string(row.m_Nesting.m_Depth) + "\t" +
					std::to_string(row.m_Nesting.m_LineOffset) + "\t" + JoinTypes(*row.m_LocalTypes) + "\n";
			}

			std::set<std::string> reportedFolders;

			for (const u32 file : inputs.m_AcronymFiles)
			{
				const std::string& path = inputs.m_Files.m_Paths[file];

				// The folders and the file name come from the same function the rule reports with.
				for (const AcronymFinding& item : AcronymFindingsOf(config.m_Acronyms, path, findings[file], reportedFolders))
				{
					report.m_Output += "A\t" + path + "\t" + item.m_Entity + "\t" + item.m_Name + "\t" +
						std::to_string(item.m_Line) + "\t" + item.m_Problem + "\n";
				}
			}

			for (const u32 file : inputs.m_HotFiles)
			{
				for (const ContainerUse& use : findings[file].m_ContainerUses)
				{
					report.m_Output +=
						"H\t" + inputs.m_Files.m_Paths[file] + "\t" + std::to_string(use.m_Line) + "\t" + use.m_Name + "\n";
				}
			}

			for (const u32 file : inputs.m_AnonymousFiles)
			{
				if (findings[file].m_HasMovableAnonymous)
				{
					report.m_Output += "N\t" + inputs.m_Files.m_Paths[file] + "\n";
				}
			}
		}

		// The nested_anonymous_namespaces line: more files than max_allowed fails, fewer asks to lower it. A run over the whole
		// tree also writes the file list to ANONYMOUS_LOG.
		void ReportAnonymous
		(
			const LintConfig& config,
			const RunOptions& options,
			const RunInputs& inputs,
			const std::vector<FileFindings>& findings,
			RunReport& report
		)
		{
			// each file as the platform writes a path: the root and the relative path joined with the preferred separator
			const char separator = static_cast<char>(std::filesystem::path::preferred_separator);
			std::string rootText = std::filesystem::path(options.m_Root).make_preferred().string();

			const bool isSeparatorMissing = rootText.empty() ? false : rootText.back() != separator;

			if (isSeparatorMissing)
			{
				rootText += separator;
			}

			std::string listed;
			i64 count = 0;

			for (const u32 file : inputs.m_AnonymousFiles)
			{
				if (findings[file].m_HasMovableAnonymous)
				{
					const std::size_t start = listed.size() + rootText.size();
					listed += rootText + inputs.m_Files.m_Paths[file];
					std::replace(listed.begin() + static_cast<std::ptrdiff_t>(start), listed.end(), '/', separator);

					listed += '\n';
					++count;
				}
			}

			if (!options.m_HasFileFilter && !options.m_HasContents)
			{
				// the list is a convenience: the report line below stands without it; an unchanged list is not rewritten (and
				// its folder is looked for only when the first attempt fails)
				const std::filesystem::path log = options.m_Root / ANONYMOUS_LOG;

				if (toolscommon::WriteIfChanged(log.string(), listed, false) < 0)
				{
					std::error_code code;
					std::filesystem::create_directories(log.parent_path(), code);
					static_cast<void>(toolscommon::WriteIfChanged(log.string(), listed, false));
				}
			}

			const i64 maxAllowed = config.m_AnonymousNamespaces.m_MaxAllowed;
			std::string line =
				std::string(ANONYMOUS_NAMESPACE_LINE) + std::to_string(count) + " .cpp files have one inside a named namespace";

			if (count > maxAllowed)
			{
				line += ", " + std::to_string(maxAllowed) + " allowed: move the new one out (list in " +
					std::string(ANONYMOUS_LOG) + ")";
				report.m_FailedRules += 1;
			}
			else if (count < maxAllowed)
			{
				line += ": lower [nested_anonymous_namespaces] max_allowed in Tools/LintRules.toml from " +
					std::to_string(maxAllowed) + " to " + std::to_string(count);
			}
			else
			{
				line += ", as many as allowed";
			}

			report.m_Output += line + "\n";
		}

		// --update-baseline for the selected baselines, function_length first; false with `error` set when one fails.
		bool UpdateSelectedBaselines
		(
			const LintConfig& config,
			const RunOptions& options,
			const RunInputs& inputs,
			const std::vector<FileFindings>& findings,
			const std::vector<FunctionRow>& rows,
			const BaselineLayout& functionLayout,
			std::map<PathKey, i64>& functionBaseline,
			const BaselineLayout& acronymLayout,
			std::set<AcronymKey>& acronymBaseline,
			std::string& error
		)
		{
			const Selection& selection = inputs.m_Selection;

			if (selection.m_FunctionLength)
			{
				const bool isFunctionBaselineUpdated =
					UpdateFunctionBaseline(config, options, rows, functionLayout, functionBaseline, error);

				if (!isFunctionBaselineUpdated)
				{
					return false;
				}
			}

			if (selection.m_Acronyms)
			{
				const bool isAcronymBaselineUpdated =
					UpdateAcronymBaseline(config, options, inputs, findings, acronymLayout, acronymBaseline, error);

				if (!isAcronymBaselineUpdated)
				{
					return false;
				}
			}

			return true;
		}

		bool Judge
		(
			const LintConfig& config,
			const RunOptions& options,
			const RunInputs& inputs,
			const std::vector<FileFindings>& findings,
			RunReport& report,
			std::string& error
		)
		{
			const Selection& selection = inputs.m_Selection;
			std::map<PathKey, i64> functionBaseline;
			std::set<AcronymKey> acronymBaseline;
			BaselineLayout functionLayout;
			BaselineLayout acronymLayout;

			if (selection.m_FunctionLength)
			{
				const bool isFunctionBaselineRead = ReadFunctionBaseline
				(
					options.m_Root / config.m_FunctionLength.m_Baseline,
					functionBaseline,
					functionLayout,
					error
				);

				if (!isFunctionBaselineRead)
				{
					return false;
				}
			}

			if (selection.m_Acronyms)
			{
				const bool isAcronymBaselineRead =
					ReadAcronymBaseline(options.m_Root / config.m_Acronyms.m_Baseline, acronymBaseline, acronymLayout, error);

				if (!isAcronymBaselineRead)
				{
					return false;
				}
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

			std::deque<std::string> ownedNames;
			const std::vector<FunctionRow> rows = BuildRows(inputs, findings, ownedNames);

			if (options.m_PrintFunctionBaseline)
			{
				report.m_Output = FormatFunctionBaseline
				(
					FunctionsOverLimit(rows, config.m_FunctionLength.m_MaxLines),
					config.m_FunctionLength.m_MaxLines
				);

				return true;
			}

			if (options.m_UpdateBaseline)
			{
				const bool areBaselinesUpdated = UpdateSelectedBaselines
				(
					config,
					options,
					inputs,
					findings,
					rows,
					functionLayout,
					functionBaseline,
					acronymLayout,
					acronymBaseline,
					error
				);

				if (!areBaselinesUpdated)
				{
					return false;
				}
			}

			ReportFunctionRules(config, inputs, rows, functionBaseline, report);

			if (selection.m_Acronyms)
			{
				ReportAcronyms(config, inputs, findings, acronymBaseline, report);
			}

			if (selection.m_HeaderComment)
			{
				ReportHeaderComment(config, inputs, findings, report);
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

		// The root as UTF-8 with forward slashes and no trailing slash (a bare drive root keeps its one).
		std::string UTF8Root(const std::filesystem::path& root)
		{
			const std::u8string text = root.generic_u8string();
			std::string out(text.begin(), text.end());

			while (out.size() > 1)
			{
				const char lastCharacter = out.back();
				const char previousCharacter = out[out.size() - 2];

				if (lastCharacter != '/' || previousCharacter == ':')
				{
					break;
				}

				out.pop_back();
			}

			return out;
		}

		// A path as the cache hash names it: below the root the root-relative form (the cache survives a moved checkout),
		// elsewhere the absolute one.
		std::string HashName(const std::filesystem::path& absoluteRoot, const std::filesystem::path& file)
		{
			const std::filesystem::path relative = file.lexically_relative(absoluteRoot);
			const std::u8string text = (relative.empty() || *relative.begin() == ".." ? file : relative).generic_u8string();

			return std::string(text.begin(), text.end());
		}

		// A hash of every .codeformat the nested_anonymous_namespaces pass can read for the walked files: those in the walked folders and
		// in every folder above them (the nearest one wins, searched upwards), by name and bytes.
		u64 HashCodeFormatFiles(const std::filesystem::path& root, const TreeIndex& tree)
		{
			std::error_code ignored;
			const std::filesystem::path absoluteRoot = std::filesystem::absolute(root, ignored).lexically_normal();

			// by name, so the hash does not depend on the walk order
			std::map<std::string, std::filesystem::path> found;
			std::set<std::filesystem::path> searched;

			for (const WalkedFolder& walked : tree.Walks())
			{
				for (const WalkedFile& file : walked.m_Files)
				{
					const std::string_view name = std::string_view(file.m_Path).substr(file.m_Path.rfind('/') + 1);

					if (name == CODEFORMAT_FILE_NAME)
					{
						found.emplace(file.m_Path, absoluteRoot / file.m_Path);
					}
				}

				std::filesystem::path folder = (absoluteRoot / walked.m_Folder).lexically_normal();

				for (; !folder.empty() && searched.insert(folder).second; folder = folder.parent_path())
				{
					const std::filesystem::path candidate = folder / CODEFORMAT_FILE_NAME;

					if (toolscommon::IsFile(candidate))
					{
						found.emplace(HashName(absoluteRoot, candidate), candidate);
					}

					if (folder == folder.parent_path())
					{
						break;
					}
				}
			}

			constexpr std::string_view SEPARATOR("\0", 1);
			u64 hash = FNV_OFFSET_BASIS;
			std::string bytes;

			for (const auto& [name, path] : found)
			{
				static_cast<void>(toolscommon::ReadFileContents(path.string(), bytes));
				hash = HashBytes(name, hash);
				hash = HashBytes(SEPARATOR, hash);
				hash = HashBytes(bytes, hash);
				hash = HashBytes(SEPARATOR, hash);
			}

			return hash;
		}

		// The kind of findings the selection extracts from file `index`: what a cache record has to hold to stand for it.
		u8 ComputedMask(const RunInputs& inputs, u32 index)
		{
			const u8 needs = inputs.m_Files.m_Needs[index];
			u8 mask = needs;

			if ((needs & NEEDS_FUNCTIONS) != 0)
			{
				mask |= inputs.m_Selection.m_Nesting ? COMPUTED_NESTING : 0;
				mask |= inputs.m_Selection.m_LocalTypes ? COMPUTED_LOCAL_TYPES : 0;
			}

			return mask;
		}

		// A file with no need beyond its name is not analysed (and not cached).
		bool IsAnalysed(const RunInputs& inputs, u32 index)
		{
			const bool hasNeeds = inputs.m_Files.m_Needs[index] != 0;
			const bool hasRegexRules = !inputs.m_Files.m_RegexRules[index].empty();

			return hasNeeds || hasRegexRules;
		}

		// The incremental cache of one run: what it is valid for, its records, and whether this run may read / rewrite it.
		struct CacheSession
		{
			CacheIdentity m_Identity;
			LintCache m_Cache;
			bool m_IsRead = false;
			bool m_IsWritten = false;
			std::size_t m_Hits = 0;
			// per file: the record its findings were decoded from (empty: none)
			std::vector<std::string_view> m_Records;
		};

		// The cache stands for whole-selection runs over the files on disk: --only changes what a record has to hold, and --staged
		// reads other texts than the files'. A run limited to some files reads it but never rewrites it (it would drop the rest).
		void OpenCache(const LintConfig& config, const RunOptions& options, const RunInputs& inputs, CacheSession& session)
		{
			session.m_IsRead = !options.m_CachePath.empty() && options.m_Only.empty() && !options.m_HasContents;

			session.m_IsWritten = session.m_IsRead && !options.m_HasFileFilter;
			session.m_Records.resize(inputs.m_Files.m_Paths.size());

			if (!session.m_IsRead)
			{
				return;
			}

			CacheIdentity& identity = session.m_Identity;
			identity.m_Protocol = static_cast<u32>(PROTOCOL_VERSION);
			identity.m_ConfigHash = config.m_SourceHash;
			identity.m_CodeFormatHash = inputs.m_Selection.m_Anonymous
				? HashCodeFormatFiles(options.m_Root, inputs.m_Tree)
				: 0;

			const u64 engineStamp = EngineStamp();
			identity.m_EngineStamp = engineStamp == 0 ? 0 : HashBytes(options.m_ToolHash, engineStamp);
			session.m_Cache.Load(options.m_CachePath, identity);
		}

		// Decodes the findings of every analysed file the cache answers into `findings`; returns the files that need a read and a
		// parse (all of them without a cache).
		std::vector<u32> TakeCachedFindings(const RunInputs& inputs, CacheSession& session, std::vector<FileFindings>& findings)
		{
			std::vector<u32> missing;

			for (u32 i = 0; i < findings.size(); ++i)
			{
				if (!IsAnalysed(inputs, i))
				{
					continue;
				}

				const FindingsSelection selection{ ComputedMask(inputs, i), inputs.m_Files.m_RegexRules[i] };
				std::string_view record;

				const std::string& recordPath = inputs.m_Files.m_Paths[i];
				const FileStamp& recordStamp = inputs.m_Files.m_Stamps[i];
				const bool isCached = session.m_IsRead ? session.m_Cache.Find(recordPath, recordStamp, record) : false;

				if (isCached)
				{
					if (LintCache::Decode(record, selection, findings[i]))
					{
						session.m_Records[i] = record;
						++session.m_Hits;

						continue;
					}

					// a record that does not decode may have filled part of it
					findings[i] = FileFindings{};
				}

				missing.push_back(i);
			}

			return missing;
		}

		// Rewrites the cache when this run changed it (a file analysed anew, or a file gone): a run that changed nothing writes
		// nothing. True when the file was written. The cache only speeds the next run up: a tree it cannot be written into still lints.
		bool SaveCache
		(
			const RunOptions& options,
			const RunInputs& inputs,
			const std::vector<FileFindings>& findings,
			std::size_t missingCount,
			CacheSession& session
		)
		{
			const std::size_t cachedCount = session.m_Cache.Size();
			const bool isUnchanged = missingCount == 0 && session.m_Hits == cachedCount;

			if (!session.m_IsWritten || isUnchanged)
			{
				return false;
			}

			std::vector<std::string> encoded(findings.size());
			std::vector<std::string_view> records;
			records.reserve(findings.size());

			for (u32 i = 0; i < findings.size(); ++i)
			{
				if (!IsAnalysed(inputs, i))
				{
					continue;
				}

				if (session.m_Records[i].empty())
				{
					const FindingsSelection selection{ ComputedMask(inputs, i), inputs.m_Files.m_RegexRules[i] };

					EncodeRecord(encoded[i], inputs.m_Files.m_Paths[i], inputs.m_Files.m_Stamps[i], selection, findings[i]);

					session.m_Records[i] = encoded[i];
				}

				records.push_back(session.m_Records[i]);
			}

			return LintCache::Save(options.m_CachePath, session.m_Identity, records);
		}
	} // namespace

	bool ParseBaselineCount(std::string_view field, i64& count)
	{
		const char* const end = field.data() + field.size();
		const std::from_chars_result parsed = std::from_chars(field.data(), end, count);

		const bool isFieldEmpty = field.empty();
		const bool isParsedOk = parsed.ec == std::errc();

		return !isFieldEmpty && isParsedOk && parsed.ptr == end;
	}

	bool ScanPaths
	(
		const std::filesystem::path& root,
		const std::vector<std::string>& dirs,
		const std::vector<std::string>& suffixes,
		const std::vector<std::string>& exemptParts,
		std::vector<std::string>& paths,
		std::string& error
	)
	{
		TreeIndex tree;

		std::vector<ScannedFile> scanned;

		const bool isWalked = tree.Walk(root, dirs, error);

		if (!isWalked)
		{
			return false;
		}

		const bool isScanned = ScanIndexed(root, tree, dirs, suffixes, exemptParts, scanned, error);

		if (!isScanned)
		{
			return false;
		}

		for (ScannedFile& file : scanned)
		{
			paths.push_back(std::move(file.m_Path));
		}

		return true;
	}

	bool RunLint(const LintConfig& config, const RunOptions& options, RunReport& report, std::string& error)
	{
		const Clock::time_point discoveryStart = Clock::now();
		RunInputs inputs;

		const bool areRulesSelected = SelectRules(config, options.m_Only, inputs.m_Selection, error);

		if (!areRulesSelected)
		{
			return false;
		}

		const bool isBaselineRequestValid = CheckBaselineRequest(config, options, inputs.m_Selection, error);

		if (!isBaselineRequestValid)
		{
			return false;
		}

		const bool areInputsGathered = GatherInputs(config, options, inputs, error);

		if (!areInputsGathered)
		{
			return false;
		}

		inputs.m_RootUTF8 = UTF8Root(options.m_Root);
		const std::size_t fileCount = inputs.m_Files.m_Paths.size();
		const u64 discoveryNs = ElapsedNs(discoveryStart);

		// files the cache answers are decoded; the rest are read and analysed on all cores
		const Clock::time_point cacheStart = Clock::now();
		CacheSession session;
		OpenCache(config, options, inputs, session);
		std::vector<FileFindings> findings(fileCount);
		const std::vector<u32> missing = TakeCachedFindings(inputs, session, findings);
		const u64 cacheLoadNs = ElapsedNs(cacheStart);

		const Clock::time_point analysisStart = Clock::now();
		const u32 workers = toolscommon::ResolveWorkerCount(options.m_Workers, missing.size());
		const std::vector<u32> order = LargestFirst(inputs, missing);
		std::vector<std::string> fileBytes(workers);
		toolscommon::ParallelFor
		(
			order.size(),
			workers,
			[&](std::size_t position, u32 worker)
			{
				AnalyseFile(config, options, inputs, order[position], fileBytes[worker], findings[order[position]]);
			}
		);

		const u64 analysisNs = ElapsedNs(analysisStart);

		for (const FileFindings& found : findings)
		{
			if (!found.m_Error.empty())
			{
				error = found.m_Error;

				return false;
			}
		}

		const Clock::time_point writeStart = Clock::now();
		const bool isCacheSaved = SaveCache(options, inputs, findings, missing.size(), session);
		const u64 cacheWriteNs = ElapsedNs(writeStart);

		report = RunReport{};
		report.m_FileCount = fileCount;
		report.m_IsCacheRead = session.m_IsRead;
		report.m_IsCacheSaved = isCacheSaved;
		report.m_CacheHits = session.m_Hits;
		report.m_CacheMisses = missing.size();
		const Clock::time_point judgeStart = Clock::now();
		const bool isJudged = Judge(config, options, inputs, findings, report, error);
		PhaseTimings& timings = report.m_Timings;
		timings.m_DiscoveryMs = ToMs(discoveryNs);
		timings.m_CacheLoadMs = ToMs(cacheLoadNs);
		timings.m_AnalysisWallMs = ToMs(analysisNs);
		timings.m_CacheWriteMs = ToMs(cacheWriteNs);
		timings.m_JudgeMs = ToMs(ElapsedNs(judgeStart));
		timings.m_ReadCpuMs = ToMs(inputs.m_ReadNs);
		timings.m_RulesCpuMs = ToMs(inputs.m_RulesNs);
		timings.m_AnonymousCpuMs = ToMs(inputs.m_AnonymousNs);
		timings.m_AnonymousParsed = inputs.m_AnonymousCheck.m_Parsed;
		timings.m_AnonymousSkipped = inputs.m_AnonymousCheck.m_Skipped;
		timings.m_Workers = workers;

		return isJudged;
	}
} // namespace prismlint
