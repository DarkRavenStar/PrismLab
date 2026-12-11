// Source/Core/StringID.h
// StringID: a 4-byte handle to text interned in a StringTable. Equal text gets the same id, so comparing two names is one
// integer compare and copying one copies four bytes. The table keeps each distinct text once, in an append-only arena of
// fixed-size chunks (so a view of interned text stays valid until the table is destroyed or cleared), and finds it through a
// core::FlatMap<u64, u32> from the text's 64-bit hash to its id; two texts with the same hash take the next free key.
// Not thread safe: one owner interns, the others read ids it handed out.
// Core/Study/StringPool.h is the teaching version (offsets into one growing buffer, its own probing table); this one is used.
// USAGE:
//   core::StringTable names;
//   const core::StringID base = core::InternStringID(names, "base_color");
//   if (core::FindStringID(names, "base_color") == base) { ... }   // find never adds
//   std::string_view text = core::GetStringIDText(names, base);    // valid while `names` lives

#pragma once

#include <memory>
#include <string_view>
#include <vector>

#include "Core/BasicTypes.h"
#include "Core/FlatMap.h"

namespace core
{
	// 0 is the null id: what the empty text interns to and what FindStringID returns for text it has not seen.
	struct StringID
	{
		u32 m_Value = 0;

		friend bool operator==(StringID a, StringID b) = default;
	};

	inline bool IsNullStringID(StringID id)
	{
		return id.m_Value == 0;
	}

	// arena chunk; longer texts get a chunk of their own
	inline constexpr u32 STRING_TABLE_CHUNK_BYTES = 64 * 1024;

	struct StringTable
	{
		// The arena: chunks of at least STRING_TABLE_CHUNK_BYTES, filled front to back, never moved. Each text is followed by a
		// NUL so GetStringIDText(...).data() is a C string.
		std::vector<std::unique_ptr<char[]>> m_Chunks;
		u64 m_ChunkUsed = 0; // bytes taken in the last chunk
		u64 m_ChunkCapacity = 0; // bytes in the last chunk
		// by id - 1: the interned text
		std::vector<std::string_view> m_Texts;
		// hash of the text (or a later probe key after a collision) -> id
		FlatMap<u64, u32> m_IdsByKey;
	};

	// The id of `text`, copying it into the table the first time. Empty text gives the null id.
	[[nodiscard]] StringID InternStringID(StringTable& table, std::string_view text);

	// The id of `text` when it was interned before, else the null id; never adds.
	[[nodiscard]] StringID FindStringID(const StringTable& table, std::string_view text);

	// The interned text (NUL-terminated), or "" for the null id and for ids the table did not hand out.
	std::string_view GetStringIDText(const StringTable& table, StringID id);

	// Distinct texts interned.
	inline u32 GetStringIDCount(const StringTable& table)
	{
		return static_cast<u32>(table.m_Texts.size());
	}

	// Drops every text and id; keeps the first chunk and the table memory for reuse. Earlier ids and views become invalid.
	void ClearStringTable(StringTable& table);
} // namespace core
