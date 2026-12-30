// Tools/Lint/Src/LintConfig.cpp
// The LintRules.toml schema as data (its tables, the key types and one KeySpec row per key) and the checks and conversion that
// read it.

#include "LintConfig.h"

#include <algorithm>
#include <cstddef>
#include <span>
#include <system_error>

#include "FastWalk.h"
#include "FileIO.h"
#include "LintCache.h"
#include "ToolTypes.h"

namespace prismlint
{
	namespace
	{
		enum class KeyType : u8
		{
			String,
			Integer,
			Boolean,
			Strings,
			AllowanceMap, // a table of { max, reason } tables keyed by "path:name"
			CapList, // an array of { path, name, count, reason } tables
		};

		struct KeySpec
		{
			std::string_view m_Name;
			KeyType m_Type;
			bool m_IsRequired;
		};

		struct TableSpec
		{
			std::string_view m_Name;
			std::span<const KeySpec> m_Keys;
			bool m_IsList; // [[name]]: an array of tables
		};

		// Per table: the required keys first, then the optional ones, each in schema order.
		constexpr KeySpec ACRONYM_KEYS[] =
		{
			{ "preferred", KeyType::Strings, true },
			{ "scan_dirs", KeyType::Strings, true },
			{ "baseline", KeyType::String, true },
			{ "enabled", KeyType::Boolean, false },
			{ "check_filenames", KeyType::Boolean, false },
			{ "check_declarations", KeyType::Boolean, false },
			{ "exempt_parts", KeyType::Strings, false },
		};
		constexpr KeySpec FUNCTION_LENGTH_KEYS[] =
		{
			{ "max_lines", KeyType::Integer, true },
			{ "scan_dirs", KeyType::Strings, true },
			{ "suffixes", KeyType::Strings, true },
			{ "baseline", KeyType::String, true },
			{ "enabled", KeyType::Boolean, false },
			{ "exempt_parts", KeyType::Strings, false },
		};
		constexpr KeySpec CONTROL_NESTING_KEYS[] =
		{
			{ "max_depth", KeyType::Integer, true },
			{ "enabled", KeyType::Boolean, false },
			{ "allowed", KeyType::AllowanceMap, false },
		};
		constexpr KeySpec LOCAL_TYPES_KEYS[] =
		{
			{ "enabled", KeyType::Boolean, false },
			{ "allowed", KeyType::AllowanceMap, false },
		};
		constexpr KeySpec HOT_CONTAINERS_KEYS[] =
		{
			{ "dirs", KeyType::Strings, true },
			{ "suffixes", KeyType::Strings, true },
			{ "banned", KeyType::Strings, true },
			{ "enabled", KeyType::Boolean, false },
			{ "exempt_parts", KeyType::Strings, false },
			{ "max_uses", KeyType::CapList, false },
		};
		constexpr KeySpec ANONYMOUS_KEYS[] =
		{
			{ "dirs", KeyType::Strings, true },
			{ "pass_name", KeyType::String, true },
			{ "max_allowed", KeyType::Integer, true },
			{ "enabled", KeyType::Boolean, false },
			{ "exempt_parts", KeyType::Strings, false },
		};
		constexpr KeySpec HEADER_COMMENT_KEYS[] =
		{
			{ "dirs", KeyType::Strings, true },
			{ "suffixes", KeyType::Strings, true },
			{ "enabled", KeyType::Boolean, false },
			{ "exempt_parts", KeyType::Strings, false },
			{ "max_uses", KeyType::Integer, false },
		};
		constexpr KeySpec FORMAT_KEYS[] =
		{
			{ "dirs", KeyType::Strings, true },
			{ "suffixes", KeyType::Strings, true },
			{ "skip_folders", KeyType::Strings, true },
		};
		constexpr KeySpec REGEX_KEYS[] =
		{
			{ "id", KeyType::String, true },
			{ "dirs", KeyType::Strings, true },
			{ "pattern", KeyType::String, false }, // exactly one matcher (CheckRegexNames)
			{ "scanner", KeyType::String, false },
			{ "first_line", KeyType::String, false },
			{ "message", KeyType::String, true },
			{ "enabled", KeyType::Boolean, false },
			{ "description", KeyType::String, false },
			{ "suffixes", KeyType::Strings, false },
			{ "exempt_parts", KeyType::Strings, false },
			{ "max_uses", KeyType::Integer, false },
			{ "code_only", KeyType::Boolean, false },
		};
		constexpr KeySpec ALLOWANCE_KEYS[] =
		{
			{ "max", KeyType::Integer, true },
			{ "reason", KeyType::String, false },
		};
		constexpr KeySpec CAP_KEYS[] =
		{
			{ "path", KeyType::String, true },
			{ "name", KeyType::String, true },
			{ "count", KeyType::Integer, true },
			{ "reason", KeyType::String, false },
		};

