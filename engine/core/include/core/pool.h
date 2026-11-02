// engine/core/include/core/pool.h
// Pool<T>: fixed-capacity free-list pool addressed by u32 index, for objects that need no stale-handle detection.
#pragma once

#include <cstdlib>
#include <type_traits>

#include <core/assert.h>
#include <core/types.h>

namespace core
{
constexpr u32 POOL_INVALID_INDEX = 0xffffffffu;

template <typename T>
struct Pool
{
    T* items = nullptr;
    u32* nextFree = nullptr;  // free-list link per slot; POOL_INVALID_INDEX ends it
    u8* inUse = nullptr;      // 1 while the slot is allocated
    u32 capacity = 0;
    u32 count = 0;
    u32 freeHead = POOL_INVALID_INDEX;
};

template <typename T>
Pool<T> PoolCreate(u32 capacity)
{
    static_assert(std::is_trivially_destructible_v<T>);
    const u32 slots = capacity ? capacity : 1;
    Pool<T> pool;
    pool.items = static_cast<T*>(std::calloc(slots, sizeof(T)));
    pool.nextFree = static_cast<u32*>(std::calloc(slots, sizeof(u32)));
    pool.inUse = static_cast<u8*>(std::calloc(slots, sizeof(u8)));
    pool.capacity = capacity;
    for (u32 i = capacity; i > 0; --i)
    {
        pool.nextFree[i - 1] = pool.freeHead;
        pool.freeHead = i - 1;
    }
    return pool;
}

template <typename T>
void PoolDestroy(Pool<T>& pool)
{
    std::free(pool.items);
    std::free(pool.nextFree);
    std::free(pool.inUse);
    pool = Pool<T>{};
}

    // Returns the index of a value-initialised slot, or POOL_INVALID_INDEX when full.
template <typename T>
u32 PoolAlloc(Pool<T>& pool)
{
    if (pool.freeHead == POOL_INVALID_INDEX)
    {
        return POOL_INVALID_INDEX;
    }
    const u32 index = pool.freeHead;
    pool.freeHead = pool.nextFree[index];
    pool.inUse[index] = 1;
    pool.items[index] = T{};
    ++pool.count;
    return index;
}

    // Returns false (and changes nothing) for an out-of-range or already free index.
template <typename T>
bool PoolFree(Pool<T>& pool, u32 index)
{
    if (index >= pool.capacity || !pool.inUse[index])
    {
        return false;
    }
    pool.inUse[index] = 0;
    pool.nextFree[index] = pool.freeHead;
    pool.freeHead = index;
    --pool.count;
    return true;
}

template <typename T>
bool PoolIsUsed(const Pool<T>& pool, u32 index)
{
    return index < pool.capacity && pool.inUse[index] != 0;
}

template <typename T>
T& PoolAt(Pool<T>& pool, u32 index)
{
    CORE_ASSERT(PoolIsUsed(pool, index));
    return pool.items[index];
}

template <typename T>
const T& PoolAt(const Pool<T>& pool, u32 index)
{
    CORE_ASSERT(PoolIsUsed(pool, index));
    return pool.items[index];
}
}  // namespace core
