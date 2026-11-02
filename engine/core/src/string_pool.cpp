// engine/core/src/string_pool.cpp
// Open-addressing intern table over a growing character buffer.
#include <cstdlib>
#include <cstring>

#include <core/hash.h>
#include <core/string_pool.h>

namespace core
{
namespace
{
constexpr u32 INITIAL_SLOT_COUNT = 64;

        // Linear probe for `text`; returns the slot holding it, or the empty slot where it would go.
u32 FindSlot(const StringPool& pool, std::string_view text)
{
    const u32 mask = pool.slotCount - 1;
    u32 slot = Fnv1a32(text) & mask;
    while (pool.slots[slot] != 0)
    {
        const char* existing = pool.chars + pool.slots[slot];
        if (std::strlen(existing) == text.size() && std::memcmp(existing, text.data(), text.size()) == 0)
        {
            break;
        }
        slot = (slot + 1) & mask;
    }
    return slot;
}

void GrowSlots(StringPool& pool)
{
    u32* oldSlots = pool.slots;
    const u32 oldCount = pool.slotCount;
    pool.slotCount = oldCount * 2;
    pool.slots = static_cast<u32*>(std::calloc(pool.slotCount, sizeof(u32)));
    for (u32 i = 0; i < oldCount; ++i)
    {
        if (oldSlots[i] != 0)
        {
            pool.slots[FindSlot(pool, pool.chars + oldSlots[i])] = oldSlots[i];
        }
    }
    std::free(oldSlots);
}
}  // namespace

StringPool StringPoolCreate(u32 initialCharsCapacity)
{
    StringPool pool;
    pool.charsCapacity = initialCharsCapacity < 16 ? 16 : initialCharsCapacity;
    pool.chars = static_cast<char*>(std::calloc(pool.charsCapacity, 1));
    pool.charsUsed = 1;  // byte 0 is the empty string
    pool.slotCount = INITIAL_SLOT_COUNT;
    pool.slots = static_cast<u32*>(std::calloc(pool.slotCount, sizeof(u32)));
    return pool;
}

void StringPoolDestroy(StringPool& pool)
{
    std::free(pool.chars);
    std::free(pool.slots);
    pool = StringPool{};
}

StringId StringFind(const StringPool& pool, std::string_view text)
{
    if (text.empty())
    {
        return StringId{};
    }
    return StringId{ .value = pool.slots[FindSlot(pool, text)] };
}

StringId StringIntern(StringPool& pool, std::string_view text)
{
    if (text.empty())
    {
        return StringId{};
    }
    u32 slot = FindSlot(pool, text);
    if (pool.slots[slot] != 0)
    {
        return StringId{ .value = pool.slots[slot] };
    }
    if ((pool.stringCount + 1) * 10 > pool.slotCount * 7)  // keep load factor under 0.7
    {
        GrowSlots(pool);
        slot = FindSlot(pool, text);
    }
    const u32 needed = pool.charsUsed + static_cast<u32>(text.size()) + 1;
    if (needed > pool.charsCapacity)
    {
        u32 capacity = pool.charsCapacity;
        while (capacity < needed)
        {
            capacity *= 2;
        }
        pool.chars = static_cast<char*>(std::realloc(pool.chars, capacity));
        pool.charsCapacity = capacity;
    }
    const u32 offset = pool.charsUsed;
    std::memcpy(pool.chars + offset, text.data(), text.size());
    pool.chars[offset + text.size()] = '\0';
    pool.charsUsed = needed;
    pool.slots[slot] = offset;
    ++pool.stringCount;
    return StringId{ .value = offset };
}

const char* StringGet(const StringPool& pool, StringId id)
{
    return pool.chars + id.value;
}

std::string_view StringView(const StringPool& pool, StringId id)
{
    return std::string_view(pool.chars + id.value);
}
}  // namespace core
