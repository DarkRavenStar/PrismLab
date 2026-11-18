// engine/compress/Compress.cpp
#include <compress/Compress.h>

#include <algorithm>
#include <cstdint>
#include <cstring>

#include <core/LibraryAllocators.h>

#define ZSTD_STATIC_LINKING_ONLY  // ZSTD_createCCtx_advanced and ZSTD_customMem
#include <zstd.h>

namespace compress
{
namespace
{
constexpr u64 HEADER_FIXED_SIZE = 4 + 8 + 4 + 4;  // magic, uncompressed size, block size, block count
constexpr u32 MAX_BLOCK_COUNT = 1u << 24;  // 4 TiB at the smallest block size: a sanity limit for corrupt headers

ZSTD_customMem MakeCustomMemory(core::LibraryAllocator& adaptor)
{
    return { .customAlloc = core::CallbackMalloc, .customFree = core::CallbackFree, .opaque = &adaptor };
}

void WriteU32(std::vector<u8>& out, size_t offset, u32 value)
{
    std::memcpy(out.data() + offset, &value, sizeof value);  // little endian hosts only: every supported target is
}

u32 ReadU32(const u8* bytes)
{
    u32 value = 0;
    std::memcpy(&value, bytes, sizeof value);
    return value;
}

u64 ReadU64(const u8* bytes)
{
    u64 value = 0;
    std::memcpy(&value, bytes, sizeof value);
    return value;
}

// Runs `body(begin, end)` over [0, count): on the job system as tasks of one block each, or here in order.
template <typename Body>
void ForEachBlock(jobs::JobSystem* jobSystem, u32 count, Body&& body)
{
    if (jobSystem != nullptr && count > 1)
    {
        jobSystem->ParallelFor("compress blocks", count, 1, [&](u32 begin, u32 end, u32) { body(begin, end); });
    }
    else
    {
        body(0, count);
    }
}

// What a valid frame header says, after CheckFrame has compared it with the frame.
struct FrameLayout
{
    u64 m_Size = 0;  // plain bytes
    u32 m_BlockSize = 0;
    u32 m_BlockCount = 0;
};

// Rounds up without the overflow of `(size + blockSize - 1) / blockSize`, which wrapped for a size near 2^64 and let a
// 20-byte frame with no blocks claim 2^64 - 1 bytes.
u64 BlockCountFor(u64 size, u32 blockSize)
{
    return size / blockSize + (size % blockSize != 0 ? 1 : 0);
}

// The header must describe exactly this many blocks of this size, the table must fit in the frame, and the plain size
// must be within the caller's maximum. Nothing is allocated here.
Status CheckFrame(const void* frame, u64 frameSize, const CompressOptions& options, FrameLayout& layout)
{
    if (const Status status = GetDecompressedSize(frame, frameSize, layout.m_Size); status != Status::OK)
    {
        return status;
    }
    const u8* bytes = static_cast<const u8*>(frame);
    layout.m_BlockSize = ReadU32(bytes + 12);
    layout.m_BlockCount = ReadU32(bytes + 16);
    if (layout.m_BlockSize < MIN_BLOCK_SIZE || layout.m_BlockCount > MAX_BLOCK_COUNT ||
        BlockCountFor(layout.m_Size, layout.m_BlockSize) != layout.m_BlockCount ||
        HEADER_FIXED_SIZE + static_cast<u64>(layout.m_BlockCount) * 4 > frameSize)
    {
        return Status::CORRUPT;
    }
    if (layout.m_Size > options.m_MaximumOutputBytes)
    {
        return Status::OUTPUT_TOO_LARGE;
    }
    return Status::OK;
}

// Decodes every block of a checked frame into `destination`, which holds layout.m_Size bytes.
Status DecodeBlocks(const u8* bytes, u64 frameSize, const FrameLayout& layout, const CompressOptions& options, u8* destination)
{
    const u32 blockCount = layout.m_BlockCount;
    const u32 blockSize = layout.m_BlockSize;
    const u64 size = layout.m_Size;
    std::vector<u64> blockOffsets(static_cast<size_t>(blockCount) + 1);
    blockOffsets[0] = HEADER_FIXED_SIZE + static_cast<u64>(blockCount) * 4;
    for (u32 block = 0; block < blockCount; ++block)
    {
        blockOffsets[block + 1] = blockOffsets[block] + ReadU32(bytes + HEADER_FIXED_SIZE + static_cast<size_t>(block) * 4);
    }
    if (blockOffsets[blockCount] != frameSize)
    {
        return Status::CORRUPT;
    }
    std::vector<u8> failed(blockCount, 0);
    core::LibraryAllocator adaptor{ .m_Allocator = options.m_Allocator };
    ForEachBlock
    (
        options.m_Jobs,
        blockCount,
        [&](u32 begin, u32 end)
        {
            ZSTD_DCtx* context = ZSTD_createDCtx_advanced(MakeCustomMemory(adaptor));
            for (u32 block = begin; block < end; ++block)
            {
                if (context == nullptr)
                {
                    failed[block] = 1;
                    continue;
                }
                const u64 offset = static_cast<u64>(block) * blockSize;
                const u64 length = std::min<u64>(blockSize, size - offset);
                const size_t written = ZSTD_decompressDCtx(context, destination + offset, static_cast<size_t>(length), bytes + blockOffsets[block], static_cast<size_t>(blockOffsets[block + 1] - blockOffsets[block]));
                failed[block] = (ZSTD_isError(written) || written != length) ? 1 : 0;
            }
            ZSTD_freeDCtx(context);
        }
    );
    if (std::find(failed.begin(), failed.end(), 1) != failed.end())
    {
        return Status::CORRUPT;
    }
    return Status::OK;
}
}  // namespace

const char* StatusName(Status status)
{
    switch (status)
    {
        case Status::OK:
            return "ok";
        case Status::OUT_OF_MEMORY:
            return "out of memory";
        case Status::NOT_A_FRAME:
            return "not a compressed frame";
        case Status::CORRUPT:
            return "corrupt frame";
        case Status::OUTPUT_TOO_LARGE:
            return "output larger than the caller allows";
    }
    return "?";
}

const char* ZstdVersionString()
{
    return ZSTD_versionString();
}

u64 CompressedSizeBound(u64 size, u32 blockSize)
{
    blockSize = std::max(blockSize, MIN_BLOCK_SIZE);
    const u64 blockCount = BlockCountFor(size, blockSize);
    return HEADER_FIXED_SIZE + blockCount * 4 + blockCount * ZSTD_compressBound(blockSize);
}

Status Compress(const void* data, u64 size, const CompressOptions& options, std::vector<u8>& out)
{
    const u32 blockSize = std::max(options.m_BlockSize, MIN_BLOCK_SIZE);
    const u64 blockCount64 = BlockCountFor(size, blockSize);
    if (blockCount64 > MAX_BLOCK_COUNT)
    {
        return Status::CORRUPT;  // would not be readable back; pick a larger block size
    }
    const u32 blockCount = static_cast<u32>(blockCount64);
    const i32 level = std::clamp(options.m_Level, ZSTD_minCLevel(), ZSTD_maxCLevel());
    std::vector<std::vector<u8>> blocks(blockCount);
    std::vector<u8> failed(blockCount, 0);
    core::LibraryAllocator adaptor{ .m_Allocator = options.m_Allocator };
    const u8* input = static_cast<const u8*>(data);
    ForEachBlock
    (
        options.m_Jobs,
        blockCount,
        [&](u32 begin, u32 end)
        {
            // One context per task chunk, reused for every block of the chunk.
            ZSTD_CCtx* context = ZSTD_createCCtx_advanced(MakeCustomMemory(adaptor));
            for (u32 block = begin; block < end; ++block)
            {
                const u64 offset = static_cast<u64>(block) * blockSize;
                const u64 length = std::min<u64>(blockSize, size - offset);
                blocks[block].resize(ZSTD_compressBound(static_cast<size_t>(length)));
                if (context == nullptr)
                {
                    failed[block] = 1;
                    continue;
                }
                const size_t written = ZSTD_compressCCtx(context, blocks[block].data(), blocks[block].size(), input + offset, static_cast<size_t>(length), level);
                if (ZSTD_isError(written))
                {
                    failed[block] = 1;
                    continue;
                }
                blocks[block].resize(written);
            }
            ZSTD_freeCCtx(context);
        }
    );
    if (std::find(failed.begin(), failed.end(), 1) != failed.end())
    {
        return Status::OUT_OF_MEMORY;
    }
    u64 total = HEADER_FIXED_SIZE + static_cast<u64>(blockCount) * 4;
    for (const std::vector<u8>& block : blocks)
    {
        total += block.size();
    }
    out.assign(static_cast<size_t>(total), 0);
    WriteU32(out, 0, FRAME_MAGIC);
    std::memcpy(out.data() + 4, &size, sizeof size);
    WriteU32(out, 12, blockSize);
    WriteU32(out, 16, blockCount);
    size_t cursor = HEADER_FIXED_SIZE + static_cast<size_t>(blockCount) * 4;
    for (u32 block = 0; block < blockCount; ++block)
    {
        WriteU32(out, HEADER_FIXED_SIZE + static_cast<size_t>(block) * 4, static_cast<u32>(blocks[block].size()));
        std::memcpy(out.data() + cursor, blocks[block].data(), blocks[block].size());
        cursor += blocks[block].size();
    }
    return Status::OK;
}

Status GetDecompressedSize(const void* frame, u64 frameSize, u64& size)
{
    const u8* bytes = static_cast<const u8*>(frame);
    if (frame == nullptr || frameSize < HEADER_FIXED_SIZE || ReadU32(bytes) != FRAME_MAGIC)
    {
        return Status::NOT_A_FRAME;
    }
    size = ReadU64(bytes + 4);
    return Status::OK;
}

Status Decompress(const void* frame, u64 frameSize, const CompressOptions& options, std::vector<u8>& out)
{
    out.clear();
    FrameLayout layout;
    if (const Status status = CheckFrame(frame, frameSize, options, layout); status != Status::OK)
    {
        return status;
    }
    if (layout.m_Size > out.max_size())
    {
        return Status::OUT_OF_MEMORY;  // a 32-bit host and a raised maximum
    }
    out.resize(static_cast<size_t>(layout.m_Size));
    const Status status = DecodeBlocks(static_cast<const u8*>(frame), frameSize, layout, options, out.data());
    if (status != Status::OK)
    {
        out.clear();
    }
    return status;
}

Status Decompress(const void* frame, u64 frameSize, const CompressOptions& options, core::Array<u8>& out)
{
    core::Clear(out);
    FrameLayout layout;
    if (const Status status = CheckFrame(frame, frameSize, options, layout); status != Status::OK)
    {
        return status;
    }
    if (layout.m_Size > SIZE_MAX || !core::Reserve(out, layout.m_Size))
    {
        return Status::OUT_OF_MEMORY;
    }
    out.m_Count = layout.m_Size;  // DecodeBlocks writes every byte, so there is no fill pass
    const Status status = DecodeBlocks(static_cast<const u8*>(frame), frameSize, layout, options, out.m_Items);
    if (status != Status::OK)
    {
        core::Clear(out);
    }
    return status;
}
}  // namespace compress
