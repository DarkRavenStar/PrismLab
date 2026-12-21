// Tools/Lint/Src/AnonymousNamespaces.cpp
// See AnonymousNamespaces.h. codeformat --check also records and restores the author's line breaks (KeepAuthorBreaks) and,
// with --clang-format, runs clang-format first; neither happens for Tools/Lint.py's call, and restoring breaks cannot undo a
// moved block, so "the pass changed the text" is the whole judgement here.

#include "AnonymousNamespaces.h"

#include "ConfigFile.h"
#include "FileIO.h"
#include "SIMDScan.h"
#include "ToolTypes.h"

namespace prismlint
{
	namespace
	{
		constexpr std::string_view CONFIG_FILE_NAME = ".codeformat";
		constexpr std::string_view EXCLUDE_KEY = "Exclude";
		constexpr std::string_view NAMESPACE_WORD = "namespace";
		constexpr std::string_view INLINE_WORD = "inline";
		constexpr std::string_view WHITESPACE = " \t\r\n";

		bool IsNameStart(char c)
		{
			return c == '_' || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
		}
	} // namespace

	bool PrepareAnonymousNamespaceCheck(
		const std::filesystem::path& root,
		const std::string& passName,
		AnonymousNamespaceCheck& check,
		std::string& error
	)
	{
		check.m_Options = codeformat::FormatOptions{};
		check.m_Configs.clear();
		bool isFound = false;

		// --passes=<name>: every pass off, then the named one on (SelectPassFlags of codeformat's Main.cpp)
		for (std::size_t i = 0; i < codeformat::PassCount(); ++i)
		{
			const codeformat::PassInfo& pass = codeformat::PassAt(i);
			const bool isWanted = passName == pass.m_Name;
			check.m_Options.*(pass.m_EnabledFlag) = isWanted;
			isFound = isFound || isWanted;
		}

		if (!isFound)
		{
			error =
				"nested_anonymous_namespaces: codeformat has no pass '" + passName + "' (pass_name in Tools/lint_rules.toml)";

			return false;
		}

		check.m_Root = root;

		return true;
	}

	namespace
	{
		// The nearest .codeformat in `start` or a parent folder (codeformat's FindConfigFile); empty when there is none.
		std::filesystem::path FindConfigFile(std::filesystem::path start)
		{
			std::error_code ignored;

			for (start = std::filesystem::absolute(start, ignored).lexically_normal(); !start.empty();
				 start = start.parent_path())
			{
				const std::filesystem::path candidate = start / CONFIG_FILE_NAME;

				if (std::filesystem::exists(candidate, ignored))
				{
					return candidate;
				}

				if (start == start.parent_path())
				{
					break;
				}
			}

			return {};
		}

		// Reads the `Exclude:` of `config`; an unreadable file counts as none (codeformat skips a searched one), a file that does
		// not parse sets m_Error.
		std::shared_ptr<const ConfigExcludes> LoadExcludes(
			const std::filesystem::path& config,
			const std::filesystem::path& root
		)
		{
			auto loaded = std::make_shared<ConfigExcludes>();
			std::string text;
			codeformat::ParsedConfigFile parsed;
			std::string error;

			if (!toolscommon::ReadFileContents(config.string(), text))
			{
				return loaded;
			}

			if (!codeformat::ParseConfigFile(text, parsed, error))
			{
				loaded->m_Error = config.string() + ": " + error;

				return loaded;
			}

			loaded->m_Folder = config.parent_path();
			std::error_code ignored;
			const std::filesystem::path below = loaded->m_Folder.lexically_normal().lexically_relative
			(
				std::filesystem::absolute(root, ignored).lexically_normal()
			);

			const std::u8string below8 = below.generic_u8string();
			loaded->m_FolderFromRoot.assign(below8.begin(), below8.end());
			loaded->m_IsUnderRoot = !below.empty() && !loaded->m_FolderFromRoot.starts_with("..");

			if (loaded->m_FolderFromRoot == ".")
			{
				loaded->m_FolderFromRoot.clear();
			}

			for (const codeformat::ConfigEntry& entry : parsed.entries)
			{
				const bool hasChildKey = !entry.childKey.empty();

				if (entry.key != EXCLUDE_KEY || hasChildKey)
				{
					continue;
				}

				if (entry.value.kind == codeformat::ConfigValueKind::LIST)
				{
					loaded->m_Exclude = entry.value.list;
				}
				else if (entry.value.kind == codeformat::ConfigValueKind::STRING)
				{
					loaded->m_Exclude = { entry.value.text }; // one folder written without brackets
				}
			}

			return loaded;
		}

