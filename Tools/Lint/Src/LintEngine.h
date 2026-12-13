// Tools/Lint/Src/LintEngine.h
// Runs the selected rules of a LintConfig over a tree: gathers each rule's files (Python's sorted rglob order), reads and
// analyses every file once on all cores, then judges serially in report order and prints exactly the lines Tools/lint.py
// prints for the same rules (failures, notes, then the rule's summary line).

#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <map>
#include <string>
#include <string_view>
#include <vector>

#include "LintConfig.h"

namespace prismlint
{
	struct RunOptions
	{
		std::filesystem::path m_Root;
		// rule names or aliases to run (empty: every enabled rule)
		std::vector<std::string> m_Only;
		// repository-relative paths (forward slashes) the run is limited to; used when m_HasFileFilter
		std::vector<std::string> m_Files;
		bool m_HasFileFilter = false;
		// texts read instead of the file on disk, by repository-relative path (--staged: the git index), used when m_HasContents
		std::map<std::string, std::string> m_Contents;
		bool m_HasContents = false;
		// print the per-file findings (function rows, acronym findings, container uses) instead of the report: the input of
		// Tools/Lint/Tests/parity.py, which compares them with Tools/lint.py row by row
		bool m_IsDump = false;
		// 0: one per hardware thread
		unsigned m_Workers = 0;
	};

	struct RunReport
	{
		int m_FailedRules = 0;
		std::string m_Output; // the report lines, each ending in '\n'
		std::size_t m_FileCount = 0; // distinct files the run read
	};

	// Runs the rules. False with `error` set for a usage or input problem (an unknown or disabled rule in m_Only, a baseline
	// row with the wrong number of fields, a file that cannot be read).
	bool RunLint
	(
		const LintConfig& config,
		const RunOptions& options,
		RunReport& report,
		std::string& error
	);

	// A baseline count field: optional '-' then decimal digits, the whole field, within int64. False for '999junk', '', '+1'
	// or an overflow (never throws).
	bool ParseBaselineCount(std::string_view field, std::int64_t& count);

	// The files under root/dirs with one of `suffixes` (all when empty) outside any folder or file named in `exemptParts`, as
	// repository-relative paths with forward slashes, each folder in the order of Python's sorted(Path.rglob("*")); a file under overlapping `dirs` is listed once, where it first
	// appears.
	bool ScanPaths
	(
		const std::filesystem::path& root,
		const std::vector<std::string>& dirs,
		const std::vector<std::string>& suffixes,
		const std::vector<std::string>& exemptParts,
		std::vector<std::string>& paths,
		std::string& error
	);
} // namespace prismlint