		constexpr std::string_view REGEX_TABLE = "regex_rules";
		constexpr TableSpec SCHEMA[] =
		{
			{ RULE_ACRONYMS, ACRONYM_KEYS, false },
			{ RULE_FUNCTION_LENGTH, FUNCTION_LENGTH_KEYS, false },
			{ RULE_CONTROL_NESTING, CONTROL_NESTING_KEYS, false },
			{ RULE_LOCAL_TYPES, LOCAL_TYPES_KEYS, false },
			{ RULE_HOT_CONTAINERS, HOT_CONTAINERS_KEYS, false },
			{ RULE_ANONYMOUS_NAMESPACES, ANONYMOUS_KEYS, false },
			{ RULE_HEADER_COMMENT, HEADER_COMMENT_KEYS, false },
			{ "format", FORMAT_KEYS, false },
			{ REGEX_TABLE, REGEX_KEYS, true },
		};

		// Keys whose folders must exist under the root.
		constexpr std::string_view FOLDER_KEYS[] = { "dirs", "scan_dirs" };

		// Names a [[regex_rules]] id may not take: the built-in rules and their aliases.
		constexpr std::string_view RESERVED_RULE_NAMES[] =
		{
			RULE_HOT_CONTAINERS,
			RULE_FUNCTION_LENGTH,
			RULE_LOCAL_TYPES,
			RULE_CONTROL_NESTING,
			RULE_ACRONYMS,
			RULE_ANONYMOUS_NAMESPACES,
			RULE_HEADER_COMMENT,
			"functions",
			"nesting",
			"anonymous",
			"nested",
			"anonymous_namespaces",
		};

		struct RuleAlias
		{
			std::string_view m_Alias;
			std::string_view m_Rule;
		};

		constexpr RuleAlias RULE_ALIASES[] =
		{
			{ "functions", RULE_FUNCTION_LENGTH },
			{ "nesting", RULE_CONTROL_NESTING },
			{ "anonymous", RULE_ANONYMOUS_NAMESPACES },
			{ "nested", RULE_ANONYMOUS_NAMESPACES },
			{ "anonymous_namespaces", RULE_ANONYMOUS_NAMESPACES },
		};

		const TableSpec* FindTableSpec(std::string_view name)
		{
			for (const TableSpec& spec : SCHEMA)
			{
				if (spec.m_Name == name)
				{
					return &spec;
				}
			}

			return nullptr;
		}

		std::string JoinNames(const std::vector<std::string>& names, std::string_view separator)
		{
			std::string out;

			for (const std::string& name : names)
			{
				out += (out.empty() ? "" : std::string(separator)) + name;
			}

			return out;
		}

		// The text of a parsed value, for "must be a ..., not <value>" messages.
		std::string Describe(const TOMLValue& value)
		{
			switch (value.m_Type)
			{
				case TOMLType::String: return "'" + value.m_String + "'";
				case TOMLType::Integer: return std::to_string(value.m_Integer);
				case TOMLType::Boolean: return value.m_Boolean ? "True" : "False";
				case TOMLType::Array: return "a list of " + std::to_string(value.m_Items.size()) + " items";
				case TOMLType::Table: return "a table";
			}

			return "a value";
		}

