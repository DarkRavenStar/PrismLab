// engine/core/src/StringPool.cpp
// Open-addressing intern table over a growing character buffer.
#include <cstdlib>
#include <cstring>

#include <core/Hash.h>
#include <core/StringPool.h>

namespace core
{
namespace
{
constexpr u32 INITIAL_SLOT_COUNT = 64;

        // Linear probe for `text`; returns the slot holding it, or the empty slot where it would go.
u32 FindSlot(const StringPool& pool, std::string_view text)
{
    const u32 mask = pool.m_SlotCount - 1;
    u32 slot = Fnv1a32(text) & mask;
    while (pool.m_Slots[slot] != 0)
    {
        const char* existing = pool.m_Characters + pool.m_Slots[slot];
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
    u32* oldSlots = pool.m_Slots;
    const u32 oldSlotCount = pool.m_SlotCount;
    pool.m_SlotCount = oldSlotCount * 2;
    pool.m_Slots = static_cast<u32*>(std::calloc(pool.m_SlotCount, sizeof(u32)));
    for (u32 i = 0; i < oldSlotCount; ++i)
    {
        if (oldSlots[i] != 0)
        {
            pool.m_Slots[FindSlot(pool, pool.m_Characters + oldSlots[i])] = oldSlots[i];
        }
    }
    std::free(oldSlots);
}
}  // namespace

StringPool CreateStringPool(u32 initialCharacterCapacity)
{
    StringPool pool;
    pool.m_CharacterCapacity = initialCharacterCapacity < 16 ? 16 : initialCharacterCapacity;
    pool.m_Characters = static_cast<char*>(std::calloc(pool.m_CharacterCapacity, 1));
    pool.m_UsedCharacterCount = 1;  // byte 0 is the empty string
    pool.m_SlotCount = INITIAL_SLOT_COUNT;
    pool.m_Slots = static_cast<u32*>(std::calloc(pool.m_SlotCount, sizeof(u32)));
    return pool;
}

void DestroyStringPool(StringPool& pool)
{
    std::free(pool.m_Characters);
    std::free(pool.m_Slots);
    pool = StringPool{};
}

StringId FindString(const StringPool& pool, std::string_view text)
{
    if (text.empty())
    {
        return StringId{};
    }
    return StringId{ .m_Value = pool.m_Slots[FindSlot(pool, text)] };
}

StringId InternString(StringPool& pool, std::string_view text)
{
    if (text.empty())
    {
        return StringId{};
    }
    u32 slot = FindSlot(pool, text);
    if (pool.m_Slots[slot] != 0)
    {
        return StringId{ .m_Value = pool.m_Slots[slot] };
    }
    if ((pool.m_StringCount + 1) * 10 > pool.m_SlotCount * 7)  // keep load factor under 0.7
    {
        GrowSlots(pool);
        slot = FindSlot(pool, text);
    }
    const u32 neededCharacterCount = pool.m_UsedCharacterCount + static_cast<u32>(text.size()) + 1;
    if (neededCharacterCount > pool.m_CharacterCapacity)
    {
        u32 capacity = pool.m_CharacterCapacity;
        while (capacity < neededCharacterCount)
        {
            capacity *= 2;
        }
        pool.m_Characters = static_cast<char*>(std::realloc(pool.m_Characters, capacity));
        pool.m_CharacterCapacity = capacity;
    }
    const u32 offset = pool.m_UsedCharacterCount;
    std::memcpy(pool.m_Characters + offset, text.data(), text.size());
    pool.m_Characters[offset + text.size()] = '\0';
    pool.m_UsedCharacterCount = neededCharacterCount;
    pool.m_Slots[slot] = offset;
    ++pool.m_StringCount;
    return StringId{ .m_Value = offset };
}

const char* GetString(const StringPool& pool, StringId id)
{
    return pool.m_Characters + id.m_Value;
}

std::string_view GetStringView(const StringPool& pool, StringId id)
{
    return std::string_view(pool.m_Characters + id.m_Value);
}
}  // namespace core
