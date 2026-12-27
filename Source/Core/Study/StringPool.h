// Source/Core/Study/StringPool.h
// A simpler string interner kept for comparison; the application uses Core/StringID.h (a chunked StringTable whose
// string_view pointers never dangle on growth).
// StringPool: interns strings so equal text gets one StringPoolID; ids are stable, text is NUL-terminated.

#pragma once

#include <string_view>

#include "Core/Allocator.h"
#include "Core/BasicTypes.h"

namespace core
{
	// 0 means "no string" (and is also what the empty string interns to).
	struct StringPoolID
	{
		u32 m_Value = 0;

		friend bool operator==(StringPoolID a, StringPoolID b) = default;
	};

	struct StringPool
	{
		// byte 0 is a NUL so offset 0 is the empty string; then [u32 length][text][NUL] per string
		char* m_Characters = nullptr;
		u32 m_UsedCharacterCount = 0;
		u32 m_CharacterCapacity = 0;
		u32* m_Slots = nullptr; // open-addressing table of offsets into m_Characters (0 = empty slot)
		u32 m_SlotCount = 0; // power of two
		u32 m_StringCount = 0;
		Allocator m_Allocator{}; // both buffers come from it and go back to it
	};

	// Out of memory gives an empty pool (m_Characters == nullptr); InternString and FindString then return the null id.
	[[nodiscard]] StringPool CreateStringPool(u32 initialCharacterCapacity, Allocator allocator);

	void DestroyStringPool(StringPool& pool);

	// Interns `text` (copying it on first sight) and returns its id. Text may contain NUL characters; GetStringView keeps
	// them, and `text` may be a view of a string already in the pool. Returns the null id (0) for empty text, for text that does not
	// fit the character buffer or the slot table, and when memory runs out.
	[[nodiscard]] StringPoolID InternString(StringPool& pool, std::string_view text);

	// The interned text. The pointer is invalidated by the next InternString call (the buffer may grow); keep the id.
	const char* GetString(const StringPool& pool, StringPoolID id);

	// Preserves embedded NULs; the view expires when the buffer grows or the pool is destroyed.
	std::string_view GetStringView(const StringPool& pool, StringPoolID id);

	// Id of already interned text, or a null id; never adds.
	StringPoolID FindString(const StringPool& pool, std::string_view text);
} // namespace core