		bool IsStringList(const TOMLValue& value)
		{
			const bool isEveryItemString = std::all_of
			(
				value.m_Items.begin(),
				value.m_Items.end(),
				[](const TOMLValue& item) { return item.m_Type == TOMLType::String; }
			);

			return value.m_Type == TOMLType::Array && isEveryItemString;
		}

		bool KeyTypeMatches(const TOMLValue& value, KeyType keyType)
		{
			switch (keyType)
			{
				case KeyType::String: return value.m_Type == TOMLType::String;
				case KeyType::Integer: return value.m_Type == TOMLType::Integer;
				case KeyType::Boolean: return value.m_Type == TOMLType::Boolean;
				case KeyType::Strings: return IsStringList(value);
				default: return true;
			}
		}

		std::string_view KeyTypeLabel(KeyType keyType)
		{
			switch (keyType)
			{
				case KeyType::String: return "str";
				case KeyType::Integer: return "int";
				case KeyType::Boolean: return "bool";
				default: return "list of strings";
			}
		}

		void CheckTable
		(
			const std::string& where,
			const TOMLValue& table,
			std::span<const KeySpec> keys,
			std::vector<std::string>& errors
		);

		// A table of tables (allowed = { "a:F" = { max = 1 } }) or an array of tables (max_uses = [{ ... }]).
		void CheckNested(const std::string& where, const TOMLValue& value, KeyType keyType, std::vector<std::string>& errors)
		{
			const bool isMap = keyType == KeyType::AllowanceMap;
			const std::span<const KeySpec> keys =
				isMap
					? std::span<const KeySpec>(ALLOWANCE_KEYS)
					: std::span<const KeySpec>(CAP_KEYS);

			if (isMap && value.m_Type == TOMLType::Table)
			{
				for (std::size_t i = 0; i < value.m_Items.size(); ++i)
				{
					CheckTable(where + ".\"" + value.m_Keys[i] + "\"", value.m_Items[i], keys, errors);
				}

				return;
			}

			if (!isMap && value.m_Type == TOMLType::Array)
			{
				for (std::size_t i = 0; i < value.m_Items.size(); ++i)
				{
					CheckTable(where + "[" + std::to_string(i) + "]", value.m_Items[i], keys, errors);
				}

				return;
			}

			errors.push_back(where + " must be " + (isMap ? "a table of tables" : "an array of tables"));
		}

		const KeySpec* FindKey(std::span<const KeySpec> keys, std::string_view name)
		{
			for (const KeySpec& key : keys)
			{
				if (key.m_Name == name)
				{
					return &key;
				}
			}

			return nullptr;
		}

		void CheckUnknownKeys
		(
			const std::string& where,
			const TOMLValue& table,
			std::span<const KeySpec> keys,
			std::vector<std::string>& errors
		)
		{
			std::vector<std::string> unknown;
			std::vector<std::string> allowed;

			for (const std::string& key : table.m_Keys)
			{
				if (FindKey(keys, key) == nullptr)
				{
					unknown.push_back(key);
				}
			}

			if (unknown.empty())
			{
				return;
			}

			for (const KeySpec& key : keys)
			{
				allowed.emplace_back(key.m_Name);
			}

			std::sort(unknown.begin(), unknown.end());
			std::sort(allowed.begin(), allowed.end());
			errors.push_back
			(
				where + ": unknown key(s) " + JoinNames(unknown, ", ") + " (allowed: " + JoinNames(allowed, ", ") + ")"
			);
		}

