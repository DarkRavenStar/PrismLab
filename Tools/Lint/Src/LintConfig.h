// Tools/Lint/Src/LintConfig.h
// Tools/lint_rules.toml as typed tables, checked against the same schema Tools/Lint.py enforces (validate_rules): an unknown
// table or key, a missing required key, a value of the wrong kind, a duplicate or reserved [[regex_rules]] id, or a dirs /
// scan_dirs folder that does not exist is an error naming every problem, never a silent default.

#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

#include "TOMLLite.h"
#include "ToolTypes.h"

namespace prismlint
{
	// One [control_nesting] / [local_types] allowance: "path:name" = { max = n, reason = "..." }.
	struct Allowance
	{
		std::string m_Path;
		std::string m_Name;
		i64 m_Max = 0;
	};

	// One [hot_containers] max_uses row.
	struct UseCap
	{
		std::string m_Path;
		std::string m_Name;
		i64 m_Count = 0;
	};

	// What every rule table has: whether the file holds it and whether it is turned on.
	struct RuleSwitch
	{
		bool m_IsPresent = false;
		bool m_IsEnabled = true;

		bool IsActive() const
		{
			return m_IsPresent && m_IsEnabled;
		}
	};

	struct AcronymRule : RuleSwitch
	{
		std::vector<std::string> m_Preferred;
		std::vector<std::string> m_ScanDirs;
		std::vector<std::string> m_ExemptParts;
		std::string m_Baseline;
		bool m_ChecksFilenames = true;
		bool m_ChecksDeclarations = true;
	};

	struct FunctionLengthRule : RuleSwitch
	{
		i64 m_MaxLines = 0;
		std::vector<std::string> m_ScanDirs;
		std::vector<std::string> m_Suffixes;
		std::vector<std::string> m_ExemptParts;
		std::string m_Baseline;
	};

	struct ControlNestingRule : RuleSwitch
	{
		i64 m_MaxDepth = 0;
		std::vector<Allowance> m_Allowed;
	};

	struct LocalTypesRule : RuleSwitch
	{
		std::vector<Allowance> m_Allowed;
	};

	struct HotContainersRule : RuleSwitch
	{
		std::vector<std::string> m_Dirs;
		std::vector<std::string> m_Suffixes;
		std::vector<std::string> m_ExemptParts;
		std::vector<std::string> m_Banned;
		std::vector<UseCap> m_Caps;
	};

	// [nested_anonymous_namespaces]: the .cpp files of dirs whose anonymous namespace codeformat's pass pass_name would move out of a
	// named one; more than max_allowed fails.
	struct AnonymousNamespacesRule : RuleSwitch
	{
		std::vector<std::string> m_Dirs;
		std::vector<std::string> m_ExemptParts;
		std::string m_PassName;
		i64 m_MaxAllowed = 0;
	};

	struct HeaderCommentRule : RuleSwitch
	{
		std::vector<std::string> m_Dirs;
		std::vector<std::string> m_Suffixes;
		std::vector<std::string> m_ExemptParts;
		i64 m_MaxUses = 0;
	};

	struct RegexRule : RuleSwitch
	{
		std::string m_Name; // the rule's id
		std::string m_Pattern;
		std::string m_Scanner; // compound_condition or compound_return, instead of a pattern / first_line
		// The line a file must start with, `{path}` standing for its path from the repository root ("// {path}").
		// A `#!` line before it is skipped. A rule has a pattern or a first line.
		std::string m_FirstLine;
		std::string m_Message;
		std::vector<std::string> m_Dirs;
		std::vector<std::string> m_Suffixes;
		std::vector<std::string> m_ExemptParts;
		i64 m_MaxUses = 0;
		bool m_IsCodeOnly = true;
	};

	struct LintConfig
	{
		AcronymRule m_Acronyms;
		FunctionLengthRule m_FunctionLength;
		ControlNestingRule m_ControlNesting;
		LocalTypesRule m_LocalTypes;
		HotContainersRule m_HotContainers;
		AnonymousNamespacesRule m_AnonymousNamespaces;
		HeaderCommentRule m_HeaderComment;
		std::vector<RegexRule> m_RegexRules;
		// FNV-1a of the lint_rules.toml bytes LoadConfig read (0 for a config built from a document): part of the cache identity
		u64 m_SourceHash = 0;
	};

	// Rule names of the report, in report order (nested_anonymous_namespaces is last).
	inline constexpr std::string_view RULE_HOT_CONTAINERS = "hot_containers";
	inline constexpr std::string_view RULE_FUNCTION_LENGTH = "function_length";
	inline constexpr std::string_view RULE_LOCAL_TYPES = "local_types";
	inline constexpr std::string_view RULE_CONTROL_NESTING = "control_nesting";
	inline constexpr std::string_view RULE_ACRONYMS = "acronyms";
	inline constexpr std::string_view RULE_HEADER_COMMENT = "header_comment_spacing";
	inline constexpr std::string_view RULE_ANONYMOUS_NAMESPACES = "nested_anonymous_namespaces";

	// Every schema problem of a parsed document, as Tools/Lint.py validate_rules words them ("" when it is valid). `root`
	// (when not empty) also checks that every dirs / scan_dirs folder exists; `requiresEveryTable` asks for all tables.
	std::string ValidateRules(const TOMLValue& document, const std::filesystem::path& root, bool requiresEveryTable);

	// The typed tables of a document that ValidateRules accepted.
	LintConfig BuildConfig(const TOMLValue& document);

	// Reads, parses and validates a lint_rules.toml (every table required). False with `error` set on any problem.
	bool LoadConfig
	(
		const std::filesystem::path& file,
		const std::filesystem::path& root,
		LintConfig& config,
		std::string& error
	);

	// Maps an alias (functions, nesting, anonymous) to its rule name; other names pass through.
	std::string_view ResolveRuleAlias(std::string_view name);
} // namespace prismlint
