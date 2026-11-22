// engine/core/Allocator.cpp
// HeapAllocator (mimalloc when built with it), CrtHeapAllocator, PageAllocator, Reallocate, CopyString and the virtual
// memory calls they share.
#include "core/Allocator.h"

#include <cstddef>
#include <cstdlib>
#include <cstring>

#include "core/Assert.h"
#include "core/BinnedHeap.h"
#include "core/Log.h"
#include "core/StdAllocator.h"
#include "core/VirtualMemory.h"

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <malloc.h>
#else
#include <sys/mman.h>
#include <unistd.h>
#endif

#if defined(CORE_HAS_MIMALLOC) && CORE_HAS_MIMALLOC
#include "mimalloc.h"
#endif

namespace
{
    // ---- C runtime heap: malloc for the common alignments, the platform's aligned allocation above them. The sized free
    // says which of the two made the block, so no header is needed.

    // What plain malloc guarantees here. core::MALLOC_ALIGNMENT (16) is what callers may ask for without thinking, but
    // 32-bit MSVC malloc gives 8, so anything above this takes the aligned path instead of trusting malloc.
    constexpr u64 CRT_MALLOC_ALIGNMENT = alignof(std::max_align_t);

    void* CrtHeapAllocate(void* context, u64 size, u64 alignment)
    {
        MARK_UNUSED(context);
        CORE_ASSERT(core::IsPowerOfTwo(alignment));
        if (size > core::MAX_ALLOCATION_BYTES)
        {
            return nullptr;  // would be truncated to a short block below
        }
        const size_t bytes = static_cast<size_t>(size ? size : 1);
        if (alignment <= CRT_MALLOC_ALIGNMENT)
        {
            return std::malloc(bytes);
        }
#if defined(_WIN32)
        return _aligned_malloc(bytes, static_cast<size_t>(alignment));
#else
        void* memory = nullptr;
        return posix_memalign(&memory, static_cast<size_t>(alignment), bytes) == 0 ? memory : nullptr;
#endif
    }

    void* CrtHeapAllocateZeroed(void* context, u64 size, u64 alignment)
    {
        CORE_ASSERT(core::IsPowerOfTwo(alignment));
        if (size > core::MAX_ALLOCATION_BYTES)
        {
            return nullptr;
        }
        if (alignment <= CRT_MALLOC_ALIGNMENT)
        {
            // calloc takes fresh pages from the operating system for a large block and skips the clear.
            return std::calloc(1, static_cast<size_t>(size ? size : 1));
        }
        // No portable aligned calloc: take the aligned block and clear it.
        void* memory = CrtHeapAllocate(context, size, alignment);
        if (memory)
        {
            std::memset(memory, 0, static_cast<size_t>(size ? size : 1));
        }
        return memory;
    }

    bool CrtHeapResize(void* context, void* memory, u64 oldSize, u64 newSize, u64 alignment)
    {
        MARK_UNUSED(context);
        MARK_UNUSED(memory);
        MARK_UNUSED(alignment);
        // Shrinking keeps the block (free ignores the size); growing in place is not portable, so callers copy.
        return newSize <= oldSize;
    }

    void CrtHeapFree(void* context, void* memory, u64 size, u64 alignment)
    {
        MARK_UNUSED(context);
        MARK_UNUSED(size);
        if (alignment <= CRT_MALLOC_ALIGNMENT)
        {
            std::free(memory);
            return;
        }
#if defined(_WIN32)
        _aligned_free(memory);
#else
        std::free(memory);
#endif
    }

    constexpr core::AllocatorFunctions CRT_HEAP_FUNCTIONS = {
        .m_Allocate = CrtHeapAllocate,
        .m_Resize = CrtHeapResize,
        .m_Free = CrtHeapFree,
        .m_AllocateZeroed = CrtHeapAllocateZeroed,
    };

#if defined(CORE_HAS_MIMALLOC) && CORE_HAS_MIMALLOC
#if defined(__ANDROID__)
    // mimalloc counts NUMA nodes with a raw access() system call wherever SYS_access exists (x86_64, not arm64), and
    // Android's seccomp filter for apps kills the process for that call (SIGSYS, system call 21) on the first allocation.
    // Giving the node count explicitly skips the probe. This runs at library load, before any allocation.
    constexpr long ANDROID_NUMA_NODE_COUNT = 1;
    [[maybe_unused]] const bool IS_ANDROID_NUMA_NODE_COUNT_SET = []
    {
        mi_option_set(mi_option_use_numa_nodes, ANDROID_NUMA_NODE_COUNT);
        return true;
    }();
#endif

    // ---- mimalloc: thread-safe with per-thread heaps; aligned and sized calls map one to one onto the interface.

