// Source/Compression/Compress.h
// Block-parallel compression with zstd behind a small DOD API.
//
// Library and API:
//   - zstd is 1.5.7, ThirdParty/zstd, BSD-3-Clause.
//   - The API is plain structs, free functions, explicit status values and caller-owned output buffers.
//
// Parallel work, as the engine rules want it:
//   - The input is cut into independent blocks (CompressOptions::m_BlockSize).
//   - With a job system the blocks compress and decompress as parallel tasks of the caller's job system.
//   - The library's own thread pool is not compiled in (ZSTD_MULTITHREAD is off), so zstd starts no threads.
//
// Memory:
//   - Every zstd context allocates through CompressOptions::m_Allocator (ZSTD_customMem -> core::LibraryAllocator).
//   - The temporary block buffer and tables do too, allocated by the calling thread.
//   - With a job system the allocator must be thread-safe (the default, core::HeapAllocator(), is).
//
// Format:
//   - A small header and the blocks, see below.
//   - Blocks are independent, so the result is the same with or without a job system.
//
// USAGE:
//   std::vector<u8> packed;
//   compress::Compress(blob.data(), blob.size(), { .m_Level = 3, .m_Jobs = jobSystem }, packed);
//   std::vector<u8> restored;
//   if (compress::Decompress(packed.data(), packed.size(), { .m_Jobs = jobSystem }, restored) != compress::Status::OK) { ... }
//
// FRAME LAYOUT (little endian):
//   - u32 magic 'PLZ1', u64 uncompressed size, u32 block size, u32 block count, block count x u32 compressed size.
//   - Then the compressed blocks back to back.
//   - Every block but the last holds exactly block-size bytes.
//   - Each block is a zstd frame with a 32-bit checksum of its plain bytes, so a damaged block is CORRUPT.

#pragma once

#include <vector>

#include "Core/Allocator.h"
#include "Core/Array.h"
#include "Core/BasicTypes.h"
#include "Jobs/JobSystem.h"

namespace compress
{
	// zstd default: fast, a few times smaller on shader blobs
	inline constexpr i32 DEFAULT_LEVEL = 3;
	inline constexpr u32 DEFAULT_BLOCK_SIZE = 256u * 1024u;
	inline constexpr u32 MIN_BLOCK_SIZE = 4096u;
	inline constexpr u32 MAX_BLOCK_SIZE = 1u << 30; // a compressed block must fit the u32 size table
	inline constexpr u32 FRAME_MAGIC = 0x315a4c50u; // "PLZ1"
	// Decompress refuses a frame that records more plain bytes than this unless the caller raises it: the size field comes
	// from the file, so without a cap a 20-byte frame could ask for terabytes. 1 GiB is far above any blob the engine stores
	// (shader cache entries are a few KiB to a few MiB).
	inline constexpr u64 DEFAULT_MAXIMUM_OUTPUT_BYTES = 1ull << 30;

	struct CompressOptions
	{
		// zstd level, 1 (fastest) to 19; clamped to what the library supports
		i32 m_Level = DEFAULT_LEVEL;
		// clamped to MIN_BLOCK_SIZE .. MAX_BLOCK_SIZE; only used by Compress
		u32 m_BlockSize = DEFAULT_BLOCK_SIZE;
		// blocks run as parallel tasks on it; null = one after the other
		jobs::JobSystem* m_Jobs = nullptr;
		// zstd contexts, temporaries; thread-safe when m_Jobs is set
		core::Allocator m_Allocator = core::HeapAllocator();
		// Decompress only: a larger recorded size is OUTPUT_TOO_LARGE
		u64 m_MaximumOutputBytes = DEFAULT_MAXIMUM_OUTPUT_BYTES;
	};

	enum class Status : u8
	{
		OK,
		OUT_OF_MEMORY,
		NOT_A_FRAME, // wrong magic, or too short to hold the header
		CORRUPT, // the header disagrees with the data, or a block does not decode to its size
		OUTPUT_TOO_LARGE, // the frame is consistent but records more than CompressOptions::m_MaximumOutputBytes
		INPUT_TOO_LARGE, // Compress only: the input needs more blocks than a frame can record; use a larger block size
	};

	const char* StatusName(Status status);

	// `out` is replaced by the frame. An empty input gives a frame with no blocks.
	[[nodiscard]] Status Compress(const void* data, u64 size, const CompressOptions& options, std::vector<u8>& out);

	// The uncompressed size recorded in the frame header (no decoding).
	[[nodiscard]] Status FindDecompressedSize(const void* frame, u64 frameSize, u64& size);

	// `out` is resized to the recorded size and filled.
	//
	// Behaviour:
	//   - m_BlockSize and m_Level of the options are ignored.
	//   - The header is checked against the frame and against m_MaximumOutputBytes before anything is allocated.
	//   - On any status but OK, `out` is empty.
	//
	// Memory:
	//   - The std::vector form keeps std::vector's allocation (out of memory ends the program).
	//   - Use the core::Array form to get OUT_OF_MEMORY for the output too: it allocates through the array's own allocator.
	[[nodiscard]] Status Decompress(const void* frame, u64 frameSize, const CompressOptions& options, std::vector<u8>& out);

	// Uses the array allocator for output; leaves `out` empty on failure. The input may overlap its storage.
	[[nodiscard]] Status Decompress(const void* frame, u64 frameSize, const CompressOptions& options, core::Array<u8>& out);

	// Upper bound of the frame Compress can produce for `size` bytes (for callers that reserve).
	u64 CompressedSizeBound(u64 size, u32 blockSize = DEFAULT_BLOCK_SIZE);

	const char* ZstdVersionString();
} // namespace compress
