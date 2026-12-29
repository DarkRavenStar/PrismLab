// Source/Core/StringID.h
// StringID: a 4-byte handle to text interned in a StringTable.
//
// Why:
//   - Equal text gets the same id, so comparing two names is one integer compare.
//   - Copying one copies four bytes.
//
// The table:
//   - It keeps each distinct text once, in an append-only arena of fixed-size chunks.
//   - So a view of interned text stays valid until the table is destroyed or cleared.
//   - It finds the text through a core::FlatMap<u64, u32> from the text's 64-bit hash to its id.
//   - Two texts with the same hash take the next free key.
//
// Threads:
//   - Not thread safe: one owner interns, the others read ids it handed out.
//
// Which one to use:
//   - Core/Study/StringPool.h is the teaching version (offsets into one growing buffer, its own probing table).
//   - This one is used.
//
// USAGE:
//   core::StringTable names;                  // memory from core::HeapAllocator()
//   core::StringTable scratchNames(scratch);   // memory from the allocator passed
//   const core::StringID base = core::InternStringID(names, "base_color");
//   if (core::FindStringID(names, "base_color") == base) { ... }   // find never adds
//   std::string_view text = core::GetStringIDText(names, base);    // valid while `names` lives

#pragma once

#include <memory>
#include <string_view>

#include "Core/Allocator.h"
#include "Core/BasicTypes.h"
#include "Core/FlatMap.h"
#include "Core/StdAllocator.h"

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

	// frees one chunk to the allocator that made it.
	struct StringChunkDeleter
	{
		Allocator m_Allocator{};
		u64 m_Bytes = 0;

		void operator()(char* chunk) const
		{
			Free(m_Allocator, chunk, m_Bytes, 1);
		}
	};

	using StringChunk = std::unique_ptr<char[], StringChunkDeleter>;

	struct StringTable
	{
		// every array and chunk of the table comes from `allocator`; a table made without one uses core::HeapAllocator().
		StringTable()
			: StringTable(HeapAllocator()) {}

		explicit StringTable(Allocator allocator)
			: m_Allocator(allocator)
			, m_Chunks(StdAllocator<StringChunk>(allocator))
			, m_Texts(StdAllocator<std::string_view>(allocator))
			, m_IdsByKey(allocator)
		{
		}

		Allocator m_Allocator;
		// The arena: chunks of at least STRING_TABLE_CHUNK_BYTES, filled front to back, never moved. Each text is followed by a
		// NUL so GetStringIDText(...).data() is a C string.
		StdVector<StringChunk> m_Chunks;
		u64 m_ChunkUsed = 0; // bytes taken in the last chunk
		u64 m_ChunkCapacity = 0; // bytes in the last chunk
		// by id - 1: the interned text
		StdVector<std::string_view> m_Texts;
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
