// Source/Core/StringID.cpp
// The interning table behind core::StringID; see StringID.h.

#include "Core/StringID.h"

#include <algorithm>
#include <cstring>

#include "Core/Hash.h"
#include "Core/StdAllocator.h"

namespace
{
	// The key after `key` when it belongs to other text: a fixed mix, so FindStringID retraces InternStringID's steps.
	u64 NextProbeKey(u64 key)
	{
		return core::IntegerHash{}(key + 1);
	}

	// Copies `text` and a NUL into the arena; returns the copy.
	std::string_view CopyIntoArena(core::StringTable& table, std::string_view text)
	{
		const u64 needed = text.size() + 1;

		const bool hasChunk = !table.m_Chunks.empty();

		if (!hasChunk || table.m_ChunkUsed + needed > table.m_ChunkCapacity)
		{
			const u64 capacity = std::max<u64>(core::STRING_TABLE_CHUNK_BYTES, needed);
			// the chunk is not cleared: only bytes that were written are read
			char* chunk = static_cast<char*>(core::Allocate(table.m_Allocator, capacity, 1));

			if (chunk == nullptr)
			{
				core::ReportStdAllocatorOutOfMemory(capacity); // aborts, like the std containers over core::StdAllocator
			}

			table.m_Chunks.push_back
			(
				core::StringChunk(chunk, core::StringChunkDeleter{ .m_Allocator = table.m_Allocator, .m_Bytes = capacity })
			);

			table.m_ChunkUsed = 0;
			table.m_ChunkCapacity = capacity;
		}

		char* copy = table.m_Chunks.back().get() + table.m_ChunkUsed;
		std::memcpy(copy, text.data(), text.size());
		copy[text.size()] = '\0';
		table.m_ChunkUsed += needed;

		return { copy, text.size() };
	}
} // namespace

namespace core
{
	StringID InternStringID(StringTable& table, std::string_view text)
	{
		if (text.empty())
		{
			return {};
		}

		u64 key = HashBytes64(text.data(), text.size());

		for (;;)
		{
			const u32* found = table.m_IdsByKey.Find(key);

			if (found == nullptr)
			{
				// Make room in the map, then store the text, then publish its id: the insert no longer grows the map, so
				// if growing it or copying the text fails, no key is left mapped to a missing text (every key has one
				// text, so the map holds as many entries as m_Texts).
				table.m_IdsByKey.Reserve(table.m_Texts.size() + 1);
				table.m_Texts.push_back(CopyIntoArena(table, text));
				const u32 id = static_cast<u32>(table.m_Texts.size());
				table.m_IdsByKey.FindOrInsert(key) = id;

				return { id };
			}

			if (table.m_Texts[*found - 1] == text)
			{
				return { *found };
			}

			key = NextProbeKey(key);
		}
	}

	StringID FindStringID(const StringTable& table, std::string_view text)
	{
		if (text.empty())
		{
			return {};
		}

		u64 key = HashBytes64(text.data(), text.size());

		for (;;)
		{
			const u32* id = table.m_IdsByKey.Find(key);

			if (id == nullptr)
			{
				return {};
			}

			if (table.m_Texts[*id - 1] == text)
			{
				return { *id };
			}

			key = NextProbeKey(key);
		}
	}

	std::string_view GetStringIDText(const StringTable& table, StringID id)
	{
		const u64 textCount = table.m_Texts.size();

		if (id.m_Value == 0 || id.m_Value > textCount)
		{
			return std::string_view(""); // a C string too, like every interned text
		}

		return table.m_Texts[id.m_Value - 1];
	}

	void ClearStringTable(StringTable& table)
	{
		if (table.m_Chunks.size() > 1)
		{
			table.m_Chunks.erase(table.m_Chunks.begin() + 1, table.m_Chunks.end());
		}

		table.m_ChunkUsed = 0;
		table.m_ChunkCapacity = table.m_Chunks.empty() ? 0 : STRING_TABLE_CHUNK_BYTES;
		// The first chunk may be one long text's own, larger chunk: STRING_TABLE_CHUNK_BYTES is never more than it holds.
		table.m_Texts.clear();
		table.m_IdsByKey.Clear();
	}
} // namespace core
