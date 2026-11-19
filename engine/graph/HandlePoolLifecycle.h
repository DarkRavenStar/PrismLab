// engine/graph/HandlePoolLifecycle.h
// Growth and the retire/revive/release life cycle on top of core::HandlePool, used by the graph tables.
// Paradigm: DOD for the data (the pool is plain arrays: items, generations, nextFree, inUse, a free-list head), and
// Template machinery for the code (every function is a template over the pool's item type T, so no .cpp is needed).
// Used by Graph.cpp.
#pragma once

#include <cstring>
#include <type_traits>

#include <core/HandlePool.h>

namespace graph
{
// Why a third state besides "free" and "in use": undo must bring a removed node back with the SAME handle, so that
// later commands in the redo stack (which store handles) still point at it. A removed row is therefore RETIRED:
// inUse = 0 (every handle to it reads as stale, so stale-handle detection still works) but the slot stays off the free
// list, so nothing else can take it. The slot is RELEASED (generation bumped, pushed on the free list) only when no
// command can bring it back any more: the redo entry is discarded, the history is cleared, or history is off.
// Generations are 32 bits and wrap around after 2^32 releases of one slot (skipping 0), so an old handle could alias a
// later object only after that many reuses of the same slot: stale-handle detection is not absolute.
// Candidate for engine/core once a second module needs it.

// Grows the pool to `newCapacity` slots, keeping every handle valid. False when out of memory (pool unchanged).
template <typename T>
bool GrowHandlePool(core::HandlePool<T>& pool, u32 newCapacity)
{
    static_assert(std::is_trivially_copyable_v<T>);
    if (newCapacity <= pool.m_Capacity)
    {
        return true;
    }
    core::HandlePool<T> grownPool = core::CreateHandlePool<T>(newCapacity, pool.m_Allocator);
    if (!grownPool.m_Items || !grownPool.m_Generations || !grownPool.m_NextFree || !grownPool.m_InUse)
    {
        core::DestroyHandlePool(grownPool);
        return false;
    }
    const u32 oldCapacity = pool.m_Capacity;
    std::memcpy(grownPool.m_Items, pool.m_Items, sizeof(T) * oldCapacity);
    std::memcpy(grownPool.m_Generations, pool.m_Generations, sizeof(u32) * oldCapacity);
    std::memcpy(grownPool.m_NextFree, pool.m_NextFree, sizeof(u32) * oldCapacity);
    std::memcpy(grownPool.m_InUse, pool.m_InUse, sizeof(u8) * oldCapacity);
    // New slots go first on the free list (lowest index first), then the old free list.
    for (u32 i = oldCapacity; i < newCapacity; ++i)
    {
        grownPool.m_NextFree[i] = i + 1 < newCapacity ? i + 1 : pool.m_FreeHead;
    }
    grownPool.m_FreeHead = oldCapacity;
    grownPool.m_Count = pool.m_Count;
    core::DestroyHandlePool(pool);
    pool = grownPool;
    return true;
}

// Allocates, growing by doubling when full. Null handle only when out of memory.
template <typename T>
core::Handle<T> AllocateHandleWithGrowth(core::HandlePool<T>& pool, const T& value = T{})
{
    if (pool.m_FreeHead == core::INVALID_HANDLE_POOL_INDEX)
    {
        const u32 newCapacity = pool.m_Capacity < 16 ? 16 : pool.m_Capacity * 2;
        if (!GrowHandlePool(pool, newCapacity))
        {
            return core::Handle<T>{};
        }
    }
    return core::AllocateHandle(pool, value);
}

// Makes sure the next `count` allocations cannot fail (walks at most `count` free-list entries), so a multi-row edit
// such as "node plus its sockets" never stops half-way. False when out of memory.
template <typename T>
bool ReserveFreeSlots(core::HandlePool<T>& pool, u32 count)
{
    u32 freeCount = 0;
    for (u32 slot = pool.m_FreeHead; slot != core::INVALID_HANDLE_POOL_INDEX && freeCount < count;
         slot = pool.m_NextFree[slot])
    {
        ++freeCount;
    }
    if (freeCount >= count)
    {
        return true;
    }
    const u32 doubledCapacity = pool.m_Capacity < 16 ? 16 : pool.m_Capacity * 2;
    const u32 neededCapacity = pool.m_Capacity + (count - freeCount);
    return GrowHandlePool(pool, doubledCapacity > neededCapacity ? doubledCapacity : neededCapacity);
}

// In use -> retired: handles read as stale, the slot is kept. False for a stale handle.
template <typename T>
bool RetireHandle(core::HandlePool<T>& pool, core::Handle<T> handle)
{
    if (!core::IsHandleValid(pool, handle))
    {
        return false;
    }
    pool.m_InUse[handle.m_Index] = 0;
    --pool.m_Count;
    return true;
}

// Retired -> in use, same handle. The caller guarantees the slot is retired (not free); the generation check catches
// a handle from an older life of the slot.
template <typename T>
bool ReviveHandle(core::HandlePool<T>& pool, core::Handle<T> handle)
{
    if (handle.m_Index >= pool.m_Capacity || pool.m_InUse[handle.m_Index] != 0 ||
        pool.m_Generations[handle.m_Index] != handle.m_Generation)
    {
        return false;
    }
    pool.m_InUse[handle.m_Index] = 1;
    ++pool.m_Count;
    return true;
}

// Retired -> free: bumps the generation so the handle stays stale forever, then frees the slot for reuse.
template <typename T>
bool FreeRetiredHandle(core::HandlePool<T>& pool, core::Handle<T> handle)
{
    if (handle.m_Index >= pool.m_Capacity || pool.m_InUse[handle.m_Index] != 0 ||
        pool.m_Generations[handle.m_Index] != handle.m_Generation)
    {
        return false;
    }
    const u32 nextGeneration = pool.m_Generations[handle.m_Index] + 1;
    pool.m_Generations[handle.m_Index] = nextGeneration == 0 ? 1 : nextGeneration;
    pool.m_NextFree[handle.m_Index] = pool.m_FreeHead;
    pool.m_FreeHead = handle.m_Index;
    return true;
}
}  // namespace graph
