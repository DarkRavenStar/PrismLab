// engine/core/src/Arena.cpp
// Arena creation, aligned zeroed allocation, rewind and reset.
#include <cstdlib>
#include <cstring>

#include <core/Arena.h>
#include <core/Assert.h>

namespace core
{
Arena CreateArena(u64 capacity)
{
    Arena arena;
    arena.m_Base = static_cast<u8*>(std::calloc(capacity ? capacity : 1, 1));
    arena.m_Capacity = arena.m_Base ? capacity : 0;
    arena.m_OwnsMemory = true;
    return arena;
}

Arena CreateArenaFromBuffer(void* memory, u64 size)
{
    Arena arena;
    arena.m_Base = static_cast<u8*>(memory);
    arena.m_Capacity = size;
    return arena;
}

void DestroyArena(Arena& arena)
{
    if (arena.m_OwnsMemory)
    {
        std::free(arena.m_Base);
    }
    arena = Arena{};
}

void* AllocateFromArena(Arena& arena, u64 size, u64 alignment)
{
    CORE_ASSERT(alignment != 0 && (alignment & (alignment - 1)) == 0);
    const u64 address = reinterpret_cast<u64>(arena.m_Base) + arena.m_UsedSize;
    const u64 padding = (alignment - (address & (alignment - 1))) & (alignment - 1);
    if (padding > arena.m_Capacity - arena.m_UsedSize || size > arena.m_Capacity - arena.m_UsedSize - padding)
    {
        return nullptr;
    }
    u8* result = arena.m_Base + arena.m_UsedSize + padding;
    arena.m_UsedSize += padding + size;
    std::memset(result, 0, size);
    return result;
}

char* CopyStringToArena(Arena& arena, const char* text, u64 length)
{
    char* copy = static_cast<char*>(AllocateFromArena(arena, length + 1, 1));
    if (copy)
    {
        std::memcpy(copy, text, length);
        copy[length] = '\0';
    }
    return copy;
}

void RewindArena(Arena& arena, u64 mark)
{
    CORE_ASSERT(mark <= arena.m_UsedSize);
    arena.m_UsedSize = mark;
}

void ResetArena(Arena& arena)
{
    arena.m_UsedSize = 0;
}
}  // namespace core