		void CheckTable
		(
			const std::string& where,
			const TOMLValue& table,
			std::span<const KeySpec> keys,
			std::vector<std::string>& errors
		)
		{
			if (table.m_Type != TOMLType::Table)
			{
				errors.push_back(where + " must be a table");

				return;
			}

			CheckUnknownKeys(where, table, keys, errors);

			for (const KeySpec& key : keys)
			{
				const bool isRequiredMissing = key.m_IsRequired ? table.Find(key.m_Name) == nullptr : false;

				if (isRequiredMissing)
				{
					errors.push_back(where + ": missing required key " + std::string(key.m_Name));
				}
			}

			for (std::size_t i = 0; i < table.m_Items.size(); ++i)
			{
				const KeySpec* key = FindKey(keys, table.m_Keys[i]);
				const bool isNested =
					key != nullptr && (key->m_Type == KeyType::AllowanceMap || key->m_Type == KeyType::CapList);

				if (isNested)
				{
					CheckNested(where + "." + table.m_Keys[i], table.m_Items[i], key->m_Type, errors);

					continue;
				}

				const bool isTypeMismatch = key != nullptr ? !KeyTypeMatches(table.m_Items[i], key->m_Type) : false;

				if (isTypeMismatch)
				{
					errors.push_back
					(
						where + "." + table.m_Keys[i] + " must be a " + std::string(KeyTypeLabel(key->m_Type)) + ", not " +
						Describe(table.m_Items[i])
					);
				}
			}
		}

		bool IsReservedName(std::string_view name)
		{
			return std::find(std::begin(RESERVED_RULE_NAMES), std::end(RESERVED_RULE_NAMES), name) !=
				std::end(RESERVED_RULE_NAMES);
		}

		// The [[regex_rules]] tables that have a string id (the others already have a schema error).
		std::vector<const TOMLValue*> RegexTables(const TOMLValue& document)
		{
			std::vector<const TOMLValue*> tables;
			const TOMLValue* list = document.Find(REGEX_TABLE);

			if (list == nullptr || list->m_Type != TOMLType::Array)
			{
				return tables;
			}

			for (const TOMLValue& rule : list->m_Items)
			{
				const TOMLValue* name = rule.m_Type == TOMLType::Table ? rule.Find("id") : nullptr;

				if (name != nullptr && name->m_Type == TOMLType::String)
				{
					tables.push_back(&rule);
				}
			}

			return tables;
		}

		void CheckRegexNames(const TOMLValue& document, std::vector<std::string>& errors)
		{
			std::vector<std::string> seen;

			for (const TOMLValue* rule : RegexTables(document))
			{
				const std::string& name = rule->Find("id")->m_String;

				if (IsReservedName(name))
				{
					errors.push_back("regex_rules id '" + name + "' is the name of a built-in rule or alias: pick another");
				}
				else if (std::find(seen.begin(), seen.end(), name) != seen.end())
				{
					errors.push_back("regex_rules id '" + name + "' is used twice: ids must be unique");
				}

				seen.push_back(name);

				const TOMLValue* pattern = rule->Find("pattern");
				const TOMLValue* firstLine = rule->Find("first_line");
				const bool hasPattern = pattern != nullptr ? !pattern->m_String.empty() : false;
				const bool hasFirstLine = firstLine != nullptr ? !firstLine->m_String.empty() : false;
				const TOMLValue* scanner = rule->Find("scanner");
				const bool hasScanner = scanner != nullptr ? !scanner->m_String.empty() : false;
				const int matcherCount = int(hasPattern) + int(hasFirstLine) + int(hasScanner);

				if (matcherCount != 1)
				{
					errors.push_back
					(
						"regex_rules id '" + name + "' needs exactly one non-empty pattern or first_line or scanner"
					);
				}

				const bool isKnownScanner =
					hasScanner ? scanner->m_String == "compound_condition" || scanner->m_String == "compound_return" : true;

				if (!isKnownScanner)
				{
					errors.push_back("regex_rules id '" + name + "' has an unknown scanner");
				}
			}
		}

