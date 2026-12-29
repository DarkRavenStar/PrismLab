// Tools/Lint/Src/LintCache.h
// The incremental cache of PrismLabLint: <root>/Tools/Bin/.lint_cache.bin holds, per file, the findings the rules extracted from
// it (FileFindings), keyed by (path, mtime_ns, size). A warm run takes the (mtime, size) of every file from the directory listing,
// so a file whose stamp is unchanged is never opened, read or parsed: its record is decoded instead.
//
// File layout (little endian):
//   - One flat blob, so a load is one read and a lookup is one hash probe.
//
// Header:
//   - magic[8] "PRLCACHE", u32 format version, u32 protocol
//   - u64 FNV-1a of LintRules.toml, u64 FNV-1a of every .codeformat the run can find
//   - u64 engine stamp, u64 record count
//
// Record:
//   - u32 payload bytes, then the payload
//   - u32 path length, path, u64 mtime_ns, u64 size
//   - u8 computed mask, u8 has-movable-anonymous, u8 header-comment violation
//   - u16 regex count { u16 position, u32 line count, u32 lines... }
//   - then the sections below, one per bit set in `computed`
//
// Sections (a string is u32 length + bytes):
//   - FUNCTIONS { u32 count { name, u32 first, u32 last, u32 depth, u32 line offset, u32 type count, names } }
//   - HOT { u32 count { name, u32 line } }
//   - ACRONYMS { u32 count { kind, name, u32 line, problem } }
//
// Errors:
//   - Any header mismatch drops the whole cache.
//   - A record that does not decode counts as a miss.
//
// Writing:
//   - The file is written only when a run changed it, to a temporary file renamed over the old one.
//   - Its folder is never created: a tree without Tools/Bin has no cache.

#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "CppRules.h"
#include "ToolTypes.h"

namespace prismlint
{
	// FNV-1a, 64 bit.
	inline constexpr u64 FNV_OFFSET_BASIS = 14695981039346656037ull;
	inline constexpr u64 FNV_PRIME = 1099511628211ull;

	inline u64 HashBytes(std::string_view bytes, u64 hash = FNV_OFFSET_BASIS)
	{
		for (const char byte : bytes)
		{
			hash = (hash ^ static_cast<u8>(byte)) * FNV_PRIME;
		}

		return hash;
	}

	// One function body as the judges see it.
	struct FunctionFact
	{
		std::string m_Name; // qualified
		u32 m_FirstLine = 0;
		u32 m_LastLine = 0;
		Nesting m_Nesting;
		std::vector<std::string> m_LocalTypes;
	};

	// Everything one file contributes to a run, independent of every other file: what is cached.
	struct FileFindings
	{
		std::vector<FunctionFact> m_Functions;
		std::vector<ContainerUse> m_ContainerUses;
		std::vector<AcronymFinding> m_Acronyms;
		// per selected [[regex_rules]] position: the matching lines
		std::vector<std::vector<u32>> m_RegexLines;
		bool m_HasHeaderCommentViolation = false;
		bool m_HasMovableAnonymous = false; // nested_anonymous_namespaces counts the file
		std::string m_Error;
	};

	// The identity of a file's content on disk.
	struct FileStamp
	{
		u64 m_MtimeNs = 0;
		u64 m_Size = 0;
	};

	// Which findings a record holds: the `computed` bits, and the selected regex positions that scanned the file.
	inline constexpr u8 COMPUTED_FUNCTIONS = 1;
	inline constexpr u8 COMPUTED_HOT = 2;
	inline constexpr u8 COMPUTED_ACRONYMS = 4;
	inline constexpr u8 COMPUTED_ANONYMOUS = 8;
	inline constexpr u8 COMPUTED_NESTING = 16; // with FUNCTIONS: the nesting of each body
	// with FUNCTIONS: the local types of each body
	inline constexpr u8 COMPUTED_LOCAL_TYPES = 32;
	inline constexpr u8 COMPUTED_HEADER_COMMENT = 64;

	struct FindingsSelection
	{
		u8 m_Computed = 0;
		std::span<const u16> m_RegexPositions;
	};

	// What a cache is valid for: any difference drops every record.
	struct CacheIdentity
	{
		u32 m_Protocol = 0; // PROTOCOL_VERSION of the engine
		u64 m_ConfigHash = 0; // LintRules.toml bytes
		u64 m_CodeFormatHash = 0; // every .codeformat the run can find (paths and bytes)
		// the running binary: a rebuilt rule invalidates what the old one extracted
		u64 m_EngineStamp = 0;

		bool operator==(const CacheIdentity&) const = default;
	};

	// Size and last-write time of the running executable, hashed: 0 when it cannot be read (then no cache is ever valid twice).
	u64 EngineStamp();

	// Appends the payload of the record of one analysed file to `out` (Save adds the length in front of it).
	void EncodeRecord
	(
		std::string& out,
		std::string_view path,
		const FileStamp& stamp,
		const FindingsSelection& selection,
		const FileFindings& findings
	);

	class LintCache
	{
	public:
		// Reads `file`. A missing, foreign, outdated or damaged cache leaves it empty (every Find misses).
		void Load(const std::filesystem::path& file, const CacheIdentity& identity);

		// Number of records read from the file.
		std::size_t Size() const
		{
			return m_Records.size();
		}

		// The record of `path` when its stamp is `stamp` (a changed or new file has none).
		bool Find(std::string_view path, const FileStamp& stamp, std::string_view& record) const;

		// Decodes `record` into `out` when it holds exactly the findings of `selection`; false for any other or damaged record.
		static bool Decode(std::string_view record, const FindingsSelection& selection, FileFindings& out);

		// Writes the header and `records` (each from EncodeRecord, or a view Find returned) to `file` through a temporary file
		// renamed over it. False when it could not be written.
		static bool Save
		(
			const std::filesystem::path& file,
			const CacheIdentity& identity,
			const std::vector<std::string_view>& records
		);

	private:
		std::string m_Blob;
		// path -> payload of its record, views into m_Blob
		std::unordered_map<std::string_view, std::string_view> m_Records;
	};
} // namespace prismlint
