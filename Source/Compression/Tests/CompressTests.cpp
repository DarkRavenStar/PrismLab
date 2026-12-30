// Source/Compression/Tests/CompressTests.cpp
// Round trips with and without a job system, the frame header, corrupt input, an allocator that counts, and the size effect on
// shader-like text (printed, not asserted).

#include <cstdio>
#include <cstring>
#include <limits>
#include <string>
#include <vector>

#include "doctest/doctest.h"

#include "Compression/Compress.h"
#include "Core/Array.h"
#include "Core/TrackingAllocator.h"
#include "Jobs/JobSystem.h"

namespace c = compress;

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
				", uv * float2(" + std::to_string(counter % 13) + ".0, 2.0)) * g_Params[" + std::to_string(counter % 31) +
				"];\n";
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

	void* RefuseAllocate(void*, u64, u64)
	{
		return nullptr;
	}

	bool RefuseResize(void*, void*, u64, u64, u64)
	{
		return false;
	}

	void IgnoreFree(void*, void*, u64, u64) {}

	const core::AllocatorFunctions REFUSING_FUNCTIONS =
	{
		.m_Allocate = RefuseAllocate,
		.m_Resize = RefuseResize,
		.m_Free = IgnoreFree,
	};

	// An allocator that serves a number of allocations from the heap and then none: memory running out part way.
	struct AllocationBudget
	{
		u32 m_AllocationsLeft = 0;
	};

	void* AllocateWithinBudget(void* context, u64 size, u64 alignment)
	{
		AllocationBudget& budget = *static_cast<AllocationBudget*>(context);

		if (budget.m_AllocationsLeft == 0)
		{
			return nullptr;
		}

		--budget.m_AllocationsLeft;

		return core::Allocate(core::HeapAllocator(), size, alignment);
	}

	void FreeToHeap(void*, void* memory, u64 size, u64 alignment)
	{
		core::Free(core::HeapAllocator(), memory, size, alignment);
	}

	const core::AllocatorFunctions BUDGET_FUNCTIONS =
	{
		.m_Allocate = AllocateWithinBudget,
		.m_Resize = RefuseResize,
		.m_Free = FreeToHeap,
	};

	core::Allocator BudgetAllocator(AllocationBudget& budget)
	{
		return core::Allocator{ .m_Context = &budget, .m_Functions = &BUDGET_FUNCTIONS };
	}

	// A frame of one block as large as the whole plain size, built by hand: the 20-byte header, the one table entry and no
	// block bytes.
	std::vector<u8> MakeFrameWithoutBlockBytes(u64 size, u32 blockSize, u32 recordedBlockBytes)
	{
		constexpr u32 ONE_BLOCK = 1;
		std::vector<u8> frame(24, 0);
		const u32 magic = c::FRAME_MAGIC;
		std::memcpy(frame.data(), &magic, sizeof magic);
		std::memcpy(frame.data() + 4, &size, sizeof size);
		std::memcpy(frame.data() + 12, &blockSize, sizeof blockSize);
		std::memcpy(frame.data() + 16, &ONE_BLOCK, sizeof ONE_BLOCK);
		std::memcpy(frame.data() + 20, &recordedBlockBytes, sizeof recordedBlockBytes);

		return frame;
	}
} // namespace

TEST_CASE("RoundTripWithoutJobs")
{
	for (const size_t size : { size_t(0), size_t(1), size_t(4095), size_t(4096), size_t(100000), size_t(1000000) })
	{
		const std::vector<u8> input = MakeShaderLikeBytes(size);
		std::vector<u8> packed;
		REQUIRE(c::Compress(input.data(), input.size(), { .m_BlockSize = 16384 }, packed) == c::Status::OK);

		CHECK(packed.size() <= c::CompressedSizeBound(size, 16384));
		u64 recorded = 0;
		REQUIRE(c::FindDecompressedSize(packed.data(), packed.size(), recorded) == c::Status::OK);
		CHECK(recorded == size);
		std::vector<u8> restored;
		REQUIRE(c::Decompress(packed.data(), packed.size(), {}, restored) == c::Status::OK);
		CHECK(restored == input);
	}
}

