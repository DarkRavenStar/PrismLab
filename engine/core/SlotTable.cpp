// engine/core/SlotTable.cpp
// Slot allocation with generations: create, grow, allocate, free, retire, revive, release.
#include "core/SlotTable.h"

#include <cstring>

namespace
{
    // Generation after `generation`: the next one, skipping 0 (the null handle) when it wraps around.
    u32 NextGeneration(u32 generation)
    {
        const u32 next = generation + 1;
        return next == 0 ? 1 : next;
    }

    // Puts `slot` on the free list.
    void PushFree(core::SlotTable& table, u32 slot)
    {
        table.m_Rows[slot].m_NextFreeOrState = table.m_FreeHead;
        table.m_FreeHead = slot;
    }
}  // namespace

namespace core
{
    SlotTable CreateSlotTable(u32 capacity, Allocator allocator)
    {
        SlotTable table;
        if (capacity > SLOT_MAXIMUM_CAPACITY)
        {
            return table;
        }
        const u32 rowCount = capacity ? capacity : 1;  // always one row, so DestroySlotTable frees by the same count
        table.m_Rows = AllocateZeroedArray<SlotRow>(allocator, rowCount);
        if (!table.m_Rows)
        {
            return table;
        }
        table.m_Allocator = allocator;
        table.m_Capacity = capacity;
        for (u32 i = capacity; i > 0; --i)
        {
            table.m_Rows[i - 1] = SlotRow{ .m_Generation = 1, .m_NextFreeOrState = table.m_FreeHead };
            table.m_FreeHead = i - 1;
        }
        return table;
    }

    void DestroySlotTable(SlotTable& table)
    {
        if (table.m_Rows)
        {
            FreeArray(table.m_Allocator, table.m_Rows, table.m_Capacity ? table.m_Capacity : 1);
        }
        table = SlotTable{};
    }

    bool GrowSlotTable(SlotTable& table, u32 newCapacity)
    {
        if (newCapacity <= table.m_Capacity)
        {
            return true;
        }
        if (newCapacity > SLOT_MAXIMUM_CAPACITY)
        {
            return false;
        }
        SlotRow* rows = AllocateZeroedArray<SlotRow>(table.m_Allocator, newCapacity);
        if (!rows)
        {
            return false;
        }
        if (table.m_Capacity)
        {
            std::memcpy(rows, table.m_Rows, sizeof(SlotRow) * table.m_Capacity);
        }
        // New slots go first on the free list (lowest index first), then the old free list.
        for (u32 i = table.m_Capacity; i < newCapacity; ++i)
        {
            rows[i] = SlotRow{ .m_Generation = 1, .m_NextFreeOrState = i + 1 < newCapacity ? i + 1 : table.m_FreeHead };
        }
        FreeArray(table.m_Allocator, table.m_Rows, table.m_Capacity ? table.m_Capacity : 1);
        table.m_Rows = rows;
        table.m_FreeHead = table.m_Capacity;
        table.m_Capacity = newCapacity;
        return true;
    }

    u32 AllocateSlot(SlotTable& table)
    {
        const u32 slot = table.m_FreeHead;
        if (slot == SLOT_INDEX_NONE)
        {
            return SLOT_INDEX_NONE;
        }
        table.m_FreeHead = table.m_Rows[slot].m_NextFreeOrState;
        table.m_Rows[slot].m_NextFreeOrState = SLOT_STATE_IN_USE;
        ++table.m_Count;
        return slot;
    }

    bool FreeSlot(SlotTable& table, u32 slot, u32 generation)
    {
        if (!IsSlotLive(table, slot, generation))
        {
            return false;
        }
        table.m_Rows[slot].m_Generation = NextGeneration(generation);
        PushFree(table, slot);
        --table.m_Count;
        return true;
    }

    bool RetireSlot(SlotTable& table, u32 slot, u32 generation)
    {
        if (!IsSlotLive(table, slot, generation))
        {
            return false;
        }
        table.m_Rows[slot].m_NextFreeOrState = SLOT_STATE_RETIRED;
        --table.m_Count;
        return true;
    }

    bool ReviveSlot(SlotTable& table, u32 slot, u32 generation)
    {
        if (slot >= table.m_Capacity || table.m_Rows[slot].m_NextFreeOrState != SLOT_STATE_RETIRED ||
            table.m_Rows[slot].m_Generation != generation)
        {
            return false;
        }
        table.m_Rows[slot].m_NextFreeOrState = SLOT_STATE_IN_USE;
        ++table.m_Count;
        return true;
    }

    bool ReleaseSlot(SlotTable& table, u32 slot, u32 generation)
    {
        if (slot >= table.m_Capacity || table.m_Rows[slot].m_NextFreeOrState != SLOT_STATE_RETIRED ||
            table.m_Rows[slot].m_Generation != generation)
        {
            return false;
        }
        table.m_Rows[slot].m_Generation = NextGeneration(generation);
        PushFree(table, slot);
        return true;
    }
}  // namespace core
