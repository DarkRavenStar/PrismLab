// engine/core/include/core/MimallocHeap.h
// mimalloc heaps (mi_heap_t) under our Allocator interface, fitted to the scratch scheme of MemoryContext.h: a heap
// belongs to one thread or one job, allocates with real free and realloc (good for temporaries whose sizes are not
// known up front), and DestroyMimallocHeap releases every block at once, like an arena reset. mimalloc's global
// override is never used; HeapAllocator() is mimalloc's default heap through the same interface.
// USAGE:
//   core::MimallocScratchScope scratch;               // mi_heap_new now, mi_heap_destroy at the end of the scope
//   Decode(bytes, core::GetPersistentAllocator(memory), scratch.m_Allocator);
// Rules (mimalloc's): only the thread that created a heap allocates from it or destroys it; any thread may free a
// block. Without mimalloc in the build (HasMimalloc() false) the heap is empty and the scope falls back to the C
// runtime heap, whose blocks then must be freed by their owners (core::Array and StdAllocator containers do).
#pragma once

#include <core/Allocator.h>
#include <core/BasicTypes.h>

namespace core
{
    struct MimallocHeap
    {
        void* m_Heap = nullptr;  // mi_heap_t*; nullptr without mimalloc
    };

    MimallocHeap CreateMimallocHeap();
    // mi_heap_destroy: frees every block still in the heap without visiting them one by one.
    void DestroyMimallocHeap(MimallocHeap& heap);
    // The Allocator over one heap (invalid, m_Functions == nullptr, for an empty heap).
    Allocator MimallocLocalHeapAllocator(MimallocHeap& heap);

    // A per-job scratch heap (reference engine's Allocator.TempJob shape, scoped): created on construction, destroyed with all its
    // blocks at the end of the scope.
    struct MimallocScratchScope
    {
        MimallocScratchScope()
            : m_Heap(CreateMimallocHeap())
        {
            m_Allocator = m_Heap.m_Heap ? MimallocLocalHeapAllocator(m_Heap) : CrtHeapAllocator();
        }
        ~MimallocScratchScope()
        {
            DestroyMimallocHeap(m_Heap);
        }
        MimallocScratchScope(const MimallocScratchScope&) = delete;
        MimallocScratchScope& operator=(const MimallocScratchScope&) = delete;

        MimallocHeap m_Heap;
        Allocator m_Allocator{};
    };
}  // namespace core