TEST_CASE("SizeBoundSaturatesInsteadOfWrapping")
{
	const u64 hugeSize = std::numeric_limits<u64>::max();
	CHECK(c::CompressedSizeBound(hugeSize, 4096) == std::numeric_limits<u64>::max());
	CHECK(c::CompressedSizeBound(hugeSize, c::MAX_BLOCK_SIZE) > hugeSize / 2);
	CHECK(c::CompressedSizeBound(0, 4096) < 64);
}

TEST_CASE("JobsGiveTheSameFrameAndTheSameBytes")
{
	jobs::JobSystem jobSystem({ .m_WorkerThreadCount = 3 });
	const std::vector<u8> input = MakeShaderLikeBytes(3'000'000);
	std::vector<u8> serial;
	std::vector<u8> parallel;
	REQUIRE(c::Compress(input.data(), input.size(), { .m_BlockSize = 65536 }, serial) == c::Status::OK);
	REQUIRE(c::Compress(input.data(), input.size(), { .m_BlockSize = 65536, .m_Jobs = &jobSystem }, parallel) == c::Status::OK);

	CHECK(serial == parallel); // blocks are independent: the frame does not depend on the schedule
	std::vector<u8> restored;
	REQUIRE(c::Decompress(parallel.data(), parallel.size(), { .m_Jobs = &jobSystem }, restored) == c::Status::OK);

	CHECK(restored == input);
}

TEST_CASE("IncompressibleDataStillRoundTrips")
{
	const std::vector<u8> noise = MakeNoise(300000);
	std::vector<u8> packed;
	REQUIRE(c::Compress(noise.data(), noise.size(), { .m_Level = 1 }, packed) == c::Status::OK);
	std::vector<u8> restored;
	REQUIRE(c::Decompress(packed.data(), packed.size(), {}, restored) == c::Status::OK);
	CHECK(restored == noise);
}

TEST_CASE("BadFramesAreRejectedWithoutCrashing")
{
	const std::vector<u8> input = MakeShaderLikeBytes(100000);
	std::vector<u8> packed;
	REQUIRE(c::Compress(input.data(), input.size(), { .m_BlockSize = 8192 }, packed) == c::Status::OK);
	std::vector<u8> out;
	u64 size = 0;
	const u8 garbage[8] = { 1, 2, 3, 4, 5, 6, 7, 8 };
	CHECK(c::Decompress(garbage, sizeof garbage, {}, out) == c::Status::NOT_A_FRAME);
	CHECK(c::FindDecompressedSize(nullptr, 0, size) == c::Status::NOT_A_FRAME);
	// Truncated: the table says more bytes than the frame holds.
	CHECK(c::Decompress(packed.data(), packed.size() - 5, {}, out) == c::Status::CORRUPT);
	// Flipped bytes inside a block: a size or format error shows up, and else the block's checksum differs.
	std::vector<u8> damaged = packed;

	for (size_t i = packed.size() / 2; i < packed.size() / 2 + 64; ++i)
	{
		damaged[i] ^= 0xFFu;
	}

	std::vector<u8> decoded;
	const c::Status status = c::Decompress(damaged.data(), damaged.size(), {}, decoded);
	CHECK((status == c::Status::CORRUPT && decoded.empty()));
	// A header that lies about the block count.
	std::vector<u8> lying = packed;
	lying[16] ^= 1u;
	CHECK(c::Decompress(lying.data(), lying.size(), {}, out) == c::Status::CORRUPT);
}

// Noise is stored as it is, so one changed byte decodes to the right length: only the checksum can tell.
TEST_CASE("ADamagedByteOfStoredDataIsCorrupt")
{
	const std::vector<u8> noise = MakeNoise(100000);
	std::vector<u8> packed;
	REQUIRE(c::Compress(noise.data(), noise.size(), {}, packed) == c::Status::OK);
	std::vector<u8> damaged = packed;
	damaged[damaged.size() / 2] ^= 0x01u;
	std::vector<u8> out;
	CHECK(c::Decompress(damaged.data(), damaged.size(), {}, out) == c::Status::CORRUPT);
	CHECK(out.empty());
}

