// engine/core/src/BinnedHeap.cpp
// Size classes, span carving, per-class spin locks and the large-block path of BinnedHeap.
// Class table: 16, 32, ..., 128 (eight steps of 16), then four classes per power of two up to 32768:
//   (2^k, 2^(k+1)] is split into 5/4, 6/4, 7/4 and 8/4 of 2^k. Every power of two from 16 to 32768 is a class.
#include <core/BinnedHeap.h>

#include <cstring>
#include <new>

#include <core/Assert.h>

namespace
{
    constexpr u64 SMALL_STEP = 16;  // class spacing up to SMALL_LIMIT, and the minimum alignment of every block
    constexpr u64 SMALL_LIMIT = 128;
    constexpr u32 SMALL_CLASS_COUNT = 8;  // SMALL_LIMIT / SMALL_STEP
    constexpr u32 CLASSES_PER_DOUBLING = 4;
    constexpr u32 SMALL_LIMIT_LOG2 = 7;  // log2(SMALL_LIMIT)
    constexpr u32 INITIAL_SPAN_CAPACITY = 64;

    u32 FloorLog2(u64 value)
    {
        u32 result = 0;
        while (value >>= 1)
        {
            ++result;
        }
        return result;
    }

    u64 RoundUpToPowerOfTwo(u64 value)
    {
        u64 result = 1;
        while (result < value)
        {
            result <<= 1;
        }
        return result;
    }

    struct SpinLock
    {
        explicit SpinLock(std::atomic<bool>& flag)
            : m_Flag(flag)
        {
            while (m_Flag.exchange(true, std::memory_order_acquire))
            {
                while (m_Flag.load(std::memory_order_relaxed))
                {
                }
            }
        }
        ~SpinLock()
        {
            m_Flag.store(false, std::memory_order_release);
        }
        SpinLock(const SpinLock&) = delete;
        SpinLock& operator=(const SpinLock&) = delete;

        std::atomic<bool>& m_Flag;
    };

    // Takes a new span for `sizeClass` and records it; false when the OS is out of memory.
    bool AddSpan(core::BinnedHeap& heap, core::BinnedHeapClass& sizeClass)
    {
        u8* span = static_cast<u8*>(core::Allocate(core::PageAllocator(), core::BINNED_HEAP_SPAN_SIZE, 1));
        if (!span)
        {
            return false;
        }
        {
            SpinLock lock(heap.m_IsSpanListLocked);
            if (heap.m_SpanCount == heap.m_SpanCapacity)
            {
                const u32 capacity = heap.m_SpanCapacity ? heap.m_SpanCapacity * 2 : INITIAL_SPAN_CAPACITY;
                void* spans = core::Reallocate(core::PageAllocator(), heap.m_Spans, sizeof(void*) * heap.m_SpanCapacity,
                                               sizeof(void*) * capacity, alignof(void*));
                if (!spans)
                {
                    core::Free(core::PageAllocator(), span, core::BINNED_HEAP_SPAN_SIZE, 1);
                    return false;
                }
                heap.m_Spans = static_cast<void**>(spans);
                heap.m_SpanCapacity = capacity;
            }
            heap.m_Spans[heap.m_SpanCount++] = span;
        }
        // Blocks are carved lazily: untouched pages of the span are never written.
        sizeClass.m_SpanCursor = span;
        sizeClass.m_SpanEnd = span + core::BINNED_HEAP_SPAN_SIZE - core::BINNED_HEAP_SPAN_SIZE % sizeClass.m_BlockSize;
        return true;
    }

    void* BinnedAllocate(void* context, u64 size, u64 alignment)
    {
        core::BinnedHeap& heap = *static_cast<core::BinnedHeap*>(context);
        const u32 classIndex = core::GetBinnedHeapClass(size, alignment);
        if (classIndex == core::BINNED_HEAP_CLASS_COUNT)
        {
            void* block = core::Allocate(core::PageAllocator(), size, alignment);
            if (block)
            {
                heap.m_LargeBytes.fetch_add(size, std::memory_order_relaxed);
            }
            return block;
        }
        core::BinnedHeapClass& sizeClass = heap.m_Classes[classIndex];
        SpinLock lock(sizeClass.m_IsLocked);
        void* block = sizeClass.m_FreeHead;
        if (block)
        {
            std::memcpy(&sizeClass.m_FreeHead, block, sizeof(void*));
        }
        else
        {
            if (sizeClass.m_SpanCursor == sizeClass.m_SpanEnd && !AddSpan(heap, sizeClass))
            {
                return nullptr;
            }
            block = sizeClass.m_SpanCursor;
            sizeClass.m_SpanCursor += sizeClass.m_BlockSize;
        }
        ++sizeClass.m_UsedCount;
        return block;
    }

    bool BinnedResize(void* context, void* memory, u64 oldSize, u64 newSize, u64 alignment)
    {
        MARK_UNUSED(context);
        const u32 oldClass = core::GetBinnedHeapClass(oldSize, alignment);
        const u32 newClass = core::GetBinnedHeapClass(newSize, alignment);
        if (oldClass != core::BINNED_HEAP_CLASS_COUNT || newClass != core::BINNED_HEAP_CLASS_COUNT)
        {
            return oldClass == newClass;  // same block size: nothing to do
        }
        return core::Resize(core::PageAllocator(), memory, oldSize, newSize, alignment);
    }

