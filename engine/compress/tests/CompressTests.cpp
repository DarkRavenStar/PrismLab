// engine/compress/tests/CompressTests.cpp
// Round trips with and without a job system, the frame header, corrupt input, an allocator that counts, and the size effect on
// shader-like text (printed, not asserted).
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include <compress/Compress.h>
#include <core/TrackingAllocator.h>
#include <jobs/JobSystem.h>
#include <test/TestFramework.h>

using namespace compress;

namespace
{
// Text with the repetition of generated HLSL, long enough for many blocks.
std::vector<u8> MakeShaderLikeBytes(size_t size)
{
    std::string text;
    u32 counter = 0;
    while (text.size() < size)
    {
        text += "float4 value" + std::to_string(counter % 97) + " = prism_texture(" + std::to_string(counter % 4) +
                ", uv * float2(" + std::to_string(counter % 13) + ".0, 2.0)) * g_Params[" + std::to_string(counter % 31) + "];\n";
        ++counter;
    }
    text.resize(size);
    return std::vector<u8>(text.begin(), text.end());
}

std::vector<u8> MakeNoise(size_t size)
{
    std::vector<u8> bytes(size);
    u32 state = 12345;
    for (u8& byte : bytes)
    {
        state = state * 1664525u + 1013904223u;
        byte = static_cast<u8>(state >> 24);
    }
    return bytes;
}
}  // namespace

TEST_CASE(RoundTripWithoutJobs)
{
    for (const size_t size : { size_t(0), size_t(1), size_t(4095), size_t(4096), size_t(100000), size_t(1000000) })
    {
        const std::vector<u8> input = MakeShaderLikeBytes(size);
        std::vector<u8> packed;
        TEST_REQUIRE(Compress(input.data(), input.size(), { .m_BlockSize = 16384 }, packed) == Status::OK);
        TEST_CHECK(packed.size() <= CompressedSizeBound(size, 16384));
        u64 recorded = 0;
        TEST_REQUIRE(GetDecompressedSize(packed.data(), packed.size(), recorded) == Status::OK);
        TEST_CHECK(recorded == size);
        std::vector<u8> restored;
        TEST_REQUIRE(Decompress(packed.data(), packed.size(), {}, restored) == Status::OK);
        TEST_CHECK(restored == input);
    }
}

TEST_CASE(JobsGiveTheSameFrameAndTheSameBytes)
{
    jobs::JobSystem jobSystem({ .m_WorkerThreadCount = 3 });
    const std::vector<u8> input = MakeShaderLikeBytes(3'000'000);
    std::vector<u8> serial;
    std::vector<u8> parallel;
    TEST_REQUIRE(Compress(input.data(), input.size(), { .m_BlockSize = 65536 }, serial) == Status::OK);
    TEST_REQUIRE(Compress(input.data(), input.size(), { .m_BlockSize = 65536, .m_Jobs = &jobSystem }, parallel) == Status::OK);
    TEST_CHECK(serial == parallel);  // blocks are independent: the frame does not depend on the schedule
    std::vector<u8> restored;
    TEST_REQUIRE(Decompress(parallel.data(), parallel.size(), { .m_Jobs = &jobSystem }, restored) == Status::OK);
    TEST_CHECK(restored == input);
}

TEST_CASE(IncompressibleDataStillRoundTrips)
{
    const std::vector<u8> noise = MakeNoise(300000);
    std::vector<u8> packed;
    TEST_REQUIRE(Compress(noise.data(), noise.size(), { .m_Level = 1 }, packed) == Status::OK);
    std::vector<u8> restored;
    TEST_REQUIRE(Decompress(packed.data(), packed.size(), {}, restored) == Status::OK);
    TEST_CHECK(restored == noise);
}

TEST_CASE(BadFramesAreRejectedWithoutCrashing)
{
    const std::vector<u8> input = MakeShaderLikeBytes(100000);
    std::vector<u8> packed;
    TEST_REQUIRE(Compress(input.data(), input.size(), { .m_BlockSize = 8192 }, packed) == Status::OK);
    std::vector<u8> out;
    u64 size = 0;
    const u8 garbage[8] = { 1, 2, 3, 4, 5, 6, 7, 8 };
    TEST_CHECK(Decompress(garbage, sizeof garbage, {}, out) == Status::NOT_A_FRAME);
    TEST_CHECK(GetDecompressedSize(nullptr, 0, size) == Status::NOT_A_FRAME);
    // Truncated: the table says more bytes than the frame holds.
    TEST_CHECK(Decompress(packed.data(), packed.size() - 5, {}, out) == Status::CORRUPT);
    // A flipped byte inside a block: zstd reports it (its blocks carry checksums only when asked; a size or format error shows up).
    std::vector<u8> damaged = packed;
    for (size_t i = packed.size() / 2; i < packed.size() / 2 + 64; ++i)
    {
        damaged[i] ^= 0xFFu;
    }
    std::vector<u8> decoded;
    const Status status = Decompress(damaged.data(), damaged.size(), {}, decoded);
    TEST_CHECK(status == Status::CORRUPT || decoded != input);  // never the original bytes
    // A header that lies about the block count.
    std::vector<u8> lying = packed;
    lying[16] ^= 1u;
    TEST_CHECK(Decompress(lying.data(), lying.size(), {}, out) == Status::CORRUPT);
}

TEST_CASE(ZstdAllocatesThroughThePassedAllocator)
{
    core::AllocationTracker tracker{ .m_Parent = core::HeapAllocator(), .m_GuardSize = 16 };
    const core::Allocator allocator = core::TrackingAllocator(tracker);
    const std::vector<u8> input = MakeShaderLikeBytes(200000);
    std::vector<u8> packed;
    TEST_REQUIRE(Compress(input.data(), input.size(), { .m_Allocator = allocator }, packed) == Status::OK);
    core::AllocationStats stats = core::GetAllocationStats(tracker);
    TEST_CHECK(stats.m_AllocationCount > 0);  // the compression context came from our allocator
    TEST_CHECK(stats.m_LiveCount == 0);  // and was given back
    std::vector<u8> restored;
    TEST_REQUIRE(Decompress(packed.data(), packed.size(), { .m_Allocator = allocator }, restored) == Status::OK);
    stats = core::GetAllocationStats(tracker);
    TEST_CHECK(restored == input && stats.m_LiveCount == 0 && core::CheckGuards(tracker) == 0);
}

// Not a pass/fail measure: what the cache saves on generated shader-like text and on noise (the worst case).
TEST_CASE(ReportsCompressionRatio)
{
    const std::vector<u8> text = MakeShaderLikeBytes(1'000'000);
    std::vector<u8> packed;
    TEST_REQUIRE(Compress(text.data(), text.size(), {}, packed) == Status::OK);
    std::printf("zstd %s level %d: shader-like text %zu -> %zu bytes (%.1fx)\n", ZstdVersionString(), DEFAULT_LEVEL, text.size(), packed.size(), static_cast<double>(text.size()) / static_cast<double>(packed.size()));
    TEST_CHECK(packed.size() * 4 < text.size());
}