    void* MimallocAllocate(void* context, u64 size, u64 alignment)
    {
        MARK_UNUSED(context);
        CORE_ASSERT(core::IsPowerOfTwo(alignment));
        if (size > core::MAX_ALLOCATION_BYTES)
        {
            return nullptr;
        }
        return mi_malloc_aligned(static_cast<size_t>(size ? size : 1), static_cast<size_t>(alignment));
    }

    void* MimallocAllocateZeroed(void* context, u64 size, u64 alignment)
    {
        MARK_UNUSED(context);
        CORE_ASSERT(core::IsPowerOfTwo(alignment));
        // Knows that fresh OS pages are zero, so a huge block is neither touched nor committed here.
        if (size > core::MAX_ALLOCATION_BYTES)
        {
            return nullptr;
        }
        return mi_zalloc_aligned(static_cast<size_t>(size ? size : 1), static_cast<size_t>(alignment));
    }

    bool MimallocResize(void* context, void* memory, u64 oldSize, u64 newSize, u64 alignment)
    {
        MARK_UNUSED(context);
        MARK_UNUSED(alignment);
        if (newSize <= oldSize)
        {
            return true;  // the block keeps its size class; mi_free_size_aligned accepts the smaller size
        }
        // Grows only within the block's size class (mi_expand never moves); otherwise the caller copies.
        return mi_expand(memory, static_cast<size_t>(newSize)) != nullptr;
    }

    void MimallocFree(void* context, void* memory, u64 size, u64 alignment)
    {
        MARK_UNUSED(context);
        mi_free_size_aligned(memory, static_cast<size_t>(size), static_cast<size_t>(alignment));
    }

    constexpr core::AllocatorFunctions MIMALLOC_FUNCTIONS = {
        .m_Allocate = MimallocAllocate,
        .m_Resize = MimallocResize,
        .m_Free = MimallocFree,
        .m_AllocateZeroed = MimallocAllocateZeroed,
    };
#endif

    // What HeapAllocator is: PRISMLAB_HEAP (engine/core/CMakeLists.txt) defines CORE_HEAP_BINNED or CORE_HEAP_CRT;
    // otherwise mimalloc when it is built in, else the C runtime heap.
#if defined(CORE_HEAP_BINNED) && CORE_HEAP_BINNED
    constexpr const char* HEAP_NAME = "binned";
#elif defined(CORE_HAS_MIMALLOC) && CORE_HAS_MIMALLOC && !(defined(CORE_HEAP_CRT) && CORE_HEAP_CRT)
    constexpr const core::AllocatorFunctions* HEAP_FUNCTIONS = &MIMALLOC_FUNCTIONS;
    constexpr const char* HEAP_NAME = "mimalloc";
#else
    constexpr const core::AllocatorFunctions* HEAP_FUNCTIONS = &CRT_HEAP_FUNCTIONS;
    constexpr const char* HEAP_NAME = "crt";
#endif

    // ---- Pages: reserve and commit in one call.

    void* PageAllocate(void* context, u64 size, u64 alignment)
    {
        MARK_UNUSED(context);
        const u64 pageSize = core::GetPageSize();
        if (alignment > pageSize)
        {
            return nullptr;  // would need over-reservation; no caller needs more than a page
        }
        const u64 bytes = core::AlignUp(size ? size : 1, pageSize);
        void* memory = core::ReserveVirtualMemory(bytes);
        if (memory && !core::CommitVirtualMemory(memory, bytes))
        {
            core::ReleaseVirtualMemory(memory, bytes);
            return nullptr;
        }
        return memory;
    }

    bool PageResize(void* context, void* memory, u64 oldSize, u64 newSize, u64 alignment)
    {
        MARK_UNUSED(context);
        MARK_UNUSED(memory);
        MARK_UNUSED(alignment);
        const u64 pageSize = core::GetPageSize();
        // Only an unchanged page count may keep the block. Shrinking by whole pages must fail: PageFree unmaps the size
        // it is given (POSIX munmap), so a block that kept its old extent would leak the pages beyond the new size.
        // Growing past the mapped pages would need the next pages to be free, so that fails too and callers copy.
        return core::AlignUp(newSize ? newSize : 1, pageSize) == core::AlignUp(oldSize ? oldSize : 1, pageSize);
    }

    void PageFree(void* context, void* memory, u64 size, u64 alignment)
    {
        MARK_UNUSED(context);
        MARK_UNUSED(alignment);
        core::ReleaseVirtualMemory(memory, core::AlignUp(size ? size : 1, core::GetPageSize()));
    }

    constexpr core::AllocatorFunctions PAGE_FUNCTIONS = {
        .m_Allocate = PageAllocate,
        .m_Resize = PageResize,
        .m_Free = PageFree,
        .m_AllocateZeroed = PageAllocate,  // fresh pages from VirtualAlloc and mmap are zero already
    };
}  // namespace