		void CheckFoldersOf
		(
			const std::string& where,
			const TOMLValue& table,
			const std::filesystem::path& root,
			std::vector<std::string>& errors
		)
		{
			for (std::string_view key : FOLDER_KEYS)
			{
				const TOMLValue* folders = table.Find(key);

				for (std::size_t i = 0; folders != nullptr && i < folders->m_Items.size(); ++i)
				{
					const std::string& folder = folders->m_Items[i].m_String;

					if (!toolscommon::IsDirectory(root / folder))
					{
						errors.push_back
						(
							where + " " + std::string(key) + ": folder '" + folder + "' does not exist under " + root.string()
						);
					}
				}
			}
		}

		void CheckFolders(const TOMLValue& document, const std::filesystem::path& root, std::vector<std::string>& errors)
		{
			for (std::size_t i = 0; i < document.m_Items.size(); ++i)
			{
				if (document.m_Keys[i] != REGEX_TABLE)
				{
					CheckFoldersOf("[" + document.m_Keys[i] + "]", document.m_Items[i], root, errors);
				}
			}

			for (const TOMLValue* rule : RegexTables(document))
			{
				CheckFoldersOf("regex_rules '" + rule->Find("id")->m_String + "'", *rule, root, errors);
			}
		}

		// [[regex_rules]]: every entry is a rule table.
		void CheckListOfTables(const TableSpec* spec, const TOMLValue& value, std::vector<std::string>& errors)
		{
			const std::string where(spec->m_Name);

			if (value.m_Type != TOMLType::Array)
			{
				errors.push_back(where + " must be an array of tables");

				return;
			}

			for (std::size_t i = 0; i < value.m_Items.size(); ++i)
			{
				CheckTable(where + "[" + std::to_string(i) + "]", value.m_Items[i], spec->m_Keys, errors);
			}
		}

		void CheckTables(const TOMLValue& document, bool requiresEveryTable, std::vector<std::string>& errors)
		{
			std::vector<std::string> known;

			for (const TableSpec& spec : SCHEMA)
			{
				known.emplace_back(spec.m_Name);
			}

			for (const std::string& name : document.m_Keys)
			{
				if (FindTableSpec(name) == nullptr)
				{
					errors.push_back("unknown table [" + name + "] (known: " + JoinNames(known, ", ") + ")");
				}
			}

			for (const TableSpec& spec : SCHEMA)
			{
				const bool isTableRequired = requiresEveryTable && !spec.m_IsList;
				const bool isTableMissing = isTableRequired ? document.Find(spec.m_Name) == nullptr : false;

				if (isTableMissing)
				{
					errors.push_back("missing table [" + std::string(spec.m_Name) + "]");
				}
			}

			for (std::size_t i = 0; i < document.m_Items.size(); ++i)
			{
				const TableSpec* spec = FindTableSpec(document.m_Keys[i]);
				const TOMLValue& value = document.m_Items[i];

				if (spec != nullptr && spec->m_IsList)
				{
					CheckListOfTables(spec, value, errors);
				}
				else if (spec != nullptr)
				{
					CheckTable("[" + document.m_Keys[i] + "]", value, spec->m_Keys, errors);
				}
			}
		}

		std::vector<std::string> ReadStrings(const TOMLValue& table, std::string_view key)
		{
			std::vector<std::string> out;
			const TOMLValue* list = table.Find(key);

			for (std::size_t i = 0; list != nullptr && i < list->m_Items.size(); ++i)
			{
				out.push_back(list->m_Items[i].m_String);
			}

			return out;
		}

		std::string ReadString(const TOMLValue& table, std::string_view key)
		{
			const TOMLValue* value = table.Find(key);

			return value != nullptr ? value->m_String : std::string();
		}

		i64 ReadInteger(const TOMLValue& table, std::string_view key, i64 fallback)
		{
			const TOMLValue* value = table.Find(key);

			return value != nullptr ? value->m_Integer : fallback;
		}

		bool ReadBoolean(const TOMLValue& table, std::string_view key, bool fallback)
		{
			const TOMLValue* value = table.Find(key);

			return value != nullptr ? value->m_Boolean : fallback;
		}

