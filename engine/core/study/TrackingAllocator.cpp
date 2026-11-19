// engine/core/TrackingAllocator.cpp
// Tracking wrapper: header + guards around each block, an intrusive live list, counters.
// Block layout from the parent (alignment A = max(requested, 16)):
//   [padding][front guard][TrackingHeader][user bytes ... size][back guard]
//   ^ raw                                 ^ returned pointer (aligned to A)
// The prefix (padding + guard + header) is AlignUp(sizeof(TrackingHeader) + guard, A), so Free can find the raw
// pointer again from the sized-free arguments alone.
#include <core/study/TrackingAllocator.h>

#include <cstring>

#include <core/Assert.h>
#include <core/Log.h>

namespace core
{
    struct TrackingHeader
    {
        TrackingHeader* m_Previous;
        TrackingHeader* m_Next;
        u64 m_Size;
        u64 m_Alignment;
        u64 m_Serial;
        u64 m_Padding;  // keeps the header a multiple of 16 bytes
    };
}  // namespace core

namespace
{
    constexpr u64 TRACKING_MINIMUM_ALIGNMENT = 16;
    static_assert(sizeof(core::TrackingHeader) % TRACKING_MINIMUM_ALIGNMENT == 0);

    struct LockGuard
    {
        explicit LockGuard(core::AllocationTracker& tracker)
            : m_Tracker(tracker)
        {
            if (m_Tracker.m_IsThreadSafe)
            {
                while (m_Tracker.m_IsLocked.exchange(true, std::memory_order_acquire))
                {
                }
            }
        }
        ~LockGuard()
        {
            if (m_Tracker.m_IsThreadSafe)
            {
                m_Tracker.m_IsLocked.store(false, std::memory_order_release);
            }
        }
        LockGuard(const LockGuard&) = delete;
        LockGuard& operator=(const LockGuard&) = delete;

        core::AllocationTracker& m_Tracker;
    };

    u64 BlockAlignment(u64 alignment)
    {
        return alignment < TRACKING_MINIMUM_ALIGNMENT ? TRACKING_MINIMUM_ALIGNMENT : alignment;
    }

    u64 PrefixSize(const core::AllocationTracker& tracker, u64 alignment)
    {
        return core::AlignUp(sizeof(core::TrackingHeader) + tracker.m_GuardSize, BlockAlignment(alignment));
    }

    u64 RawSize(const core::AllocationTracker& tracker, u64 size, u64 alignment)
    {
        return PrefixSize(tracker, alignment) + size + tracker.m_GuardSize;
    }

    core::TrackingHeader* HeaderOf(void* memory)
    {
        return reinterpret_cast<core::TrackingHeader*>(static_cast<u8*>(memory) - sizeof(core::TrackingHeader));
    }

    void WriteGuards(const core::AllocationTracker& tracker, u8* user, u64 size)
    {
        if (tracker.m_GuardSize)
        {
            std::memset(user - sizeof(core::TrackingHeader) - tracker.m_GuardSize, core::TRACKING_GUARD_BYTE,
                        tracker.m_GuardSize);
            std::memset(user + size, core::TRACKING_GUARD_BYTE, tracker.m_GuardSize);
        }
    }

    bool AreGuardsIntact(const core::AllocationTracker& tracker, const u8* user, u64 size)
    {
        const u8* front = user - sizeof(core::TrackingHeader) - tracker.m_GuardSize;
        const u8* back = user + size;
        for (u32 i = 0; i < tracker.m_GuardSize; ++i)
        {
            if (front[i] != core::TRACKING_GUARD_BYTE || back[i] != core::TRACKING_GUARD_BYTE)
            {
                return false;
            }
        }
        return true;
    }

    void Unlink(core::AllocationTracker& tracker, core::TrackingHeader* header)
    {
        if (header->m_Previous)
        {
            header->m_Previous->m_Next = header->m_Next;
        }
        else
        {
            tracker.m_LiveList = header->m_Next;
        }
        if (header->m_Next)
        {
            header->m_Next->m_Previous = header->m_Previous;
        }
    }

    void* TrackingAllocate(void* context, u64 size, u64 alignment)
    {
        core::AllocationTracker& tracker = *static_cast<core::AllocationTracker*>(context);
        u8* raw = static_cast<u8*>(
            core::Allocate(tracker.m_Parent, RawSize(tracker, size, alignment), BlockAlignment(alignment)));
        LockGuard lock(tracker);
        if (!raw)
        {
            ++tracker.m_Stats.m_FailedCount;
            return nullptr;
        }
        u8* user = raw + PrefixSize(tracker, alignment);
        core::TrackingHeader* header = HeaderOf(user);
        *header = core::TrackingHeader{
            .m_Previous = nullptr,
            .m_Next = tracker.m_LiveList,
            .m_Size = size,
            .m_Alignment = alignment,
            .m_Serial = tracker.m_NextSerial++,
            .m_Padding = 0,
        };
        if (tracker.m_LiveList)
        {
            tracker.m_LiveList->m_Previous = header;
        }
        tracker.m_LiveList = header;
        WriteGuards(tracker, user, size);
        core::AllocationStats& stats = tracker.m_Stats;
        ++stats.m_AllocationCount;
        ++stats.m_LiveCount;
        stats.m_LiveBytes += size;
        stats.m_TotalBytes += size;
        if (stats.m_LiveBytes > stats.m_PeakBytes)
        {
            stats.m_PeakBytes = stats.m_LiveBytes;
        }
        return user;
    }

