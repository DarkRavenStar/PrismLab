// Source/Render/BufferGrowth.cpp
// See BufferGrowth.h.
#include "BufferGrowth.h"

#include "Core/Log.h"

namespace render
{
    BufferGrowth GrowBuffer
    (
        Device& device,
        BufferHandle& handle,
        u32& capacityBytes,
        u64 bytes,
        u32 usage,
        const char* name
    )
    {
        if (capacityBytes >= bytes && core::FindHandlePoolItem(device.m_Buffers, handle) != nullptr)
        {
            return BufferGrowth::KEPT;
        }
        const u64 capacity = ComputeGrownCapacity(bytes);
        if (capacity > MAX_GROWN_BUFFER_BYTES)
        {
            CORE_LOG_ERROR("render: buffer '%s' would need %llu bytes, more than a buffer can hold", name, static_cast<unsigned long long>(bytes));
            return BufferGrowth::FAILED;
        }
        // The new buffer first: when it cannot be created, the old one (and the data in it) is still there.
        const BufferHandle grown =
            CreateBuffer(device, { .m_DebugName = name, .m_Size = static_cast<u32>(capacity), .m_Usage = usage });
        if (core::FindHandlePoolItem(device.m_Buffers, grown) == nullptr)
        {
            CORE_LOG_ERROR("render: buffer '%s' of %llu bytes could not be created", name, static_cast<unsigned long long>(capacity));
            return BufferGrowth::FAILED;
        }
        DestroyBuffer(device, handle);
        handle = grown;
        capacityBytes = static_cast<u32>(capacity);
        return BufferGrowth::RECREATED;
    }
}  // namespace render