		// Sets the switch of a rule table and returns the table (nullptr when the document has none).
		const TOMLValue* ReadSwitch(const TOMLValue& document, std::string_view name, RuleSwitch& rule)
		{
			const TOMLValue* table = document.Find(name);
			rule.m_IsPresent = table != nullptr;
			rule.m_IsEnabled = table == nullptr || ReadBoolean(*table, "enabled", true);

			return table;
		}

		// "path:name" = { max = n } rows; the key splits at its first ':' (a path has none, a name may hold ::).
		std::vector<Allowance> ReadAllowances(const TOMLValue& table)
		{
			std::vector<Allowance> out;
			const TOMLValue* allowed = table.Find("allowed");

			for (std::size_t i = 0; allowed != nullptr && i < allowed->m_Items.size(); ++i)
			{
				const std::string& key = allowed->m_Keys[i];
				const std::size_t colon = key.find(':');
				Allowance row;
				row.m_Path = key.substr(0, colon);
				row.m_Name = colon == std::string::npos ? std::string() : key.substr(colon + 1);
				row.m_Max = ReadInteger(allowed->m_Items[i], "max", 0);
				out.push_back(std::move(row));
			}

			return out;
		}

		void ReadAcronyms(const TOMLValue& document, AcronymRule& rule)
		{
			const TOMLValue* table = ReadSwitch(document, RULE_ACRONYMS, rule);

			if (table == nullptr)
			{
				return;
			}

			rule.m_Preferred = ReadStrings(*table, "preferred");
			rule.m_ScanDirs = ReadStrings(*table, "scan_dirs");
			rule.m_ExemptParts = ReadStrings(*table, "exempt_parts");
			rule.m_Baseline = ReadString(*table, "baseline");
			rule.m_ChecksFilenames = ReadBoolean(*table, "check_filenames", true);
			rule.m_ChecksDeclarations = ReadBoolean(*table, "check_declarations", true);
		}

		void ReadFunctionLength(const TOMLValue& document, FunctionLengthRule& rule)
		{
			const TOMLValue* table = ReadSwitch(document, RULE_FUNCTION_LENGTH, rule);

			if (table == nullptr)
			{
				return;
			}

			rule.m_MaxLines = ReadInteger(*table, "max_lines", 0);
			rule.m_ScanDirs = ReadStrings(*table, "scan_dirs");
			rule.m_Suffixes = ReadStrings(*table, "suffixes");
			rule.m_ExemptParts = ReadStrings(*table, "exempt_parts");
			rule.m_Baseline = ReadString(*table, "baseline");
		}

		void ReadHotContainers(const TOMLValue& document, HotContainersRule& rule)
		{
			const TOMLValue* table = ReadSwitch(document, RULE_HOT_CONTAINERS, rule);

			if (table == nullptr)
			{
				return;
			}

			rule.m_Dirs = ReadStrings(*table, "dirs");
			rule.m_Suffixes = ReadStrings(*table, "suffixes");
			rule.m_ExemptParts = ReadStrings(*table, "exempt_parts");
			rule.m_Banned = ReadStrings(*table, "banned");
			const TOMLValue* caps = table->Find("max_uses");

			for (std::size_t i = 0; caps != nullptr && i < caps->m_Items.size(); ++i)
			{
				const TOMLValue& row = caps->m_Items[i];
				rule.m_Caps.push_back
				(
					{
						ReadString(row, "path"),
						ReadString(row, "name"),
						ReadInteger(row, "count", 0),
					}
				);
			}
		}

		RegexRule ReadRegexRule(const TOMLValue& table)
		{
			RegexRule rule;
			rule.m_IsPresent = true;
			rule.m_IsEnabled = ReadBoolean(table, "enabled", true);
			rule.m_Name = ReadString(table, "id");
			rule.m_Pattern = ReadString(table, "pattern");
			rule.m_Scanner = ReadString(table, "scanner");
			rule.m_FirstLine = ReadString(table, "first_line");
			rule.m_Message = ReadString(table, "message");
			rule.m_Dirs = ReadStrings(table, "dirs");
			rule.m_Suffixes = ReadStrings(table, "suffixes");
			rule.m_ExemptParts = ReadStrings(table, "exempt_parts");
			rule.m_MaxUses = ReadInteger(table, "max_uses", 0);
			rule.m_IsCodeOnly = ReadBoolean(table, "code_only", true);

			return rule;
		}
	} // namespace

