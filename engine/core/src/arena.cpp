// engine/core/src/arena.cpp
// Arena creation, aligned zeroed allocation, rewind and reset.
#include <cstdlib>
#include <cstring>

#include <core/arena.h>
#include <core/assert.h>

namespace core
{
Arena ArenaCreate(u64 capacity)
{
    Arena arena;
    arena.base = static_cast<u8*>(std::calloc(capacity ? capacity : 1, 1));
    arena.capacity = arena.base ? capacity : 0;
    arena.ownsMemory = true;
    return arena;
}

Arena ArenaFromBuffer(void* memory, u64 size)
{
    Arena arena;
    arena.base = static_cast<u8*>(memory);
    arena.capacity = size;
    return arena;
}

void ArenaDestroy(Arena& arena)
{
    if (arena.ownsMemory)
    {
        std::free(arena.base);
    }
    arena = Arena{};
}

void* ArenaAlloc(Arena& arena, u64 size, u64 alignment)
{
    CORE_ASSERT(alignment != 0 && (alignment & (alignment - 1)) == 0);
    const u64 address = reinterpret_cast<u64>(arena.base) + arena.used;
    const u64 padding = (alignment - (address & (alignment - 1))) & (alignment - 1);
    if (padding > arena.capacity - arena.used || size > arena.capacity - arena.used - padding)
    {
        return nullptr;
    }
    u8* result = arena.base + arena.used + padding;
    arena.used += padding + size;
    std::memset(result, 0, size);
    return result;
}

char* ArenaCopyString(Arena& arena, const char* text, u64 length)
{
    char* copy = static_cast<char*>(ArenaAlloc(arena, length + 1, 1));
    if (copy)
    {
        std::memcpy(copy, text, length);
        copy[length] = '\0';
    }
    return copy;
}

void ArenaRewind(Arena& arena, u64 mark)
{
    CORE_ASSERT(mark <= arena.used);
    arena.used = mark;
}

void ArenaReset(Arena& arena)
{
    arena.used = 0;
}
}  // namespace core
