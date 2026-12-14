// Tools/Lint/Src/AnonymousNamespaces.cpp
// See AnonymousNamespaces.h. codeformat --check also records and restores the author's line breaks (KeepAuthorBreaks) and,
// with --clang-format, runs clang-format first; neither happens for Tools/lint.py's call, and restoring breaks cannot undo a
// moved block, so "the pass changed the text" is the whole judgement here.

#include "AnonymousNamespaces.h"

#include "ConfigFile.h"
#include "FileIO.h"

namespace prismlint
{
	namespace
	{
		constexpr std::string_view CONFIG_FILE_NAME = ".codeformat";
		constexpr std::string_view EXCLUDE_KEY = "Exclude";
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
			error = "anonymous_namespaces: codeformat has no pass '" + passName +
				"' (pass_name in Tools/lint_rules.toml)";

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

			for (start = std::filesystem::absolute(start, ignored).lexically_normal();
				 !start.empty();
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
		std::shared_ptr<const ConfigExcludes> LoadExcludes(const std::filesystem::path& config)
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

			for (const codeformat::ConfigEntry& entry : parsed.entries)
			{
				if (entry.key != EXCLUDE_KEY || !entry.childKey.empty())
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

		std::shared_ptr<const ConfigExcludes> ExcludesFor(
			const AnonymousNamespaceCheck& check,
			const std::filesystem::path& file
		)
		{
			const std::filesystem::path config = FindConfigFile(file.parent_path());
			const std::lock_guard<std::mutex> lock(check.m_Mutex);
			auto found = check.m_Configs.find(config);

			if (found == check.m_Configs.end())
			{
				found = check.m_Configs
							.emplace
							(
								config,
								config.empty() ? std::make_shared<const ConfigExcludes>()
											   : LoadExcludes(config)
							)
							.first;
			}

			return found->second;
		}
	} // namespace

	bool HasMovableAnonymousNamespace(
		const AnonymousNamespaceCheck& check,
		std::string_view relativePath,
		std::string_view bytes,
		bool& isMovable,
		std::string& error
	)
	{
		isMovable = false;

		const std::filesystem::path file =
			check.m_Root / std::filesystem::path(std::string(relativePath));

		const std::shared_ptr<const ConfigExcludes> excludes = ExcludesFor(check, file);

		if (!excludes->m_Error.empty())
		{
			error = excludes->m_Error;

			return false;
		}

		if (!excludes->m_Exclude.empty())
		{
			std::error_code ignored;
			const std::filesystem::path relative = std::filesystem::absolute(file, ignored)
													   .lexically_normal()
													   .lexically_relative(excludes->m_Folder);

			if (!relative.empty() && *relative.begin() != ".." &&
				codeformat::IsExcludedPath(relative.generic_string(), excludes->m_Exclude))
			{
				return true;
			}
		}

		codeformat::Workspace work;
		std::string formatted;

		isMovable = codeformat::Format(bytes, check.m_Options, work, formatted);

		return true;
	}
} // namespace prismlint
