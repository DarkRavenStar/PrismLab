// engine/core/tests/SlotTableTests.cpp
// SlotTable: allocation order, generations, the retired state, growth, and a random run checked against a model.
#include <vector>

#include "doctest/doctest.h"

#include "core/SlotTable.h"
#include "core/study/TrackingAllocator.h"

using namespace core;

namespace
{
struct SlotHandle
{
    u32 m_Slot = 0;
    u32 m_Generation = 0;
};

SlotHandle Allocate(SlotTable& table)
{
    const u32 slot = AllocateSlot(table);
    return { .m_Slot = slot, .m_Generation = slot == SLOT_INDEX_NONE ? 0 : GetSlotGeneration(table, slot) };
}
}  // namespace

TEST_CASE("SlotTableHandsOutLowestSlotFirstAndReportsFull")
{
    SlotTable table = CreateSlotTable(3, HeapAllocator());
    REQUIRE(table.m_Rows != nullptr);
    CHECK(AllocateSlot(table) == 0);
    CHECK(AllocateSlot(table) == 1);
    CHECK(AllocateSlot(table) == 2);
    CHECK(AllocateSlot(table) == SLOT_INDEX_NONE);
    CHECK(table.m_Count == 3);
    DestroySlotTable(table);
    CHECK(table.m_Rows == nullptr);
}

TEST_CASE("SlotTableFreedSlotChangesGenerationAndIsReused")
{
    SlotTable table = CreateSlotTable(2, HeapAllocator());
    const SlotHandle first = Allocate(table);
    CHECK(IsSlotLive(table, first.m_Slot, first.m_Generation));
    CHECK(FreeSlot(table, first.m_Slot, first.m_Generation));
    CHECK(!IsSlotLive(table, first.m_Slot, first.m_Generation));
    CHECK(!FreeSlot(table, first.m_Slot, first.m_Generation));  // a second free of the stale handle is refused
    const SlotHandle second = Allocate(table);
    CHECK(second.m_Slot == first.m_Slot);  // the freed slot is first on the free list
    CHECK(second.m_Generation == first.m_Generation + 1);
    DestroySlotTable(table);
}

TEST_CASE("SlotTableGenerationSkipsZeroWhenItWraps")
{
    SlotTable table = CreateSlotTable(1, HeapAllocator());
    table.m_Rows[0].m_Generation = 0xffffffffu;
    const SlotHandle handle = Allocate(table);
    CHECK(FreeSlot(table, handle.m_Slot, handle.m_Generation));
    CHECK(GetSlotGeneration(table, 0) == 1);
    DestroySlotTable(table);
}

TEST_CASE("SlotTableRetireReviveAndRelease")
{
    SlotTable table = CreateSlotTable(2, HeapAllocator());
    const SlotHandle handle = Allocate(table);
    CHECK(RetireSlot(table, handle.m_Slot, handle.m_Generation));
    CHECK(!IsSlotLive(table, handle.m_Slot, handle.m_Generation));  // stale while retired
    CHECK(table.m_Count == 0);
    const SlotHandle other = Allocate(table);
    CHECK(other.m_Slot != handle.m_Slot);  // a retired slot is not handed out
    CHECK(!FreeSlot(table, handle.m_Slot, handle.m_Generation));  // only an in-use slot can be freed
    CHECK(ReviveSlot(table, handle.m_Slot, handle.m_Generation));  // the same handle is live again
    CHECK(IsSlotLive(table, handle.m_Slot, handle.m_Generation));
    CHECK(!ReviveSlot(table, handle.m_Slot, handle.m_Generation));  // not retired any more
    CHECK(RetireSlot(table, handle.m_Slot, handle.m_Generation));
    CHECK(ReleaseSlot(table, handle.m_Slot, handle.m_Generation));
    CHECK(!ReviveSlot(table, handle.m_Slot, handle.m_Generation));  // released: the old handle stays stale
    CHECK(!ReleaseSlot(table, handle.m_Slot, handle.m_Generation));
    CHECK(Allocate(table).m_Slot == handle.m_Slot);  // and the slot is free for reuse
    DestroySlotTable(table);
}

