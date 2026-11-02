// engine/graph/include/graph/handle_pool_ext.h
// Growth and the retire/revive/release life cycle on top of core::HandlePool, used by both graph flavours.
// Paradigm: DOD for the data (the pool is plain arrays: items, generations, nextFree, inUse, a free-list head), and
// Template machinery for the code (every function is a template over the pool's item type T, so no .cpp is needed).
// Used by graph.cpp (DOD tables). The entity store variant does not use it: it has engine::entities's EntityTable instead, where
// "retired" is a Retired tag component rather than a flipped inUse byte.
#pragma once

#include <cstring>
#include <type_traits>

#include <core/handle_pool.h>

namespace graph
{
// Why a third state besides "free" and "in use": undo must bring a removed node back with the SAME handle, so that
// later commands in the redo stack (which store handles) still point at it. A removed row is therefore RETIRED:
// inUse = 0 (every handle to it reads as stale, so stale-handle detection still works) but the slot stays off the free
// list, so nothing else can take it. The slot is RELEASED (generation bumped, pushed on the free list) only when no
// command can bring it back any more: the redo entry is discarded, the history is cleared, or history is off.
// Because generations only ever grow, an old handle can never alias a later object (no ABA through undo).
// Candidate for engine/core once a second module needs it.

// Grows the pool to `newCapacity` slots, keeping every handle valid. False when out of memory (pool unchanged).
template <typename T>
bool HandlePoolGrow(core::HandlePool<T>& pool, u32 newCapacity)
{
    static_assert(std::is_trivially_copyable_v<T>);
    if (newCapacity <= pool.capacity)
    {
        return true;
    }
    core::HandlePool<T> bigger = core::HandlePoolCreate<T>(newCapacity);
    if (!bigger.items || !bigger.generations || !bigger.nextFree || !bigger.inUse)
    {
        core::HandlePoolDestroy(bigger);
        return false;
    }
    const u32 old = pool.capacity;
    std::memcpy(bigger.items, pool.items, sizeof(T) * old);
    std::memcpy(bigger.generations, pool.generations, sizeof(u32) * old);
    std::memcpy(bigger.nextFree, pool.nextFree, sizeof(u32) * old);
    std::memcpy(bigger.inUse, pool.inUse, sizeof(u8) * old);
    // New slots go first on the free list (lowest index first), then the old free list.
    for (u32 i = old; i < newCapacity; ++i)
    {
        bigger.nextFree[i] = i + 1 < newCapacity ? i + 1 : pool.freeHead;
    }
    bigger.freeHead = old;
    bigger.count = pool.count;
    core::HandlePoolDestroy(pool);
    pool = bigger;
    return true;
}

// Allocates, growing by doubling when full. Null handle only when out of memory.
template <typename T>
core::Handle<T> HandleAllocGrow(core::HandlePool<T>& pool, const T& value = T{})
{
    if (pool.freeHead == core::HANDLE_POOL_END)
    {
        const u32 grown = pool.capacity < 16 ? 16 : pool.capacity * 2;
        if (!HandlePoolGrow(pool, grown))
        {
            return core::Handle<T>{};
        }
    }
    return core::HandleAlloc(pool, value);
}

// Makes sure the next `count` allocations cannot fail (walks at most `count` free-list entries), so a multi-row edit
// such as "node plus its sockets" never stops half-way. False when out of memory.
template <typename T>
bool HandlePoolReserveFree(core::HandlePool<T>& pool, u32 count)
{
    u32 free = 0;
    for (u32 slot = pool.freeHead; slot != core::HANDLE_POOL_END && free < count; slot = pool.nextFree[slot])
    {
        ++free;
    }
    if (free >= count)
    {
        return true;
    }
    const u32 doubled = pool.capacity < 16 ? 16 : pool.capacity * 2;
    const u32 needed = pool.capacity + (count - free);
    return HandlePoolGrow(pool, doubled > needed ? doubled : needed);
}

// In use -> retired: handles read as stale, the slot is kept. False for a stale handle.
template <typename T>
bool HandleRetire(core::HandlePool<T>& pool, core::Handle<T> handle)
{
    if (!core::HandleIsValid(pool, handle))
    {
        return false;
    }
    pool.inUse[handle.index] = 0;
    --pool.count;
    return true;
}

// Retired -> in use, same handle. The caller guarantees the slot is retired (not free); the generation check catches
// a handle from an older life of the slot.
template <typename T>
bool HandleRevive(core::HandlePool<T>& pool, core::Handle<T> handle)
{
    if (handle.index >= pool.capacity || pool.inUse[handle.index] != 0 ||
        pool.generations[handle.index] != handle.generation)
    {
        return false;
    }
    pool.inUse[handle.index] = 1;
    ++pool.count;
    return true;
}

// Retired -> free: bumps the generation so the handle stays stale forever, then frees the slot for reuse.
template <typename T>
bool HandleReleaseRetired(core::HandlePool<T>& pool, core::Handle<T> handle)
{
    if (handle.index >= pool.capacity || pool.inUse[handle.index] != 0 ||
        pool.generations[handle.index] != handle.generation)
    {
        return false;
    }
    const u32 next = pool.generations[handle.index] + 1;
    pool.generations[handle.index] = next == 0 ? 1 : next;
    pool.nextFree[handle.index] = pool.freeHead;
    pool.freeHead = handle.index;
    return true;
}
}  // namespace graph
