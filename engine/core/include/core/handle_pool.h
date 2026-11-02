// engine/core/include/core/handle_pool.h
// HandlePool<T>: fixed-capacity pool whose Handle<T> (32-bit index + 32-bit generation) detects use after free.
#pragma once

#include <cstdlib>
#include <type_traits>

#include <core/types.h>

namespace core
{
    // Generation 0 is never issued, so a default Handle is null. The type parameter keeps handles of different
    // pools from being mixed up at compile time.
template <typename T>
struct Handle
{
    u32 index = 0;
    u32 generation = 0;

    friend bool operator==(Handle a, Handle b) = default;
};

template <typename T>
bool HandleIsNull(Handle<T> handle)
{
    return handle.generation == 0;
}

constexpr u32 HANDLE_POOL_END = 0xffffffffu;

template <typename T>
struct HandlePool
{
    T* items = nullptr;
    u32* generations = nullptr;  // current generation per slot, 1 or more
    u32* nextFree = nullptr;
    u8* inUse = nullptr;
    u32 capacity = 0;
    u32 count = 0;
    u32 freeHead = HANDLE_POOL_END;
};

template <typename T>
HandlePool<T> HandlePoolCreate(u32 capacity)
{
    static_assert(std::is_trivially_destructible_v<T>);
    const u32 slots = capacity ? capacity : 1;
    HandlePool<T> pool;
    pool.items = static_cast<T*>(std::calloc(slots, sizeof(T)));
    pool.generations = static_cast<u32*>(std::calloc(slots, sizeof(u32)));
    pool.nextFree = static_cast<u32*>(std::calloc(slots, sizeof(u32)));
    pool.inUse = static_cast<u8*>(std::calloc(slots, sizeof(u8)));
    pool.capacity = capacity;
    for (u32 i = capacity; i > 0; --i)
    {
        pool.generations[i - 1] = 1;
        pool.nextFree[i - 1] = pool.freeHead;
        pool.freeHead = i - 1;
    }
    return pool;
}

template <typename T>
void HandlePoolDestroy(HandlePool<T>& pool)
{
    std::free(pool.items);
    std::free(pool.generations);
    std::free(pool.nextFree);
    std::free(pool.inUse);
    pool = HandlePool<T>{};
}

    // Stores `value` in a free slot. Returns a null Handle when the pool is full.
template <typename T>
Handle<T> HandleAlloc(HandlePool<T>& pool, const T& value = T{})
{
    if (pool.freeHead == HANDLE_POOL_END)
    {
        return Handle<T>{};
    }
    const u32 index = pool.freeHead;
    pool.freeHead = pool.nextFree[index];
    pool.inUse[index] = 1;
    pool.items[index] = value;
    ++pool.count;
    return Handle<T>{ .index = index, .generation = pool.generations[index] };
}

template <typename T>
bool HandleIsValid(const HandlePool<T>& pool, Handle<T> handle)
{
    return handle.index < pool.capacity && pool.inUse[handle.index] != 0 &&
           pool.generations[handle.index] == handle.generation;
}

    // Frees the slot and bumps its generation so old copies of the handle go stale. False for a stale/null handle.
template <typename T>
bool HandleFree(HandlePool<T>& pool, Handle<T> handle)
{
    if (!HandleIsValid(pool, handle))
    {
        return false;
    }
    pool.inUse[handle.index] = 0;
    const u32 next = pool.generations[handle.index] + 1;
    pool.generations[handle.index] = next == 0 ? 1 : next;  // skip 0 on wrap-around
    pool.nextFree[handle.index] = pool.freeHead;
    pool.freeHead = handle.index;
    --pool.count;
    return true;
}

    // The item, or nullptr for a stale/null handle.
template <typename T>
T* HandleGet(HandlePool<T>& pool, Handle<T> handle)
{
    return HandleIsValid(pool, handle) ? &pool.items[handle.index] : nullptr;
}

template <typename T>
const T* HandleGet(const HandlePool<T>& pool, Handle<T> handle)
{
    return HandleIsValid(pool, handle) ? &pool.items[handle.index] : nullptr;
}
}  // namespace core
