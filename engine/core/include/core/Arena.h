// engine/core/include/core/Arena.h
// Arena: linear allocator over one block; free everything at once with ResetArena or rewind to a mark.
#pragma once

#include <type_traits>

#include <core/BasicTypes.h>

namespace core
{
constexpr u64 ARENA_DEFAULT_ALIGNMENT = 16;

struct Arena
{
    u8* m_Base = nullptr;
    u64 m_Capacity = 0;
    u64 m_UsedSize = 0;
    bool m_OwnsMemory = false;
};

    // Allocates `capacity` bytes from the heap. ArenaDestroy releases them.
Arena CreateArena(u64 capacity);

    // Wraps memory you own (stack array, static buffer); DestroyArena only clears the struct.
Arena CreateArenaFromBuffer(void* memory, u64 size);

void DestroyArena(Arena& arena);

    // Returns `size` zeroed bytes aligned to `alignment` (power of two), or nullptr when the arena is full.
void* AllocateFromArena(Arena& arena, u64 size, u64 alignment = ARENA_DEFAULT_ALIGNMENT);

    // Typed array of `count` zeroed elements; T must be trivially destructible (the arena never runs destructors).
template <typename T>
T* AllocateArrayFromArena(Arena& arena, u64 count)
{
    static_assert(std::is_trivially_destructible_v<T>);
    return static_cast<T*>(AllocateFromArena(arena, sizeof(T) * count, alignof(T)));
}

    // Copies `length` characters plus a terminator into the arena. Returns nullptr when full.
char* CopyStringToArena(Arena& arena, const char* text, u64 length);

inline u64 GetArenaMark(const Arena& arena)
{
    return arena.m_UsedSize;
}
void RewindArena(Arena& arena, u64 mark);
void ResetArena(Arena& arena);
inline u64 GetArenaRemainingSize(const Arena& arena)
{
    return arena.m_Capacity - arena.m_UsedSize;
}
}  // namespace core
