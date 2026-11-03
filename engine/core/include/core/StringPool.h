// engine/core/include/core/StringPool.h
// StringPool: interns strings so equal text gets one StringId; ids are stable, text is NUL-terminated.
#pragma once

#include <string_view>

#include <core/BasicTypes.h>

namespace core
{
    // 0 means "no string" (and is also what the empty string interns to).
struct StringId
{
    u32 m_Value = 0;

    friend bool operator==(StringId a, StringId b) = default;
};

struct StringPool
{
    char* m_Characters = nullptr;  // byte 0 is a NUL so offset 0 is the empty string
    u32 m_UsedCharacterCount = 0;
    u32 m_CharacterCapacity = 0;
    u32* m_Slots = nullptr;  // open-addressing table of offsets into chars (0 = empty slot)
    u32 m_SlotCount = 0;     // power of two
    u32 m_StringCount = 0;
};

StringPool CreateStringPool(u32 initialCharacterCapacity = 4096);
void DestroyStringPool(StringPool& pool);

    // Interns `text` (copying it on first sight) and returns its id.
StringId InternString(StringPool& pool, std::string_view text);

    // The interned text. The pointer is invalidated by the next InternString call (the buffer may grow); keep the id.
const char* GetString(const StringPool& pool, StringId id);
std::string_view GetStringView(const StringPool& pool, StringId id);

    // Id of already interned text, or a null id; never adds.
StringId FindString(const StringPool& pool, std::string_view text);
}  // namespace core
