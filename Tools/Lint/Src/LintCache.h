// Tools/Lint/Src/LintCache.h
// The incremental cache of prismlab_lint: <root>/Tools/bin/.lint_cache.bin holds, per file, the findings the rules extracted from
// it (FileFindings), keyed by (path, mtime_ns, size). A warm run takes the (mtime, size) of every file from the directory listing,
// so a file whose stamp is unchanged is never opened, read or parsed: its record is decoded instead.
//
// File layout (little endian), one flat blob so a load is one read and a lookup is one hash probe:
//   header  : magic[8] "PRLCACHE", u32 format version, u32 protocol, u64 FNV-1a of lint_rules.toml, u64 FNV-1a of every
//             .codeformat the run can find, u64 engine stamp, u64 record count
//   record  : u32 payload bytes, then the payload: u32 path length, path, u64 mtime_ns, u64 size, u8 computed mask, u8 has-movable-
//             anonymous, u8 header-comment violation, u16 regex count { u16 position, u32 line count, u32 lines... }, then per `computed` bit the sections
//             FUNCTIONS { u32 count { name, u32 first, u32 last, u32 depth, u32 line offset, u32 type count, names } },
//             HOT { u32 count { name, u32 line } }, ACRONYMS { u32 count { kind, name, u32 line, problem } }
//             (a string is u32 length + bytes).
// Any header mismatch drops the whole cache; a record that does not decode counts as a miss. The file is written only when a run
// changed it, to a temporary file renamed over the old one; its folder is never created (a tree without Tools/bin has no cache).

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

namespace prismlint
{
	// FNV-1a, 64 bit.
	inline constexpr std::uint64_t FNV_OFFSET_BASIS = 14695981039346656037ull;
	inline constexpr std::uint64_t FNV_PRIME = 1099511628211ull;

	inline std::uint64_t HashBytes(std::string_view bytes, std::uint64_t hash = FNV_OFFSET_BASIS)
	{
		for (const char byte : bytes)
		{
			hash = (hash ^ static_cast<unsigned char>(byte)) * FNV_PRIME;
		}

		return hash;
	}

	// One function body as the judges see it.
	struct FunctionFact
	{
		std::string m_Name; // qualified
		std::uint32_t m_FirstLine = 0;
		std::uint32_t m_LastLine = 0;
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
		std::vector<std::vector<std::uint32_t>> m_RegexLines;
		bool m_HasHeaderCommentViolation = false;
		bool m_HasMovableAnonymous = false; // nested_anonymous_namespaces counts the file
		std::string m_Error;
	};

	// The identity of a file's content on disk.
	struct FileStamp
	{
		std::uint64_t m_MtimeNs = 0;
		std::uint64_t m_Size = 0;
	};

	// Which findings a record holds: the `computed` bits, and the selected regex positions that scanned the file.
	inline constexpr std::uint8_t COMPUTED_FUNCTIONS = 1;
	inline constexpr std::uint8_t COMPUTED_HOT = 2;
	inline constexpr std::uint8_t COMPUTED_ACRONYMS = 4;
	inline constexpr std::uint8_t COMPUTED_ANONYMOUS = 8;
	inline constexpr std::uint8_t COMPUTED_NESTING = 16; // with FUNCTIONS: the nesting of each body
	// with FUNCTIONS: the local types of each body
	inline constexpr std::uint8_t COMPUTED_LOCAL_TYPES = 32;
	inline constexpr std::uint8_t COMPUTED_HEADER_COMMENT = 64;

	struct FindingsKind
	{
		std::uint8_t m_Computed = 0;
		std::span<const std::uint16_t> m_RegexPositions;
	};

	// What a cache is valid for: any difference drops every record.
	struct CacheIdentity
	{
		std::uint32_t m_Protocol = 0; // PROTOCOL_VERSION of the engine
		std::uint64_t m_ConfigHash = 0; // lint_rules.toml bytes
		std::uint64_t m_CodeFormatHash = 0; // every .codeformat the run can find (paths and bytes)
		// the running binary: a rebuilt rule invalidates what the old one extracted
		std::uint64_t m_EngineStamp = 0;

		bool operator==(const CacheIdentity&) const = default;
	};

	// Size and last-write time of the running executable, hashed: 0 when it cannot be read (then no cache is ever valid twice).
	std::uint64_t EngineStamp();

	// Appends the payload of the record of one analysed file to `out` (Save adds the length in front of it).
	void EncodeRecord
	(
		std::string& out,
		std::string_view path,
		const FileStamp& stamp,
		const FindingsKind& kind,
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

		// Decodes `record` into `out` when it holds exactly the findings of `kind`; false for any other or damaged record.
		static bool Decode(std::string_view record, const FindingsKind& kind, FileFindings& out);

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
