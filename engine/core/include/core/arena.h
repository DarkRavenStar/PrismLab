// engine/core/include/core/arena.h
// Arena: linear allocator over one block; free everything at once with ArenaReset or rewind to a mark.
#pragma once

#include <type_traits>

#include <core/types.h>

namespace core
{
constexpr u64 ARENA_DEFAULT_ALIGNMENT = 16;

struct Arena
{
    u8* base = nullptr;
    u64 capacity = 0;
    u64 used = 0;
    bool ownsMemory = false;
};

    // Allocates `capacity` bytes from the heap. ArenaDestroy releases them.
Arena ArenaCreate(u64 capacity);

    // Wraps memory you own (stack array, static buffer); ArenaDestroy only clears the struct.
Arena ArenaFromBuffer(void* memory, u64 size);

void ArenaDestroy(Arena& arena);

    // Returns `size` zeroed bytes aligned to `alignment` (power of two), or nullptr when the arena is full.
void* ArenaAlloc(Arena& arena, u64 size, u64 alignment = ARENA_DEFAULT_ALIGNMENT);

    // Typed array of `count` zeroed elements; T must be trivially destructible (the arena never runs destructors).
template <typename T>
T* ArenaAllocArray(Arena& arena, u64 count)
{
    static_assert(std::is_trivially_destructible_v<T>);
    return static_cast<T*>(ArenaAlloc(arena, sizeof(T) * count, alignof(T)));
}

    // Copies `length` characters plus a terminator into the arena. Returns nullptr when full.
char* ArenaCopyString(Arena& arena, const char* text, u64 length);

inline u64 ArenaMark(const Arena& arena)
{
    return arena.used;
}
void ArenaRewind(Arena& arena, u64 mark);
void ArenaReset(Arena& arena);
inline u64 ArenaRemaining(const Arena& arena)
{
    return arena.capacity - arena.used;
}
}  // namespace core