// Damages the header and the block size table of a frame and checks that no damaged frame decodes to wrong bytes.
//
// The frame:
//   - It has a 20-byte header: magic, u64 plain size, u32 block size, u32 block count.
//   - A u32 table of the compressed block sizes follows the header.
//
// What is tried:
//   - Every field set to the values at its edges.
//   - Every bit of the header and the table flipped.
//   - Every truncation point of them.
//
// What Decompress checks:
//   - The magic and the block size range.
//   - That the size gives exactly the block count.
//   - That the table entries and the blocks fill the frame to its last byte.
//   - That each block records the plain size its place asks for.
//
// Expected:
//   - So every one of these frames that differs from the original is rejected.
//   - An unchanged one decodes to exactly the input.
//   - The output starts filled with a sentinel, so a rejection must also clear what the caller handed in.
//   - The cases are fixed, so a failure repeats.
TEST_CASE("MutatedHeaderAndTableNeverDecodeToWrongBytes")
{
	constexpr u32 BLOCK_COUNT = 4;
	constexpr size_t HEADER_BYTES = 20;
	constexpr size_t TABLE_BYTES = BLOCK_COUNT * sizeof(u32);
	constexpr size_t STRUCTURE_BYTES = HEADER_BYTES + TABLE_BYTES;
	constexpr size_t TRUNCATION_REACH_BYTES = 8; // truncations also cut into the first block
	constexpr size_t SENTINEL_BYTES = 64;
	constexpr u8 SENTINEL_VALUE = 0xA5;
	// Frames that always differ from the original: one per flipped bit, one per truncation length (0 up to the reach) and the
	// frame with its last byte cut. The edge values of the fields add more, except where one equals the original.
	constexpr size_t BIT_FLIP_FRAME_COUNT = STRUCTURE_BYTES * 8;
	constexpr size_t TRUNCATED_FRAME_COUNT = STRUCTURE_BYTES + TRUNCATION_REACH_BYTES + 1;
	constexpr size_t GUARANTEED_MUTATED_FRAME_COUNT = BIT_FLIP_FRAME_COUNT + TRUNCATED_FRAME_COUNT + 1;
	const std::vector<u8> input = MakeShaderLikeBytes(static_cast<size_t>(BLOCK_COUNT - 1) * c::MIN_BLOCK_SIZE + 100);
	std::vector<u8> packed;
	REQUIRE(c::Compress(input.data(), input.size(), { .m_BlockSize = c::MIN_BLOCK_SIZE }, packed) == c::Status::OK);
	REQUIRE(packed.size() > STRUCTURE_BYTES + TRUNCATION_REACH_BYTES);

	size_t mutatedFrameCount = 0;
	size_t rejectedFrameCount = 0;

	const auto checkFrame = [&](const std::vector<u8>& frame)
	{
		std::vector<u8> out(SENTINEL_BYTES, SENTINEL_VALUE);
		const c::Status status = c::Decompress(frame.data(), frame.size(), {}, out);

		if (frame == packed)
		{
			CHECK(status == c::Status::OK);
			CHECK(out == input);

			return;
		}

		++mutatedFrameCount;

		if (status == c::Status::OK)
		{
			// Accepted although the bytes differ: it must at least not decode to other bytes.
			CHECK(out == input);
		}
		else
		{
			++rejectedFrameCount;
			CHECK(out.empty()); // the sentinel is gone: the caller's data is cleared on every error return
		}
	};

	struct Field
	{
		size_t m_Offset;
		size_t m_Bytes;
	};

	std::vector<Field> fields =
	{
		{ 0, 4 },
		{ 4, 8 },
		{ 12, 4 },
		{ 16, 4 },
	};

	for (u32 entry = 0; entry < BLOCK_COUNT; ++entry)
	{
		fields.push_back({ HEADER_BYTES + entry * sizeof(u32), sizeof(u32) });
	}

	for (const Field& field : fields)
	{
		u64 original = 0;
		std::memcpy(&original, packed.data() + field.m_Offset, field.m_Bytes);
		const u64 largest = field.m_Bytes == 8 ? ~0ull : 0xFFFFFFFFull;
		const u64 values[] = { 0, 1, original - 1, original + 1, largest / 2, largest / 2 + 1, largest };

		for (const u64 value : values)
		{
			std::vector<u8> frame = packed;
			std::memcpy(frame.data() + field.m_Offset, &value, field.m_Bytes); // little endian host, like the format
			checkFrame(frame);
		}
	}

	for (size_t byte = 0; byte < STRUCTURE_BYTES; ++byte)
	{
		for (u32 bit = 0; bit < 8; ++bit)
		{
			std::vector<u8> frame = packed;
			frame[byte] ^= static_cast<u8>(1u << bit);
			checkFrame(frame);
		}
	}

	for (size_t length = 0; length <= STRUCTURE_BYTES + TRUNCATION_REACH_BYTES; ++length)
	{
		checkFrame(std::vector<u8>(packed.begin(), packed.begin() + static_cast<std::ptrdiff_t>(length)));
	}

	checkFrame(std::vector<u8>(packed.begin(), packed.end() - 1)); // the last block cut by one byte

	CHECK(mutatedFrameCount >= GUARANTEED_MUTATED_FRAME_COUNT);
	// Every byte of the header and the table is validated, so no mutated frame is accepted.
	CHECK(rejectedFrameCount == mutatedFrameCount);
}

