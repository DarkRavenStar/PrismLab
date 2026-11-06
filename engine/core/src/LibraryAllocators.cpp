// engine/core/src/LibraryAllocators.cpp
// Unsized blocks (a 16-byte header before the user pointer) and the library callback adaptors built on them.
// Layout (A = max(alignment, 16)):  [padding][UnsizedHeader][user bytes]
//                                   ^ raw                   ^ returned, aligned to A; raw = user - m_PrefixSize
#include <core/LibraryAllocators.h>

#include <cstring>

#include <core/Assert.h>

namespace
{
    struct UnsizedHeader
    {
        u64 m_Size;
        u32 m_PrefixSize;  // bytes from the raw block to the user pointer
        u32 m_Alignment;  // the parent allocation's alignment
    };
    static_assert(sizeof(UnsizedHeader) == 16);

    constexpr u64 UNSIZED_MINIMUM_ALIGNMENT = 16;

    u64 BlockAlignment(u64 alignment)
    {
        return alignment < UNSIZED_MINIMUM_ALIGNMENT ? UNSIZED_MINIMUM_ALIGNMENT : alignment;
    }

    UnsizedHeader* HeaderOf(void* memory)
    {
        return reinterpret_cast<UnsizedHeader*>(static_cast<u8*>(memory) - sizeof(UnsizedHeader));
    }

    const UnsizedHeader* HeaderOf(const void* memory)
    {
        return reinterpret_cast<const UnsizedHeader*>(static_cast<const u8*>(memory) - sizeof(UnsizedHeader));
    }

    core::Allocator AllocatorOf(void* user)
    {
        CORE_ASSERT_MESSAGE(user, "library callback without the LibraryAllocator user pointer");
        return static_cast<core::LibraryAllocator*>(user)->m_Allocator;
    }
}  // namespace

namespace core
{
    void* AllocateUnsized(Allocator allocator, u64 size, u64 alignment)
    {
        CORE_ASSERT(IsPowerOfTwo(alignment));
        const u64 blockAlignment = BlockAlignment(alignment);
        const u64 prefix = AlignUp(sizeof(UnsizedHeader), blockAlignment);
        if (size > ~0ull - prefix || prefix > 0xffffffffull)
        {
            return nullptr;
        }
        u8* raw = static_cast<u8*>(Allocate(allocator, prefix + size, blockAlignment));
        if (!raw)
        {
            return nullptr;
        }
        u8* user = raw + prefix;
        *HeaderOf(user) = UnsizedHeader{
            .m_Size = size,
            .m_PrefixSize = static_cast<u32>(prefix),
            .m_Alignment = static_cast<u32>(blockAlignment),
        };
        return user;
    }

    void FreeUnsized(Allocator allocator, void* memory)
    {
        if (!memory)
        {
            return;
        }
        const UnsizedHeader header = *HeaderOf(memory);
        Free(allocator, static_cast<u8*>(memory) - header.m_PrefixSize, header.m_PrefixSize + header.m_Size,
             header.m_Alignment);
    }

    void* ReallocateUnsized(Allocator allocator, void* memory, u64 newSize, u64 alignment)
    {
        if (!memory)
        {
            return AllocateUnsized(allocator, newSize, alignment);
        }
        if (newSize == 0)
        {
            FreeUnsized(allocator, memory);
            return nullptr;
        }
        UnsizedHeader* header = HeaderOf(memory);
        CORE_ASSERT_MESSAGE(header->m_Alignment == BlockAlignment(alignment), "realloc with another alignment");
        u8* raw = static_cast<u8*>(memory) - header->m_PrefixSize;
        if (newSize <= ~0ull - header->m_PrefixSize &&
            Resize(allocator, raw, header->m_PrefixSize + header->m_Size, header->m_PrefixSize + newSize,
                   header->m_Alignment))
        {
            header->m_Size = newSize;
            return memory;
        }
        void* moved = AllocateUnsized(allocator, newSize, alignment);
        if (!moved)
        {
            return nullptr;
        }
        std::memcpy(moved, memory, static_cast<size_t>(header->m_Size < newSize ? header->m_Size : newSize));
        FreeUnsized(allocator, memory);
        return moved;
    }

    u64 GetUnsizedAllocationSize(const void* memory)
    {
        return memory ? HeaderOf(memory)->m_Size : 0;
    }

    void* CgltfAllocate(void* user, size_t size)
    {
        return AllocateUnsized(AllocatorOf(user), size);
    }

    void CgltfFree(void* user, void* memory)
    {
        FreeUnsized(AllocatorOf(user), memory);
    }

    void* ImGuiAllocate(size_t size, void* user)
    {
        return AllocateUnsized(AllocatorOf(user), size);
    }

    void ImGuiFree(void* memory, void* user)
    {
        FreeUnsized(AllocatorOf(user), memory);
    }

    void* MinizAllocate(void* user, size_t itemCount, size_t itemSize)
    {
        if (itemSize && itemCount > ~static_cast<size_t>(0) / itemSize)
        {
            return nullptr;
        }
        return AllocateUnsized(AllocatorOf(user), static_cast<u64>(itemCount) * itemSize);
    }

    void MinizFree(void* user, void* memory)
    {
        FreeUnsized(AllocatorOf(user), memory);
    }

    void* MinizReallocate(void* user, void* memory, size_t itemCount, size_t itemSize)
    {
        if (itemSize && itemCount > ~static_cast<size_t>(0) / itemSize)
        {
            return nullptr;
        }
        return ReallocateUnsized(AllocatorOf(user), memory, static_cast<u64>(itemCount) * itemSize);
    }

    void* CallbackMalloc(void* user, size_t size)
    {
        return AllocateUnsized(AllocatorOf(user), size);
    }

    void* CallbackAlignedMalloc(void* user, size_t size, size_t alignment)
    {
        return AllocateUnsized(AllocatorOf(user), size, alignment);
    }

    void* CallbackRealloc(void* user, void* memory, size_t size)
    {
        return ReallocateUnsized(AllocatorOf(user), memory, size);
    }

    void* CallbackAlignedRealloc(void* user, void* memory, size_t size, size_t alignment)
    {
        return ReallocateUnsized(AllocatorOf(user), memory, size, alignment);
    }

    void CallbackFree(void* user, void* memory)
    {
        FreeUnsized(AllocatorOf(user), memory);
    }
}  // namespace core
