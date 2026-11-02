// engine/core/include/core/string_pool.h
// StringPool: interns strings so equal text gets one StringId; ids are stable, text is NUL-terminated.
#pragma once

#include <string_view>

#include <core/types.h>

namespace core
{
    // 0 means "no string" (and is also what the empty string interns to).
struct StringId
{
    u32 value = 0;

    friend bool operator==(StringId a, StringId b) = default;
};

struct StringPool
{
    char* chars = nullptr;  // byte 0 is a NUL so offset 0 is the empty string
    u32 charsUsed = 0;
    u32 charsCapacity = 0;
    u32* slots = nullptr;  // open-addressing table of offsets into chars (0 = empty slot)
    u32 slotCount = 0;     // power of two
    u32 stringCount = 0;
};

StringPool StringPoolCreate(u32 initialCharsCapacity = 4096);
void StringPoolDestroy(StringPool& pool);

    // Interns `text` (copying it on first sight) and returns its id.
StringId StringIntern(StringPool& pool, std::string_view text);

    // The interned text. The pointer is invalidated by the next StringIntern call (the buffer may grow); keep the id.
const char* StringGet(const StringPool& pool, StringId id);
std::string_view StringView(const StringPool& pool, StringId id);

    // Id of already interned text, or a null id; never adds.
StringId StringFind(const StringPool& pool, std::string_view text);
}  // namespace core
