// Tools/Lint/Src/LintEngine.h
// Runs the selected rules of a LintConfig over a tree: gathers each rule's files (Python's sorted rglob order), reads and
// analyses every file once on all cores, then judges serially in report order and prints exactly the lines Tools/Lint.py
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
#include "ToolTypes.h"

namespace prismlint
{
	// Version of the command-line contract Tools/Lint.py relies on (its ENGINE_PROTOCOL must match, else the engine refuses to run);
	// also part of the identity of the incremental cache.
	inline constexpr int PROTOCOL_VERSION = 4;

	struct RunOptions
	{
		std::filesystem::path m_Root;
		// rule names or aliases to run (empty: every enabled rule)
		std::vector<std::string> m_Only;
		// repository-relative paths (forward slashes) the run is limited to; used when m_HasFileFilter
		std::vector<std::string> m_Files;
		bool m_HasFileFilter = false;
		// Print matches within allowances as well, without changing the judgement.
		bool m_PrintAllMatches = false;
		// texts read instead of the file on disk, by repository-relative path (--staged: the git index), used when m_HasContents
		std::map<std::string, std::string> m_Contents;
		bool m_HasContents = false;
		// print the per-file findings (function rows, acronym findings, container uses) instead of the report (--dump)
		bool m_IsDump = false;
		// rewrite the baselines of the selected rules from today's tree: rows only shrink or go; a missing baseline file is an error
		bool m_UpdateBaseline = false;
		// with m_UpdateBaseline: a missing baseline file is created holding every current violation
		bool m_InitBaseline = false;
		// print the baseline text for today's tree (every function over the limit at its count) instead of the report
		bool m_PrintFunctionBaseline = false;
		// 0: one per hardware thread
		u32 m_Workers = 0;
		// the incremental cache file (LintCache.h); empty: no cache is read or written (--no-cache). It stands for runs without
		// m_Only and m_HasContents, and is rewritten only by runs without m_HasFileFilter.
		std::filesystem::path m_CachePath;
		// TOOL_SOURCE_HASH of the running program, part of the cache's identity: two programs may share a size and a date. Optional.
		std::string m_ToolHash;
	};

	// Where a run spent its time (--benchmark). The wall fields are elapsed milliseconds of one phase; the Cpu fields add up the
	// time every worker spent in that step, so they can exceed the wall time of the analysis phase.
	struct PhaseTimings
	{
		double m_DiscoveryMs = 0; // listing the files of every rule's folders
		double m_CacheLoadMs = 0; // reading the cache and decoding the records of unchanged files
		double m_AnalysisWallMs = 0; // all workers: read + nested_anonymous_namespaces + text scans
		double m_CacheWriteMs = 0; // writing the cache (0 when the run changed nothing)
		double m_JudgeMs = 0; // baselines and the report
		double m_ReadCpuMs = 0; // reading the file bytes (once per file)
		double m_RulesCpuMs = 0; // blanking, SIMD scans, function/hot/acronym/regex rules
		double m_AnonymousCpuMs = 0; // nested_anonymous_namespaces (pre-filter and codeformat pass)
		std::size_t m_AnonymousParsed = 0; // files the pre-filter let through to codeformat
		std::size_t m_AnonymousSkipped = 0; // files it ruled out without parsing
		u32 m_Workers = 0;
	};

	struct RunReport
	{
		int m_FailedRules = 0;
		std::string m_Output; // the report lines, each ending in '\n'
		std::size_t m_FileCount = 0; // distinct files the run listed
		std::size_t m_CacheHits = 0; // analysed files answered by the cache (never opened)
		// analysed files that were read and parsed (all of them without a cache)
		std::size_t m_CacheMisses = 0;
		bool m_IsCacheRead = false; // the run consulted the cache
		bool m_IsCacheSaved = false; // the run rewrote the cache file
		PhaseTimings m_Timings;
	};

	// Runs the rules. False with `error` set for a usage or input problem (an unknown or disabled rule in m_Only, a baseline
	// row with the wrong number of fields, a file that cannot be read).
	bool RunLint(const LintConfig& config, const RunOptions& options, RunReport& report, std::string& error);

	// A baseline count field: optional '-' then decimal digits, the whole field, within int64. False for '999junk', '', '+1'
	// or an overflow (never throws).
	bool ParseBaselineCount(std::string_view field, i64& count);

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