TEST_CASE("SlotTableGrowKeepsEveryHandleAndAddsFreeSlots")
{
    SlotTable table = CreateSlotTable(2, HeapAllocator());
    const SlotHandle a = Allocate(table);
    const SlotHandle b = Allocate(table);
    CHECK(AllocateSlot(table) == SLOT_INDEX_NONE);
    REQUIRE(GrowSlotTable(table, 5));
    CHECK(table.m_Capacity == 5);
    CHECK(IsSlotLive(table, a.m_Slot, a.m_Generation));
    CHECK(IsSlotLive(table, b.m_Slot, b.m_Generation));
    CHECK(AllocateSlot(table) == 2);  // the new slots, lowest first
    CHECK(AllocateSlot(table) == 3);
    CHECK(AllocateSlot(table) == 4);
    CHECK(AllocateSlot(table) == SLOT_INDEX_NONE);
    DestroySlotTable(table);
}

TEST_CASE("SlotTableRefusesWhatItCannotAddress")
{
    SlotTable table = CreateSlotTable(SLOT_MAXIMUM_CAPACITY + 1, HeapAllocator());
    CHECK(table.m_Rows == nullptr);
    CHECK(AllocateSlot(table) == SLOT_INDEX_NONE);
    CHECK(!IsSlotInUse(table, 0));
}

TEST_CASE("SlotTableTakesEveryByteFromItsAllocator")
{
    AllocationTracker tracker{ .m_Parent = HeapAllocator(), .m_Name = "slot table test" };
    SlotTable table = CreateSlotTable(8, TrackingAllocator(tracker));
    CHECK(GetAllocationStats(tracker).m_LiveBytes == 8 * sizeof(SlotRow));
    REQUIRE(GrowSlotTable(table, 20));
    CHECK(GetAllocationStats(tracker).m_LiveBytes == 20 * sizeof(SlotRow));  // the old rows were returned
    DestroySlotTable(table);
    CHECK(GetAllocationStats(tracker).m_LiveBytes == 0);
    CHECK(ReportLeaks(tracker, false) == 0);
}

// Property: against a model that remembers the state of every handle ever issued, the table agrees after every step of a
// long pseudo-random mix of allocate, free, retire, revive, release and grow.
TEST_CASE("SlotTableAgreesWithAModelOverARandomRun")
{
    enum class State : u8
    {
        FREE,
        IN_USE,
        RETIRED
    };
    struct Issued
    {
        SlotHandle m_Handle;
        State m_State = State::IN_USE;
    };
    SlotTable table = CreateSlotTable(4, HeapAllocator());
    std::vector<Issued> issued;
    u64 seed = 0x9e3779b97f4a7c15ull;
    const auto next = [&seed](u32 bound)
    {
        seed = seed * 6364136223846793005ull + 1442695040888963407ull;
        return static_cast<u32>((seed >> 33) % bound);
    };
    for (u32 step = 0; step < 1500; ++step)
    {
        const u32 action = next(6);
        if (action == 0)
        {
            const SlotHandle handle = Allocate(table);
            if (handle.m_Slot != SLOT_INDEX_NONE)
            {
                issued.push_back({ .m_Handle = handle, .m_State = State::IN_USE });
            }
            else
            {
                REQUIRE(GrowSlotTable(table, table.m_Capacity * 2));
            }
        }
        else if (!issued.empty())
        {
            Issued& entry = issued[next(static_cast<u32>(issued.size()))];
            const u32 slot = entry.m_Handle.m_Slot;
            const u32 generation = entry.m_Handle.m_Generation;
            if (action == 1)
            {
                CHECK(FreeSlot(table, slot, generation) == (entry.m_State == State::IN_USE));
                entry.m_State = entry.m_State == State::IN_USE ? State::FREE : entry.m_State;
            }
            else if (action == 2)
            {
                CHECK(RetireSlot(table, slot, generation) == (entry.m_State == State::IN_USE));
                entry.m_State = entry.m_State == State::IN_USE ? State::RETIRED : entry.m_State;
            }
            else if (action == 3)
            {
                CHECK(ReviveSlot(table, slot, generation) == (entry.m_State == State::RETIRED));
                entry.m_State = entry.m_State == State::RETIRED ? State::IN_USE : entry.m_State;
            }
            else if (action == 4)
            {
                CHECK(ReleaseSlot(table, slot, generation) == (entry.m_State == State::RETIRED));
                entry.m_State = entry.m_State == State::RETIRED ? State::FREE : entry.m_State;
            }
        }
        u32 inUseCount = 0;
        for (const Issued& entry : issued)
        {
            const bool isLive = IsSlotLive(table, entry.m_Handle.m_Slot, entry.m_Handle.m_Generation);
            CHECK(isLive == (entry.m_State == State::IN_USE));
            inUseCount += entry.m_State == State::IN_USE ? 1 : 0;
        }
        CHECK(table.m_Count == inUseCount);
    }
    DestroySlotTable(table);
}