		std::shared_ptr<const ConfigExcludes> ExcludesFor(const AnonymousNamespaceCheck& check, std::string_view relativePath)
		{
			const std::size_t slash = relativePath.rfind('/');
			const std::string folder(slash == std::string_view::npos ? std::string_view() : relativePath.substr(0, slash));

			{
				const std::lock_guard<std::mutex> lock(check.m_Mutex);
				const auto cached = check.m_FolderConfigs.find(folder);

				if (cached != check.m_FolderConfigs.end())
				{
					return cached->second;
				}
			}

			// the stat calls of the search run outside the lock; two workers may both search a new folder, one result wins
			const std::filesystem::path config =
				FindConfigFile((check.m_Root / std::filesystem::path(std::string(relativePath))).parent_path());

			const std::lock_guard<std::mutex> lock(check.m_Mutex);
			auto found = check.m_Configs.find(config);

			if (found == check.m_Configs.end())
			{
				found = check.m_Configs
							.emplace
							(
								config,
								config.empty() ? std::make_shared<const ConfigExcludes>()
									: LoadExcludes(config, check.m_Root)
							)
							.first;
			}

			check.m_FolderConfigs.emplace(folder, found->second);

			return found->second;
		}
	} // namespace

	namespace
	{
		bool IsWordByte(char c)
		{
			const bool isNameStart = IsNameStart(c);
			const bool isDigit = c >= '0' && c <= '9';

			return isNameStart || isDigit;
		}

		std::size_t SkipWhitespace(std::string_view code, std::size_t at)
		{
			while (at < code.size())
			{
				const std::size_t whitespaceAt = WHITESPACE.find(code[at]);

				if (whitespaceAt == std::string_view::npos)
				{
					break;
				}

				++at;
			}

			return at;
		}

		// A `{` that opens a namespace body.
		struct NamespaceBrace
		{
			std::size_t m_Offset = 0;
			bool m_IsNamed = false;
		};

		enum class KeywordScan
		{
			NOT_A_BODY, // `using namespace A;`, `namespace A = B;`, or the word inside a longer identifier
			BODY,
			UNSURE,
		};

		// What the `namespace` keyword at `at` introduces: `{` (anonymous), `name::name {` (named), or no body.
		KeywordScan ScanKeyword(std::string_view code, std::size_t at, NamespaceBrace& brace)
		{
			const std::size_t after = at + NAMESPACE_WORD.size();

			if (at > 0)
			{
				const bool isWordBefore = IsWordByte(code[at - 1]);

				if (isWordBefore)
				{
					return KeywordScan::NOT_A_BODY;
				}
			}

			if (after < code.size())
			{
				const bool isWordAfter = IsWordByte(code[after]);

				if (isWordAfter)
				{
					return KeywordScan::NOT_A_BODY;
				}
			}

			std::size_t next = SkipWhitespace(code, after);
			brace.m_IsNamed = false;
			bool isAfterScope = false;

			while (next < code.size())
			{
				const bool isNameStart = IsNameStart(code[next]);

				if (!isNameStart)
				{
					break;
				}

				const std::size_t wordStart = next;

				while (next < code.size())
				{
					const bool isWordByte = IsWordByte(code[next]);

					if (!isWordByte)
					{
						break;
					}

					++next;
				}

				const bool isInlineWord = code.substr(wordStart, next - wordStart) == INLINE_WORD;
				const bool isInlineSpecifier = isAfterScope && isInlineWord;
				next = SkipWhitespace(code, next);

				// `namespace a::inline b {`: `inline` after a `::` is a specifier of the next name, not a name
				if (isInlineSpecifier)
				{
					isAfterScope = false;

					continue;
				}

				brace.m_IsNamed = true;

				if (code.substr(next, 2) != "::")
				{
					break;
				}

				next = SkipWhitespace(code, next + 2);
				isAfterScope = true;
			}

			const bool isTextEnd = next >= code.size();

			if (isTextEnd || code[next] == '[')
			{
				return KeywordScan::UNSURE; // an attribute, or the text ends: the pass has to look
			}

			brace.m_Offset = next;

			return code[next] == '{' ? KeywordScan::BODY : KeywordScan::NOT_A_BODY;
		}
	} // namespace

