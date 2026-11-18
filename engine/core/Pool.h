// engine/core/Pool.h
// Pool<T>: fixed-capacity free-list pool addressed by u32 index, for objects that need no stale-handle detection.
#pragma once

#include <cstdlib>
#include <type_traits>

#include <core/Assert.h>
#include <core/BasicTypes.h>

namespace core
{
constexpr u32 INVALID_POOL_INDEX = 0xffffffffu;

template <typename T>
struct Pool
{
    T* m_Items = nullptr;
    u32* m_NextFree = nullptr;  // free-list link per slot; INVALID_POOL_INDEX ends it
    u8* m_InUse = nullptr;      // 1 while the slot is allocated
    u32 m_Capacity = 0;
    u32 m_Count = 0;
    u32 m_FreeHead = INVALID_POOL_INDEX;
};

template <typename T>
void DestroyPool(Pool<T>& pool);

    // Out of memory is reported by the result: an empty pool (m_Items == nullptr, m_Capacity == 0) that behaves as full.
template <typename T>
Pool<T> CreatePool(u32 capacity)
{
    static_assert(std::is_trivially_destructible_v<T>);
    const u32 slotCount = capacity ? capacity : 1;
    Pool<T> pool;
    // Stop at the first failed allocation: allocating the other arrays after one failed would commit memory for nothing
    // (a 4 TiB pool whose item array failed still committed 16-36 GB on Windows and grew the pagefile, 2026-11-18).
    pool.m_Items = static_cast<T*>(std::calloc(slotCount, sizeof(T)));
    if (!pool.m_Items)
    {
        return pool;  // empty pool: m_Items == nullptr, capacity 0
    }

    pool.m_NextFree = static_cast<u32*>(std::calloc(slotCount, sizeof(u32)));
    if (!pool.m_NextFree)
    {
        DestroyPool(pool);  // frees what was allocated and leaves an empty pool
        return pool;
    }

    pool.m_InUse = static_cast<u8*>(std::calloc(slotCount, sizeof(u8)));
    if (!pool.m_InUse)
    {
        DestroyPool(pool);  // frees what was allocated and leaves an empty pool
        return pool;
    }

    pool.m_Capacity = capacity;
    for (u32 i = capacity; i > 0; --i)
    {
        pool.m_NextFree[i - 1] = pool.m_FreeHead;
        pool.m_FreeHead = i - 1;
    }
    return pool;
}

template <typename T>
void DestroyPool(Pool<T>& pool)
{
    std::free(pool.m_Items);
    std::free(pool.m_NextFree);
    std::free(pool.m_InUse);
    pool = Pool<T>{};
}

    // Returns the index of a value-initialised slot, or INVALID_POOL_INDEX when full.
template <typename T>
u32 AllocatePoolSlot(Pool<T>& pool)
{
    if (pool.m_FreeHead == INVALID_POOL_INDEX)
    {
        return INVALID_POOL_INDEX;
    }
    const u32 index = pool.m_FreeHead;
    pool.m_FreeHead = pool.m_NextFree[index];
    pool.m_InUse[index] = 1;
    pool.m_Items[index] = T{};
    ++pool.m_Count;
    return index;
}

    // Returns false (and changes nothing) for an out-of-range or already free index.
template <typename T>
bool FreePoolSlot(Pool<T>& pool, u32 index)
{
    if (index >= pool.m_Capacity || !pool.m_InUse[index])
    {
        return false;
    }
    pool.m_InUse[index] = 0;
    pool.m_NextFree[index] = pool.m_FreeHead;
    pool.m_FreeHead = index;
    --pool.m_Count;
    return true;
}

template <typename T>
bool IsPoolSlotUsed(const Pool<T>& pool, u32 index)
{
    return index < pool.m_Capacity && pool.m_InUse[index] != 0;
}

template <typename T>
T& GetPoolItem(Pool<T>& pool, u32 index)
{
    CORE_ASSERT(IsPoolSlotUsed(pool, index));
    return pool.m_Items[index];
}

template <typename T>
const T& GetPoolItem(const Pool<T>& pool, u32 index)
{
    CORE_ASSERT(IsPoolSlotUsed(pool, index));
    return pool.m_Items[index];
}
}  // namespace core
