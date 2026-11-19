// engine/core/SlotTable.h
// SlotTable: the one slot allocator behind every generational handle (HandlePool<T>, the graph tables, the scene).
// A slot is an index plus a generation; the generation changes every time the slot is released, so a copy of an old handle
// reads as stale. The table holds no items: the owner keeps its columns (any number, any type) indexed by the same slot.
// Plain data and free functions, so a debugger shows the rows as they are: { generation, next free slot or state }.
//
// States of one row (m_NextFreeOrState):
//   a slot index below SLOT_STATE_RETIRED   FREE: it is on the free list and holds the next free slot (or SLOT_INDEX_NONE)
//   SLOT_STATE_IN_USE                       IN USE: handles with the current generation are valid
//   SLOT_STATE_RETIRED                      RETIRED: handles read as stale, the slot is kept off the free list; ReviveSlot
//                                           brings it back with the same handle (undo), ReleaseSlot frees it for good
//
// USAGE:
//   core::SlotTable slots = core::CreateSlotTable(1024, allocator);       // m_Rows == nullptr when out of memory
//   u32 slot = core::AllocateSlot(slots);                                  // SLOT_INDEX_NONE when full
//   bool isLive = core::IsSlotLive(slots, slot, generation);
//   core::FreeSlot(slots, slot, generation);                               // in use -> free, generation + 1
//   core::GrowSlotTable(slots, 2048);                                      // the handles stay valid
//   core::DestroySlotTable(slots);
#pragma once

#include <core/Allocator.h>
#include <core/BasicTypes.h>

namespace core
{
    constexpr u32 SLOT_INDEX_NONE = 0xffffffffu;   // end of the free list, or "no slot"
    constexpr u32 SLOT_STATE_IN_USE = 0xfffffffeu;
    constexpr u32 SLOT_STATE_RETIRED = 0xfffffffdu;
    constexpr u32 SLOT_MAXIMUM_CAPACITY = SLOT_STATE_RETIRED;  // slot indices stay below the state values

    struct SlotRow
    {
        u32 m_Generation = 1;  // 1 or more; 0 is never issued, so a default handle (generation 0) is always null
        u32 m_NextFreeOrState = SLOT_INDEX_NONE;
    };

    struct SlotTable
    {
        SlotRow* m_Rows = nullptr;
        u32 m_Capacity = 0;
        u32 m_Count = 0;  // slots IN USE (retired slots are not counted)
        u32 m_FreeHead = SLOT_INDEX_NONE;
        Allocator m_Allocator{};  // where m_Rows came from and goes back to
    };

    // An empty table (m_Rows == nullptr, m_Capacity == 0) that behaves as full when the allocation fails or the capacity is
    // above SLOT_MAXIMUM_CAPACITY. The lowest slot is handed out first.
    SlotTable CreateSlotTable(u32 capacity, Allocator allocator);
    void DestroySlotTable(SlotTable& table);

    // Grows to `newCapacity` slots, keeping every row (and so every handle). The new slots go first on the free list, lowest
    // index first. False when out of memory (table unchanged).
    bool GrowSlotTable(SlotTable& table, u32 newCapacity);

    // FREE -> IN USE. SLOT_INDEX_NONE when no slot is free.
    u32 AllocateSlot(SlotTable& table);

    inline bool IsSlotInUse(const SlotTable& table, u32 slot)
    {
        return slot < table.m_Capacity && table.m_Rows[slot].m_NextFreeOrState == SLOT_STATE_IN_USE;
    }

    inline u32 GetSlotGeneration(const SlotTable& table, u32 slot)
    {
        return table.m_Rows[slot].m_Generation;
    }

    // True for a slot that is in use with exactly this generation.
    inline bool IsSlotLive(const SlotTable& table, u32 slot, u32 generation)
    {
        return IsSlotInUse(table, slot) && table.m_Rows[slot].m_Generation == generation;
    }

    // IN USE -> FREE with the generation bumped (it skips 0 when it wraps). False for a stale or null handle.
    bool FreeSlot(SlotTable& table, u32 slot, u32 generation);

    // IN USE -> RETIRED: the handle reads as stale but the slot is kept. False for a stale handle.
    bool RetireSlot(SlotTable& table, u32 slot, u32 generation);

    // RETIRED -> IN USE with the same handle. False when the slot is not retired or the generation is from another life.
    bool ReviveSlot(SlotTable& table, u32 slot, u32 generation);

    // RETIRED -> FREE with the generation bumped, so the handle stays stale for good. False when the slot is not retired or
    // the generation is from another life.
    bool ReleaseSlot(SlotTable& table, u32 slot, u32 generation);
}  // namespace core