namespace core
{
    const char* AllocatorModeName(AllocatorMode mode)
    {
        switch (mode)
        {
        case AllocatorMode::PASSED:
            return "passed";
        case AllocatorMode::GLOBAL:
            return "global";
        }
        return "?";
    }

    Allocator HeapAllocator()
    {
#if defined(CORE_HEAP_BINNED) && CORE_HEAP_BINNED
        return BinnedHeapAllocator(GetGlobalBinnedHeap());
#else
        return Allocator{ .m_Context = nullptr, .m_Functions = HEAP_FUNCTIONS };
#endif
    }

    Allocator CrtHeapAllocator()
    {
        return Allocator{ .m_Context = nullptr, .m_Functions = &CRT_HEAP_FUNCTIONS };
    }

    Allocator MimallocHeapAllocator()
    {
#if defined(CORE_HAS_MIMALLOC) && CORE_HAS_MIMALLOC
        return Allocator{ .m_Context = nullptr, .m_Functions = &MIMALLOC_FUNCTIONS };
#else
        return CrtHeapAllocator();
#endif
    }

    bool HasMimalloc()
    {
#if defined(CORE_HAS_MIMALLOC) && CORE_HAS_MIMALLOC
        return true;
#else
        return false;
#endif
    }

    const char* HeapAllocatorName()
    {
        return HEAP_NAME;
    }

    Allocator PageAllocator()
    {
        return Allocator{ .m_Context = nullptr, .m_Functions = &PAGE_FUNCTIONS };
    }

    u64 GetPageSize()
    {
        static const u64 pageSize = []
        {
#if defined(_WIN32)
            SYSTEM_INFO info;
            GetSystemInfo(&info);
            return static_cast<u64>(info.dwPageSize);
#else
            return static_cast<u64>(sysconf(_SC_PAGESIZE));
#endif
        }();
        return pageSize;
    }

    void* Reallocate(Allocator allocator, void* memory, u64 oldSize, u64 newSize, u64 alignment)
    {
        if (!memory)
        {
            return Allocate(allocator, newSize, alignment);
        }
        if (Resize(allocator, memory, oldSize, newSize, alignment))
        {
            return memory;
        }
        void* moved = Allocate(allocator, newSize, alignment);
        if (!moved)
        {
            return nullptr;
        }
        std::memcpy(moved, memory, static_cast<size_t>(oldSize < newSize ? oldSize : newSize));
        Free(allocator, memory, oldSize, alignment);
        return moved;
    }

    void ReportStdAllocatorOutOfMemory(u64 size)
    {
        CORE_LOG_ERROR("StdAllocator: out of memory for %llu bytes", static_cast<unsigned long long>(size));
        std::abort();
    }

    char* CopyString(Allocator allocator, const char* text, u64 length)
    {
        char* copy = static_cast<char*>(Allocate(allocator, length + 1, 1));
        if (copy)
        {
            std::memcpy(copy, text, static_cast<size_t>(length));
            copy[length] = '\0';
        }
        return copy;
    }

    void* ReserveVirtualMemory(u64 size)
    {
        const u64 bytes = AlignUp(size ? size : 1, GetPageSize());
#if defined(_WIN32)
        return VirtualAlloc(nullptr, static_cast<SIZE_T>(bytes), MEM_RESERVE, PAGE_NOACCESS);
#else
        void* memory = mmap(nullptr, static_cast<size_t>(bytes), PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        return memory == MAP_FAILED ? nullptr : memory;
#endif
    }

    bool CommitVirtualMemory(void* memory, u64 size)
    {
        const u64 bytes = AlignUp(size, GetPageSize());
#if defined(_WIN32)
        return VirtualAlloc(memory, static_cast<SIZE_T>(bytes), MEM_COMMIT, PAGE_READWRITE) != nullptr;
#else
        return mprotect(memory, static_cast<size_t>(bytes), PROT_READ | PROT_WRITE) == 0;
#endif
    }

    void DecommitVirtualMemory(void* memory, u64 size)
    {
        const u64 bytes = AlignUp(size, GetPageSize());
#if defined(_WIN32)
        VirtualFree(memory, static_cast<SIZE_T>(bytes), MEM_DECOMMIT);
#else
        madvise(memory, static_cast<size_t>(bytes), MADV_DONTNEED);
        mprotect(memory, static_cast<size_t>(bytes), PROT_NONE);
#endif
    }

    void ReleaseVirtualMemory(void* memory, u64 size)
    {
#if defined(_WIN32)
        MARK_UNUSED(size);
        VirtualFree(memory, 0, MEM_RELEASE);
#else
        munmap(memory, static_cast<size_t>(AlignUp(size ? size : 1, GetPageSize())));
#endif
    }
}  // namespace core