// A 20-byte frame whose size field is all ones: a block-count check that wraps to 0 == 0 would pass, and the output
// vector would then be asked for 2^64 - 1 bytes (std::length_error from code that promises status values).
TEST_CASE("HeaderSizeThatWrapsTheBlockCountIsCorrupt")
{
	constexpr u64 ALL_ONES_SIZE = ~0ull;
	constexpr u32 SMALLEST_BLOCK = c::MIN_BLOCK_SIZE;
	constexpr u32 NO_BLOCKS = 0;
	u8 frame[20] = {};
	const u32 magic = c::FRAME_MAGIC;
	std::memcpy(frame, &magic, sizeof magic);
	std::memcpy(frame + 4, &ALL_ONES_SIZE, sizeof ALL_ONES_SIZE);
	std::memcpy(frame + 12, &SMALLEST_BLOCK, sizeof SMALLEST_BLOCK);
	std::memcpy(frame + 16, &NO_BLOCKS, sizeof NO_BLOCKS);
	std::vector<u8> out;
	CHECK(c::Decompress(frame, sizeof frame, {}, out) == c::Status::CORRUPT);
	CHECK(out.empty());
	core::Array<u8> array(core::HeapAllocator());
	CHECK(c::Decompress(frame, sizeof frame, {}, array) == c::Status::CORRUPT);
	CHECK(array.m_Count == 0);
}

// A request that only needs too many blocks is not a corrupt frame; the pointer is never read.
TEST_CASE("InputNeedingTooManyBlocksIsTooLargeNotCorrupt")
{
	constexpr u64 SIZE_FAR_ABOVE_THE_BLOCK_LIMIT = u64{ 1 } << 50;
	const u8 oneByte = 0;
	std::vector<u8> out;

	CHECK
	(
		c::Compress(&oneByte, SIZE_FAR_ABOVE_THE_BLOCK_LIMIT, { .m_BlockSize = c::MIN_BLOCK_SIZE }, out) ==
		c::Status::INPUT_TOO_LARGE
	);

	CHECK(std::strcmp(c::StatusName(c::Status::INPUT_TOO_LARGE), "corrupt frame") != 0);
}

// A block above MAX_BLOCK_SIZE could compress to more bytes than the u32 size table holds.
TEST_CASE("HugeBlockSizeIsLowered")
{
	constexpr u32 BLOCK_SIZE_OFFSET = 12; // magic, then the u64 plain size
	const std::vector<u8> input = MakeNoise(100);
	std::vector<u8> packed;
	REQUIRE(c::Compress(input.data(), input.size(), { .m_BlockSize = 0xffffffffu }, packed) == c::Status::OK);

	u32 blockSize = 0;
	std::memcpy(&blockSize, packed.data() + BLOCK_SIZE_OFFSET, sizeof(blockSize));
	CHECK(blockSize == c::MAX_BLOCK_SIZE);
	std::vector<u8> restored;
	REQUIRE(c::Decompress(packed.data(), packed.size(), {}, restored) == c::Status::OK);
	CHECK(restored == input);
}