    bool TrackingResize(void* context, void* memory, u64 oldSize, u64 newSize, u64 alignment)
    {
        core::AllocationTracker& tracker = *static_cast<core::AllocationTracker*>(context);
        u8* user = static_cast<u8*>(memory);
        u8* raw = user - PrefixSize(tracker, alignment);
        if (!core::Resize(tracker.m_Parent, raw, RawSize(tracker, oldSize, alignment), RawSize(tracker, newSize, alignment),
                          BlockAlignment(alignment)))
        {
            return false;
        }
        LockGuard lock(tracker);
        core::TrackingHeader* header = HeaderOf(user);
        CORE_ASSERT(header->m_Size == oldSize);
        header->m_Size = newSize;
        if (tracker.m_GuardSize)
        {
            std::memset(user + newSize, core::TRACKING_GUARD_BYTE, tracker.m_GuardSize);
        }
        core::AllocationStats& stats = tracker.m_Stats;
        ++stats.m_ResizeCount;
        stats.m_LiveBytes = stats.m_LiveBytes - oldSize + newSize;
        if (newSize > oldSize)
        {
            stats.m_TotalBytes += newSize - oldSize;
        }
        if (stats.m_LiveBytes > stats.m_PeakBytes)
        {
            stats.m_PeakBytes = stats.m_LiveBytes;
        }
        return true;
    }

    void TrackingFree(void* context, void* memory, u64 size, u64 alignment)
    {
        core::AllocationTracker& tracker = *static_cast<core::AllocationTracker*>(context);
        u8* user = static_cast<u8*>(memory);
        {
            LockGuard lock(tracker);
            core::TrackingHeader* header = HeaderOf(user);
            CORE_ASSERT_MESSAGE(header->m_Size == size, "Free with a different size than the allocation");
            CORE_ASSERT_MESSAGE(header->m_Alignment == alignment, "Free with a different alignment than the allocation");
            if (!AreGuardsIntact(tracker, user, header->m_Size))
            {
                ++tracker.m_Stats.m_GuardFailureCount;
                CORE_LOG_ERROR("%s: guard bytes of allocation #%llu (%llu bytes) were overwritten", tracker.m_Name,
                               static_cast<unsigned long long>(header->m_Serial),
                               static_cast<unsigned long long>(header->m_Size));
            }
            Unlink(tracker, header);
            ++tracker.m_Stats.m_FreeCount;
            --tracker.m_Stats.m_LiveCount;
            tracker.m_Stats.m_LiveBytes -= header->m_Size;
        }
        core::Free(tracker.m_Parent, user - PrefixSize(tracker, alignment), RawSize(tracker, size, alignment),
                   BlockAlignment(alignment));
    }

    constexpr core::AllocatorFunctions TRACKING_FUNCTIONS = {
        .m_Allocate = TrackingAllocate,
        .m_Resize = TrackingResize,
        .m_Free = TrackingFree,
    };
}  // namespace

namespace core
{
    Allocator TrackingAllocator(AllocationTracker& tracker)
    {
        CORE_ASSERT_MESSAGE(IsValid(tracker.m_Parent), "AllocationTracker needs a parent allocator");
        return Allocator{ .m_Context = &tracker, .m_Functions = &TRACKING_FUNCTIONS };
    }

    AllocationStats GetAllocationStats(const AllocationTracker& tracker)
    {
        return tracker.m_Stats;
    }

    u64 ReportLeaks(AllocationTracker& tracker, bool shouldLog)
    {
        LockGuard lock(tracker);
        u64 count = 0;
        for (const TrackingHeader* header = tracker.m_LiveList; header; header = header->m_Next)
        {
            if (shouldLog)
            {
                CORE_LOG_WARNING("%s: leak #%llu, %llu bytes, alignment %llu", tracker.m_Name,
                                 static_cast<unsigned long long>(header->m_Serial),
                                 static_cast<unsigned long long>(header->m_Size),
                                 static_cast<unsigned long long>(header->m_Alignment));
            }
            ++count;
        }
        return count;
    }

    u64 CheckGuards(AllocationTracker& tracker)
    {
        LockGuard lock(tracker);
        u64 broken = 0;
        for (TrackingHeader* header = tracker.m_LiveList; header; header = header->m_Next)
        {
            const u8* user = reinterpret_cast<const u8*>(header) + sizeof(TrackingHeader);
            if (!AreGuardsIntact(tracker, user, header->m_Size))
            {
                ++broken;
            }
        }
        tracker.m_Stats.m_GuardFailureCount += broken;
        return broken;
    }

    void ResetAllocationTracker(AllocationTracker& tracker)
    {
        LockGuard lock(tracker);
        tracker.m_LiveList = nullptr;
        tracker.m_Stats = AllocationStats{};
    }
}  // namespace core
