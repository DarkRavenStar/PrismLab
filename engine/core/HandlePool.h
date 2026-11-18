// engine/core/HandlePool.h
// HandlePool<T>: fixed-capacity pool whose Handle<T> (32-bit index + 32-bit generation) detects use after free.
#pragma once

#include <cstdlib>
#include <type_traits>

#include <core/BasicTypes.h>

namespace core
{
    // Generation 0 is never issued, so a default Handle is null. The type parameter keeps handles of different
    // pools from being mixed up at compile time.
template <typename T>
struct Handle
{
    u32 m_Index = 0;
    u32 m_Generation = 0;

    friend bool operator==(Handle a, Handle b) = default;
};

template <typename T>
bool IsInvalidHandle(Handle<T> handle)
{
    return handle.m_Generation == 0;
}

constexpr u32 INVALID_HANDLE_POOL_INDEX = 0xffffffffu;

template <typename T>
struct HandlePool
{
    T* m_Items = nullptr;
    u32* m_Generations = nullptr;  // current generation per slot, 1 or more
    u32* m_NextFree = nullptr;
    u8* m_InUse = nullptr;
    u32 m_Capacity = 0;
    u32 m_Count = 0;
    u32 m_FreeHead = INVALID_HANDLE_POOL_INDEX;
};

template <typename T>
void DestroyHandlePool(HandlePool<T>& pool);

    // Out of memory is reported by the result: an empty pool (m_Items == nullptr, m_Capacity == 0) that behaves as full.
template <typename T>
HandlePool<T> CreateHandlePool(u32 capacity)
{
    static_assert(std::is_trivially_destructible_v<T>);
    const u32 slotCount = capacity ? capacity : 1;
    HandlePool<T> pool;
    // Stop at the first failed allocation: allocating the other arrays after one failed would commit memory for nothing
    // (a 4 TiB pool whose item array failed still committed 16-36 GB on Windows and grew the pagefile, 2026-11-18).
    pool.m_Items = static_cast<T*>(std::calloc(slotCount, sizeof(T)));
    if (!pool.m_Items)
    {
        return pool;  // empty pool: m_Items == nullptr, capacity 0
    }

    pool.m_Generations = static_cast<u32*>(std::calloc(slotCount, sizeof(u32)));
    if (!pool.m_Generations)
    {
        DestroyHandlePool(pool);  // frees what was allocated and leaves an empty pool
        return pool;
    }

    pool.m_NextFree = static_cast<u32*>(std::calloc(slotCount, sizeof(u32)));
    if (!pool.m_NextFree)
    {
        DestroyHandlePool(pool);  // frees what was allocated and leaves an empty pool
        return pool;
    }

    pool.m_InUse = static_cast<u8*>(std::calloc(slotCount, sizeof(u8)));
    if (!pool.m_InUse)
    {
        DestroyHandlePool(pool);  // frees what was allocated and leaves an empty pool
        return pool;
    }

    pool.m_Capacity = capacity;
    for (u32 i = capacity; i > 0; --i)
    {
        pool.m_Generations[i - 1] = 1;
        pool.m_NextFree[i - 1] = pool.m_FreeHead;
        pool.m_FreeHead = i - 1;
    }
    return pool;
}

template <typename T>
void DestroyHandlePool(HandlePool<T>& pool)
{
    std::free(pool.m_Items);
    std::free(pool.m_Generations);
    std::free(pool.m_NextFree);
    std::free(pool.m_InUse);
    pool = HandlePool<T>{};
}

    // Stores `value` in a free slot. Returns a null Handle when the pool is full.
template <typename T>
Handle<T> AllocateHandle(HandlePool<T>& pool, const T& value = T{})
{
    if (pool.m_FreeHead == INVALID_HANDLE_POOL_INDEX)
    {
        return Handle<T>{};
    }
    const u32 index = pool.m_FreeHead;
    pool.m_FreeHead = pool.m_NextFree[index];
    pool.m_InUse[index] = 1;
    pool.m_Items[index] = value;
    ++pool.m_Count;
    return Handle<T>{ .m_Index = index, .m_Generation = pool.m_Generations[index] };
}

template <typename T>
bool IsHandleValid(const HandlePool<T>& pool, Handle<T> handle)
{
    return handle.m_Index < pool.m_Capacity && pool.m_InUse[handle.m_Index] != 0 &&
           pool.m_Generations[handle.m_Index] == handle.m_Generation;
}

    // Frees the slot and bumps its generation so old copies of the handle go stale. False for a stale/null handle.
template <typename T>
bool FreeHandle(HandlePool<T>& pool, Handle<T> handle)
{
    if (!IsHandleValid(pool, handle))
    {
        return false;
    }
    pool.m_InUse[handle.m_Index] = 0;
    const u32 nextGeneration = pool.m_Generations[handle.m_Index] + 1;
    pool.m_Generations[handle.m_Index] = nextGeneration == 0 ? 1 : nextGeneration;  // skip 0 on wrap-around
    pool.m_NextFree[handle.m_Index] = pool.m_FreeHead;
    pool.m_FreeHead = handle.m_Index;
    --pool.m_Count;
    return true;
}

    // The item, or nullptr for a stale/null handle.
template <typename T>
T* FindHandlePoolItem(HandlePool<T>& pool, Handle<T> handle)
{
    return IsHandleValid(pool, handle) ? &pool.m_Items[handle.m_Index] : nullptr;
}

template <typename T>
const T* FindHandlePoolItem(const HandlePool<T>& pool, Handle<T> handle)
{
    return IsHandleValid(pool, handle) ? &pool.m_Items[handle.m_Index] : nullptr;
}
}  // namespace core