    void BinnedFree(void* context, void* memory, u64 size, u64 alignment)
    {
        core::BinnedHeap& heap = *static_cast<core::BinnedHeap*>(context);
        const u32 classIndex = core::GetBinnedHeapClass(size, alignment);
        if (classIndex == core::BINNED_HEAP_CLASS_COUNT)
        {
            core::Free(core::PageAllocator(), memory, size, alignment);
            heap.m_LargeBytes.fetch_sub(size, std::memory_order_relaxed);
            return;
        }
        core::BinnedHeapClass& sizeClass = heap.m_Classes[classIndex];
        SpinLock lock(sizeClass.m_IsLocked);
        CORE_ASSERT(sizeClass.m_UsedCount > 0);
        std::memcpy(memory, &sizeClass.m_FreeHead, sizeof(void*));
        sizeClass.m_FreeHead = memory;
        --sizeClass.m_UsedCount;
    }

    constexpr core::AllocatorFunctions BINNED_FUNCTIONS = {
        .m_Allocate = BinnedAllocate,
        .m_Resize = BinnedResize,
        .m_Free = BinnedFree,
    };
}  // namespace

namespace core
{
    u32 GetBinnedHeapClass(u64 size, u64 alignment)
    {
        CORE_ASSERT(IsPowerOfTwo(alignment));
        u64 request = size ? size : 1;
        if (alignment > SMALL_STEP)
        {
            // Power-of-two classes are naturally aligned inside page-aligned spans (Allocate refuses > page size).
            request = RoundUpToPowerOfTwo(request > alignment ? request : alignment);
        }
        if (request > BINNED_HEAP_LARGEST_CLASS || alignment > GetPageSize())
        {
            return BINNED_HEAP_CLASS_COUNT;
        }
        if (request <= SMALL_LIMIT)
        {
            return static_cast<u32>((request + SMALL_STEP - 1) / SMALL_STEP - 1);
        }
        const u64 last = request - 1;
        const u32 log2 = FloorLog2(last);  // last is in [2^log2, 2^(log2 + 1)), log2 >= SMALL_LIMIT_LOG2
        const u32 quarter = static_cast<u32>(last >> (log2 - 2)) - CLASSES_PER_DOUBLING;  // 0..3
        return SMALL_CLASS_COUNT + (log2 - SMALL_LIMIT_LOG2) * CLASSES_PER_DOUBLING + quarter;
    }

    u64 GetBinnedHeapClassSize(u32 classIndex)
    {
        CORE_ASSERT(classIndex < BINNED_HEAP_CLASS_COUNT);
        if (classIndex < SMALL_CLASS_COUNT)
        {
            return (classIndex + 1) * SMALL_STEP;
        }
        const u32 group = (classIndex - SMALL_CLASS_COUNT) / CLASSES_PER_DOUBLING;
        const u32 quarter = (classIndex - SMALL_CLASS_COUNT) % CLASSES_PER_DOUBLING;
        const u32 log2 = SMALL_LIMIT_LOG2 + group;
        return static_cast<u64>(CLASSES_PER_DOUBLING + quarter + 1) << (log2 - 2);
    }

    void InitBinnedHeap(BinnedHeap& heap)
    {
        for (u32 i = 0; i < BINNED_HEAP_CLASS_COUNT; ++i)
        {
            heap.m_Classes[i].m_BlockSize = GetBinnedHeapClassSize(i);
        }
    }

    void DestroyBinnedHeap(BinnedHeap& heap)
    {
        for (u32 i = 0; i < heap.m_SpanCount; ++i)
        {
            Free(PageAllocator(), heap.m_Spans[i], BINNED_HEAP_SPAN_SIZE, 1);
        }
        Free(PageAllocator(), heap.m_Spans, sizeof(void*) * heap.m_SpanCapacity, alignof(void*));
        heap.m_Spans = nullptr;
        heap.m_SpanCount = 0;
        heap.m_SpanCapacity = 0;
        for (BinnedHeapClass& sizeClass : heap.m_Classes)
        {
            sizeClass.m_FreeHead = nullptr;
            sizeClass.m_SpanCursor = nullptr;
            sizeClass.m_SpanEnd = nullptr;
            sizeClass.m_UsedCount = 0;
        }
    }

    Allocator BinnedHeapAllocator(BinnedHeap& heap)
    {
        return Allocator{ .m_Context = &heap, .m_Functions = &BINNED_FUNCTIONS };
    }

    BinnedHeap& GetGlobalBinnedHeap()
    {
        // Constructed in static storage on first use and never destroyed, so allocations made by other statics stay
        // valid until the process exits (the C runtime heap behaves the same).
        alignas(BinnedHeap) static unsigned char storage[sizeof(BinnedHeap)];
        static BinnedHeap* const heap = []
        {
            BinnedHeap* created = new (storage) BinnedHeap;
            InitBinnedHeap(*created);
            return created;
        }();
        return *heap;
    }
}  // namespace core