	bool MayHaveNestedAnonymousNamespace(std::string_view code, const std::vector<u32>& braces)
	{
		std::vector<NamespaceBrace> bodies;

		for (std::size_t at = simdscan::FindSequence(code, 0, NAMESPACE_WORD); at < code.size();
			 at = simdscan::FindSequence(code, at + NAMESPACE_WORD.size(), NAMESPACE_WORD))
		{
			NamespaceBrace brace;
			const KeywordScan scan = ScanKeyword(code, at, brace);

			if (scan == KeywordScan::UNSURE)
			{
				return true;
			}

			if (scan == KeywordScan::BODY)
			{
				bodies.push_back(brace);
			}
		}

		if (bodies.empty())
		{
			return false;
		}

		// the open braces, innermost last: true for the body of a named namespace
		std::vector<bool> open;
		std::size_t namedOpen = 0;
		std::size_t body = 0;

		for (const u32 offset : braces)
		{
			if (code[offset] == '}')
			{
				if (open.empty())
				{
					return true; // braces that do not balance (#if branches): the pass has to look
				}

				namedOpen -= open.back() ? 1 : 0;
				open.pop_back();

				continue;
			}

			const bool hasBody = body < bodies.size();
			const bool isBody = hasBody && bodies[body].m_Offset == offset;

			if (isBody && !bodies[body].m_IsNamed && namedOpen > 0)
			{
				return true; // an anonymous namespace inside a named one
			}

			const bool isNamed = isBody && bodies[body].m_IsNamed;
			body += isBody ? 1 : 0;
			namedOpen += isNamed ? 1 : 0;
			open.push_back(isNamed);
		}

		return !open.empty();
	}

	namespace
	{
		// Whether `.codeformat` of `excludes` leaves the file alone (a path segment named in its `Exclude:`). Plain string work when
		// the folder lies below the root; the path functions of std::filesystem otherwise.
		bool IsExcluded(const AnonymousNamespaceCheck& check, const ConfigExcludes& excludes, std::string_view relativePath)
		{
			if (excludes.m_IsUnderRoot)
			{
				std::string_view fromFolder = relativePath;

				if (!excludes.m_FolderFromRoot.empty())
				{
					const std::string prefix = excludes.m_FolderFromRoot + "/";

					if (!relativePath.starts_with(prefix))
					{
						return false;
					}

					fromFolder.remove_prefix(prefix.size());
				}

				return codeformat::IsExcludedPath(std::string(fromFolder), excludes.m_Exclude);
			}

			std::error_code ignored;
			const std::filesystem::path relative =
				std::filesystem::absolute(check.m_Root / std::filesystem::path(std::string(relativePath)), ignored)
					.lexically_normal()
					.lexically_relative(excludes.m_Folder);

			if (relative.empty())
			{
				return false;
			}

			const bool isOutsideRoot = *relative.begin() == "..";

			if (isOutsideRoot)
			{
				return false;
			}

			return codeformat::IsExcludedPath(relative.generic_string(), excludes.m_Exclude);
		}
	} // namespace

	bool HasMovableAnonymousNamespace(
		const AnonymousNamespaceCheck& check,
		std::string_view relativePath,
		std::string_view bytes,
		bool isPossible,
		bool& isMovable,
		std::string& error
	)
	{
		isMovable = false;

		const std::shared_ptr<const ConfigExcludes> excludes = ExcludesFor(check, relativePath);

		if (!excludes->m_Error.empty())
		{
			error = excludes->m_Error;

			return false;
		}

		const bool hasExcludeList = !excludes->m_Exclude.empty();
		const bool isExcluded = hasExcludeList ? IsExcluded(check, *excludes, relativePath) : false;

		if (isExcluded)
		{
			return true;
		}

		if (!isPossible)
		{
			++check.m_Skipped;

			return true; // nothing to move: the pass never runs on this file
		}

		++check.m_Parsed;
		codeformat::Workspace work;
		std::string formatted;
		isMovable = codeformat::Format(bytes, check.m_Options, work, formatted);

		return true;
	}
} // namespace prismlint