	std::string ValidateRules(const TOMLValue& document, const std::filesystem::path& root, bool requiresEveryTable)
	{
		std::vector<std::string> errors;
		CheckTables(document, requiresEveryTable, errors);
		CheckRegexNames(document, errors);

		const bool hasRoot = !root.empty();
		const bool isErrorsEmpty = errors.empty();

		if (hasRoot && isErrorsEmpty)
		{
			CheckFolders(document, root, errors);
		}

		return errors.empty() ? std::string() : "LintRules.toml: " + JoinNames(errors, "; ");
	}

	LintConfig BuildConfig(const TOMLValue& document)
	{
		LintConfig config;
		ReadAcronyms(document, config.m_Acronyms);
		ReadFunctionLength(document, config.m_FunctionLength);
		ReadHotContainers(document, config.m_HotContainers);

		if (const TOMLValue* table = ReadSwitch(document, RULE_HEADER_COMMENT, config.m_HeaderComment))
		{
			config.m_HeaderComment.m_Dirs = ReadStrings(*table, "dirs");
			config.m_HeaderComment.m_Suffixes = ReadStrings(*table, "suffixes");
			config.m_HeaderComment.m_ExemptParts = ReadStrings(*table, "exempt_parts");
			config.m_HeaderComment.m_MaxUses = ReadInteger(*table, "max_uses", 0);
		}

		if (const TOMLValue* table = ReadSwitch(document, RULE_ANONYMOUS_NAMESPACES, config.m_AnonymousNamespaces))
		{
			config.m_AnonymousNamespaces.m_Dirs = ReadStrings(*table, "dirs");
			config.m_AnonymousNamespaces.m_ExemptParts = ReadStrings(*table, "exempt_parts");
			config.m_AnonymousNamespaces.m_PassName = ReadString(*table, "pass_name");
			config.m_AnonymousNamespaces.m_MaxAllowed = ReadInteger(*table, "max_allowed", 0);
		}

		if (const TOMLValue* table = ReadSwitch(document, RULE_CONTROL_NESTING, config.m_ControlNesting))
		{
			config.m_ControlNesting.m_MaxDepth = ReadInteger(*table, "max_depth", 0);
			config.m_ControlNesting.m_Allowed = ReadAllowances(*table);
		}

		if (const TOMLValue* table = ReadSwitch(document, RULE_LOCAL_TYPES, config.m_LocalTypes))
		{
			config.m_LocalTypes.m_Allowed = ReadAllowances(*table);
		}

		for (const TOMLValue* rule : RegexTables(document))
		{
			config.m_RegexRules.push_back(ReadRegexRule(*rule));
		}

		return config;
	}

	bool LoadConfig
	(
		const std::filesystem::path& file,
		const std::filesystem::path& root,
		LintConfig& config,
		std::string& error
	)
	{
		std::string text;

		if (!toolscommon::ReadFileContents(file.string(), text))
		{
			error = "cannot read " + file.string();

			return false;
		}

		TOMLValue document;

		if (!ParseTOML(text, document, error))
		{
			error = "LintRules.toml: " + error;

			return false;
		}

		error = ValidateRules(document, root, true);

		if (!error.empty())
		{
			return false;
		}

		config = BuildConfig(document);
		config.m_SourceHash = HashBytes(text);

		return true;
	}

	std::string_view ResolveRuleAlias(std::string_view name)
	{
		for (const RuleAlias& alias : RULE_ALIASES)
		{
			if (alias.m_Alias == name)
			{
				return alias.m_Rule;
			}
		}

		return name;
	}
} // namespace prismlint
