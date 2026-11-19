// source/render/BufferGrowth.h
// One way to grow a GPU buffer that is refilled every time its table grows (vertices, materials, instance rows, cull records).
//
// The problem: a table grows a little each frame. Recreating the buffer at the exact size every time would recreate it every
// frame, so the new capacity has headroom: half as much again (`bytes + bytes / 2`). The arithmetic is in u64 integers: in
// u32 (or through a float) a 3 GiB request would wrap or lose precision, and the buffer would come out smaller than asked.
//
// Failure is a value, not a silent success: when the device cannot create the bigger buffer, the old buffer and its capacity
// stay as they were and GrowBuffer says FAILED, so the caller skips the upload instead of copying into nothing.
//
//     u32 capacity = 0;
//     BufferHandle vertices;
//     const BufferGrowth growth = GrowBuffer(device, vertices, capacity, vertexBytes, BUFFER_USAGE_VERTEX, "Vertices");
//     if (growth == BufferGrowth::FAILED) { ...skip this table's upload... }
//     if (growth == BufferGrowth::RECREATED) { ...the new buffer holds nothing: upload every row... }
#pragma once

#include <algorithm>

#include <core/BasicTypes.h>

#include "Device.h"

namespace render
{
    constexpr u32 MIN_GROWN_BUFFER_BYTES = 256;  // SDL GPU does not accept empty buffers
    constexpr u64 MAX_GROWN_BUFFER_BYTES = 0xffffffffu;  // BufferDesc::m_Size is a u32

    enum class BufferGrowth : u8
    {
        KEPT,  // the buffer was big enough; its contents are kept
        RECREATED,  // a new, bigger buffer: it holds no data yet
        FAILED,  // too big, or the device could not create it: the old buffer and capacity are unchanged
    };

    // The capacity GrowBuffer asks for when `bytes` do not fit: at least MIN_GROWN_BUFFER_BYTES, `bytes` plus half, and never
    // above MAX_GROWN_BUFFER_BYTES (but at least `bytes`, so a request above the maximum is seen and refused by the caller).
    // Inline and device-free, so the host-only tests check it.
    inline u64 ComputeGrownCapacity(u64 bytes)
    {
        const u64 grown = std::max<u64>(MIN_GROWN_BUFFER_BYTES, bytes + bytes / 2);
        return std::max(bytes, std::min(grown, MAX_GROWN_BUFFER_BYTES));
    }

    // Makes `handle` a buffer of at least `bytes` bytes; `capacityBytes` is its current size (0 for none).
    BufferGrowth GrowBuffer
    (
        Device& device,
        BufferHandle& handle,
        u32& capacityBytes,
        u64 bytes,
        u32 usage,
        const char* name
    );
}  // namespace render
