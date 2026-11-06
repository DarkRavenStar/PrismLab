// engine/core/include/core/BinnedHeap.h
// BinnedHeap: our own general-purpose heap, kept beside mimalloc to compare (core::HeapAllocator uses mimalloc unless
// the CMake option PRISMLAB_HEAP=binned picks this one). Small requests go to 40 size classes (16 to 32768 bytes, four
// classes per power of two), each carving blocks from 64 KiB spans taken from the OS; larger requests go straight to
// pages. The free list of a class threads through its free blocks. Because every Free passes its size (Allocator.h),
// the class is computed from the size: no block header, no pointer-to-span lookup.
// USAGE:
//   core::BinnedHeap heap;  core::InitBinnedHeap(heap);
//   core::Allocator general = core::BinnedHeapAllocator(heap);       // thread-safe (one spin lock per size class)
//   core::DestroyBinnedHeap(heap);                                   // returns every span to the OS
// Alignment: up to 16 bytes for every size; larger alignments (up to the page size) round the request up to a power of
// two, whose class blocks are naturally aligned. Spans are never returned before DestroyBinnedHeap.
#pragma once

#include <atomic>

#include <core/Allocator.h>
#include <core/BasicTypes.h>

namespace core
{
    constexpr u32 BINNED_HEAP_CLASS_COUNT = 40;
    constexpr u64 BINNED_HEAP_LARGEST_CLASS = 32768;  // larger requests go to PageAllocator
    constexpr u64 BINNED_HEAP_SPAN_SIZE = 64 * 1024;  // reference engine's binned heap uses the same OS page granularity

    struct BinnedHeapClass
    {
        void* m_FreeHead = nullptr;  // freed blocks; each stores the next one in its first bytes
        u8* m_SpanCursor = nullptr;  // next never-used block in the class's newest span
        u8* m_SpanEnd = nullptr;
        u64 m_BlockSize = 0;
        u64 m_UsedCount = 0;
        std::atomic<bool> m_IsLocked{ false };
    };

    struct BinnedHeap
    {
        BinnedHeapClass m_Classes[BINNED_HEAP_CLASS_COUNT]{};
        void** m_Spans = nullptr;  // every span, for DestroyBinnedHeap; grown under m_IsSpanListLocked
        u32 m_SpanCount = 0;
        u32 m_SpanCapacity = 0;
        std::atomic<u64> m_LargeBytes{ 0 };  // bytes currently in page-sized large blocks
        std::atomic<bool> m_IsSpanListLocked{ false };
    };

    void InitBinnedHeap(BinnedHeap& heap);
    void DestroyBinnedHeap(BinnedHeap& heap);
    Allocator BinnedHeapAllocator(BinnedHeap& heap);

    // Class index for a request (BINNED_HEAP_CLASS_COUNT when it goes to the large path); exposed for tests.
    u32 GetBinnedHeapClass(u64 size, u64 alignment);
    u64 GetBinnedHeapClassSize(u32 classIndex);

    // The process-wide instance HeapAllocator uses when PRISMLAB_HEAP=binned (created on first use, never destroyed,
    // like the C runtime heap).
    BinnedHeap& GetGlobalBinnedHeap();
}  // namespace core