// A consistent frame that records more bytes than the caller allows is refused before anything is allocated.
TEST_CASE("OutputAboveTheCallersMaximumIsRefused")
{
	constexpr u64 SMALL_MAXIMUM = 1000;
	const std::vector<u8> input = MakeShaderLikeBytes(100000);
	std::vector<u8> packed;
	REQUIRE(c::Compress(input.data(), input.size(), {}, packed) == c::Status::OK);
	std::vector<u8> out;
	CHECK
	(
		c::Decompress(packed.data(), packed.size(), { .m_MaximumOutputBytes = SMALL_MAXIMUM }, out) ==
		c::Status::OUTPUT_TOO_LARGE
	);

	CHECK(out.empty());
	CHECK(c::Decompress(packed.data(), packed.size(), { .m_MaximumOutputBytes = input.size() }, out) == c::Status::OK);

	CHECK(out == input);
}

// The core::Array form allocates the output through the array's allocator, so out of memory is a status, not a throw.
TEST_CASE("DecompressIntoAnArrayReportsOutOfMemory")
{
	const std::vector<u8> input = MakeShaderLikeBytes(100000);
	std::vector<u8> packed;
	REQUIRE(c::Compress(input.data(), input.size(), {}, packed) == c::Status::OK);
	core::Array<u8> refused(core::Allocator
	{
		.m_Context = nullptr,
		.m_Functions = &REFUSING_FUNCTIONS,
	});

	CHECK(c::Decompress(packed.data(), packed.size(), {}, refused) == c::Status::OUT_OF_MEMORY);
	CHECK(refused.m_Count == 0);
	core::Array<u8> restored(core::HeapAllocator());
	REQUIRE(c::Decompress(packed.data(), packed.size(), {}, restored) == c::Status::OK);
	CHECK((restored.m_Count == input.size() &&
		std::memcmp(restored.m_Items, input.data(), input.size()) == 0));
}

// A frame whose table or blocks do not match its length is refused before the output is allocated: the refusing array
// allocator would turn an attempt into OUT_OF_MEMORY.
TEST_CASE("AFrameWithMissingBlocksIsCorruptBeforeAnyAllocation")
{
	constexpr u32 LARGE = c::MAX_BLOCK_SIZE;
	const std::vector<u8> frames[] =
	{
		MakeFrameWithoutBlockBytes
		(
			LARGE,
			LARGE,
			100
		), // the table promises bytes the frame does not hold
		MakeFrameWithoutBlockBytes(LARGE, LARGE, 0), // an empty block is no zstd frame
		MakeFrameWithoutBlockBytes(LARGE, LARGE * 2u, 0), // a block size Compress never writes
	};

	for (const std::vector<u8>& frame : frames)
	{
		core::Array<u8> refused(core::Allocator
		{
			.m_Context = nullptr,
			.m_Functions = &REFUSING_FUNCTIONS,
		});

		CHECK(c::Decompress(frame.data(), frame.size(), {}, refused) == c::Status::CORRUPT);
		CHECK(refused.m_Capacity == 0);
	}
}

// The block buffers come from the passed allocator on the calling thread, so refusing any of them is a status.
TEST_CASE("CompressReportsOutOfMemory")
{
	const std::vector<u8> noise = MakeNoise(4u << 20);
	const c::CompressOptions options = { .m_Level = 1, .m_BlockSize = 65536 };

	// The block buffer, the size table and the zstd context, in this order.
	for (u32 allocationCount = 0; allocationCount < 3; ++allocationCount)
	{
		AllocationBudget budget{ .m_AllocationsLeft = allocationCount };
		c::CompressOptions limited = options;
		limited.m_Allocator = BudgetAllocator(budget);
		std::vector<u8> packed;
		CHECK(c::Compress(noise.data(), noise.size(), limited, packed) == c::Status::OUT_OF_MEMORY);
	}

	core::AllocationTracker tracker{ .m_Parent = core::HeapAllocator() };
	c::CompressOptions tracked = options;
	tracked.m_Allocator = core::TrackingAllocator(tracker);
	std::vector<u8> packed;
	REQUIRE(c::Compress(noise.data(), noise.size(), tracked, packed) == c::Status::OK);
	// Noise does not shrink, so the block buffer alone is at least as large as the input.
	CHECK(core::GetAllocationStats(tracker).m_PeakBytes >= noise.size());
	CHECK(core::GetAllocationStats(tracker).m_LiveCount == 0);
}

