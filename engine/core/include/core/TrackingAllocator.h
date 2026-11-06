// engine/core/include/core/TrackingAllocator.h
// AllocationTracker: wraps any Allocator and counts what goes through it (allocations, frees, live and peak bytes), keeps
// a list of live blocks for a leak report, and surrounds every block with guard bytes that are checked on free.
// USAGE:
//   core::AllocationTracker tracker{ .m_Parent = core::ArenaAllocator(arena), .m_GuardSize = 16 };
//   core::Allocator allocator = core::TrackingAllocator(tracker);
//   ... pass `allocator` down ...
//   const core::AllocationStats stats = core::GetAllocationStats(tracker);   // m_PeakBytes, m_AllocationCount, ...
//   core::ReportLeaks(tracker);                 // logs one line per live block, returns how many
//   core::CheckGuards(tracker);                 // scans every live block's guards, returns how many are broken
// Cost per block: a 48-byte header (rounded up to the block alignment) plus two guards. Set m_IsThreadSafe for a
// tracker shared by threads (a spin lock around the bookkeeping); the parent must then be thread-safe too.
#pragma once

#include <atomic>

#include <core/Allocator.h>
#include <core/BasicTypes.h>

namespace core
{
    constexpr u8 TRACKING_GUARD_BYTE = 0xFD;  // the value MSVC's debug heap uses for "no man's land"

    struct AllocationStats
    {
        u64 m_AllocationCount = 0;  // successful Allocate calls
        u64 m_FreeCount = 0;
        u64 m_ResizeCount = 0;  // successful in-place resizes
        u64 m_FailedCount = 0;  // Allocate calls the parent refused
        u64 m_LiveCount = 0;
        u64 m_LiveBytes = 0;  // requested bytes, without header and guards
        u64 m_PeakBytes = 0;
        u64 m_TotalBytes = 0;  // sum of every request
        u64 m_GuardFailureCount = 0;
    };

    struct TrackingHeader;

    struct AllocationTracker
    {
        Allocator m_Parent{};
        const char* m_Name = "tracker";  // in the leak report
        u32 m_GuardSize = 0;  // bytes before and after each block; 0 = no guards
        bool m_IsThreadSafe = false;
        AllocationStats m_Stats{};
        TrackingHeader* m_LiveList = nullptr;  // most recent first
        u64 m_NextSerial = 1;  // allocation number, in the leak report: break on it in a debugger
        std::atomic<bool> m_IsLocked{ false };
    };

    Allocator TrackingAllocator(AllocationTracker& tracker);

    AllocationStats GetAllocationStats(const AllocationTracker& tracker);

    // Logs a warning per live block (serial, size, alignment) when `shouldLog`; returns the number of live blocks.
    u64 ReportLeaks(AllocationTracker& tracker, bool shouldLog = true);

    // Scans the guards of every live block; returns how many blocks have a damaged guard (also added to the stats).
    u64 CheckGuards(AllocationTracker& tracker);

    // Forgets the live list and zeroes the stats; use after the parent was reset (an arena) so nothing is freed twice.
    void ResetAllocationTracker(AllocationTracker& tracker);
}  // namespace core