TEST_CASE("DecompressReportsOutOfMemoryNotCorrupt")
{
	const std::vector<u8> input = MakeShaderLikeBytes(100000);
	std::vector<u8> packed;
	REQUIRE(c::Compress(input.data(), input.size(), {}, packed) == c::Status::OK);

	// The table of block offsets, then the zstd context.
	for (u32 allocationCount = 0; allocationCount < 2; ++allocationCount)
	{
		AllocationBudget budget{ .m_AllocationsLeft = allocationCount };
		core::Array<u8> restored(core::HeapAllocator());
		CHECK
		(
			c::Decompress(packed.data(), packed.size(), { .m_Allocator = BudgetAllocator(budget) }, restored) ==
			c::Status::OUT_OF_MEMORY
		);

		CHECK(restored.m_Count == 0);
	}
}

TEST_CASE("ZstdAllocatesThroughThePassedAllocator")
{
	core::AllocationTracker tracker{ .m_Parent = core::HeapAllocator(), .m_GuardSize = 16 };
	const core::Allocator allocator = core::TrackingAllocator(tracker);
	const std::vector<u8> input = MakeShaderLikeBytes(200000);
	std::vector<u8> packed;
	REQUIRE(c::Compress(input.data(), input.size(), { .m_Allocator = allocator }, packed) == c::Status::OK);

	core::AllocationStats stats = core::GetAllocationStats(tracker);
	CHECK(stats.m_AllocationCount > 0); // the compression context came from our allocator
	CHECK(stats.m_LiveCount == 0); // and was given back
	std::vector<u8> restored;
	REQUIRE(c::Decompress(packed.data(), packed.size(), { .m_Allocator = allocator }, restored) == c::Status::OK);

	stats = core::GetAllocationStats(tracker);
	CHECK((restored == input && stats.m_LiveCount == 0 && core::CheckGuards(tracker) == 0));
}

// Not a pass/fail measure: what the cache saves on generated shader-like text and on noise (the worst case).
TEST_CASE("ReportsCompressionRatio")
{
	const std::vector<u8> text = MakeShaderLikeBytes(1'000'000);
	std::vector<u8> packed;
	REQUIRE(c::Compress(text.data(), text.size(), {}, packed) == c::Status::OK);
	std::printf
	(
		"zstd %s level %d: shader-like text %zu -> %zu bytes (%.1fx)\n",
		c::ZstdVersionString(),
		c::DEFAULT_LEVEL,
		text.size(),
		packed.size(),
		static_cast<double>(text.size()) / static_cast<double>(packed.size())
	);

	CHECK(packed.size() * 4 < text.size());
}

TEST_CASE("BlockBoundariesAndPartialOverlap")
{
	constexpr size_t PREFIX_BYTES = 7;
	constexpr size_t BLOCK = c::MIN_BLOCK_SIZE;
	const size_t sizes[] =
	{
		BLOCK - 1,
		BLOCK,
		BLOCK + 1,
		2 * BLOCK,
		2 * BLOCK + 1,
	};

	for (const size_t size : sizes)
	{
		const std::vector<u8> input = MakeNoise(size);
		std::vector<u8> frame;
		REQUIRE(c::Compress(input.data(), input.size(), { .m_BlockSize = c::MIN_BLOCK_SIZE }, frame) == c::Status::OK);
		std::vector<u8> storage(PREFIX_BYTES, 0);
		storage.insert(storage.end(), frame.begin(), frame.end());
		REQUIRE(c::Decompress(storage.data() + PREFIX_BYTES, frame.size(), {}, storage) == c::Status::OK);
		CHECK(storage == input);

		core::Array<u8> array(core::HeapAllocator());
		REQUIRE(core::Reserve(array, PREFIX_BYTES + frame.size()));
		std::memcpy(array.m_Items + PREFIX_BYTES, frame.data(), frame.size());
		array.m_Count = PREFIX_BYTES + frame.size();
		REQUIRE(c::Decompress(array.m_Items + PREFIX_BYTES, frame.size(), {}, array) == c::Status::OK);
		REQUIRE(array.m_Count == input.size());
		CHECK(std::memcmp(array.m_Items, input.data(), input.size()) == 0);
	}
}

// Decompressing a frame into the buffer that holds it must not read freed memory when `out` grows.
TEST_CASE("DecompressIntoTheBufferHoldingTheFrameIsSafe")
{
	const std::vector<u8> input = MakeShaderLikeBytes(400000);
	std::vector<u8> packed;
	REQUIRE(c::Compress(input.data(), input.size(), {}, packed) == c::Status::OK);
	packed.shrink_to_fit();
	REQUIRE(packed.size() < input.size()); // so resizing to the plain size must reallocate
	REQUIRE(c::Decompress(packed.data(), packed.size(), {}, packed) == c::Status::OK);
	CHECK(packed == input);

	// the same through the allocator-backed array
	std::vector<u8> frame;
	REQUIRE(c::Compress(input.data(), input.size(), {}, frame) == c::Status::OK);
	core::Array<u8> array(core::HeapAllocator());
	REQUIRE(core::Reserve(array, frame.size()));
	std::memcpy(array.m_Items, frame.data(), frame.size());
	array.m_Count = frame.size();
	REQUIRE(c::Decompress(array.m_Items, array.m_Count, {}, array) == c::Status::OK);
	REQUIRE(array.m_Count == input.size());
	CHECK(std::memcmp(array.m_Items, input.data(), input.size()) == 0);
}

// Malformed in-place decompression must fail header validation before allocating a temporary copy,
// and a valid in-place decompression must route its temporary copy through CompressOptions::m_Allocator.
TEST_CASE("InPlaceDecompressValidatesBeforeCopyingAndUsesOptionsAllocator")
{
	core::AllocationTracker tracker{ .m_Parent = core::HeapAllocator(), .m_GuardSize = 16 };
	const c::CompressOptions tracked = { .m_Allocator = core::TrackingAllocator(tracker) };

	// Malformed frame inside `out`: CheckFrame fails before any allocator call, and `out` is cleared.
	std::vector<u8> garbage(128, u8{ 0x5au });
	CHECK(c::Decompress(garbage.data(), garbage.size(), tracked, garbage) == c::Status::NOT_A_FRAME);
	CHECK(garbage.empty());
	CHECK(core::GetAllocationStats(tracker).m_AllocationCount == 0);

	core::Array<u8> garbageArray(core::HeapAllocator());
	REQUIRE(core::Reserve(garbageArray, 128));
	std::memset(garbageArray.m_Items, 0x5a, 128);
	garbageArray.m_Count = 128;
	CHECK(c::Decompress(garbageArray.m_Items, garbageArray.m_Count, tracked, garbageArray) == c::Status::NOT_A_FRAME);

	CHECK(garbageArray.m_Count == 0);
	CHECK(core::GetAllocationStats(tracker).m_AllocationCount == 0);

	// Valid in-place frame with an OOM allocator: fails cleanly with OUT_OF_MEMORY instead of throwing.
	const std::vector<u8> input = MakeShaderLikeBytes(8192);
	std::vector<u8> packed;
	REQUIRE(c::Compress(input.data(), input.size(), {}, packed) == c::Status::OK);

	AllocationBudget budget{ .m_AllocationsLeft = 0 };
	const c::CompressOptions oomOptions = { .m_Allocator = BudgetAllocator(budget) };

	std::vector<u8> inPlaceVec = packed;
	CHECK(c::Decompress(inPlaceVec.data(), inPlaceVec.size(), oomOptions, inPlaceVec) == c::Status::OUT_OF_MEMORY);

	CHECK(inPlaceVec.empty());

	core::Array<u8> inPlaceArray(core::HeapAllocator());
	REQUIRE(core::Reserve(inPlaceArray, packed.size()));
	std::memcpy(inPlaceArray.m_Items, packed.data(), packed.size());
	inPlaceArray.m_Count = packed.size();
	CHECK(c::Decompress(inPlaceArray.m_Items, inPlaceArray.m_Count, oomOptions, inPlaceArray) == c::Status::OUT_OF_MEMORY);

	CHECK(inPlaceArray.m_Count == 0);
}
