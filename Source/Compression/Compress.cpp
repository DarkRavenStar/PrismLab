// Source/Compression/Compress.cpp

#include "Compression/Compress.h"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <limits>

#include "Core/Assert.h"
#include "Core/LibraryAllocators.h"

#define ZSTD_STATIC_LINKING_ONLY  // ZSTD_createCCtx_advanced and ZSTD_customMem
#include "zstd.h"

#include "zstd_errors.h"

namespace
{

	// magic, uncompressed size, block size, block count
	constexpr u64 HEADER_FIXED_SIZE = 4 + 8 + 4 + 4;
	constexpr u32 MAX_BLOCK_COUNT = 1u << 24;  // 4 TiB at the smallest block size: a sanity limit for corrupt headers

	ZSTD_customMem MakeCustomMemory(core::LibraryAllocator& adaptor)
	{
		return
		{
			.customAlloc = core::CallbackMalloc,
			.customFree = core::CallbackFree,
			.opaque = &adaptor,
		};
	}

	void WriteU32(std::vector<u8>& out, size_t offset, u32 value)
	{
		// little endian hosts only: every supported target is
		std::memcpy(out.data() + offset, &value, sizeof value);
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
		jobs::ParallelFor
		(
			jobSystem,
			"compress blocks",
			count,
			1,
			[&](u32 begin, u32 end, u32)
			{
				body(begin, end);
			}
		);
	}

	// What a valid frame header says, after CheckFrame has compared it with the frame.
	struct FrameLayout
	{
		u64 m_Size = 0; // plain bytes
		u32 m_BlockSize = 0;
		u32 m_BlockCount = 0;
	};

	// Rounds up without the overflow of `(size + blockSize - 1) / blockSize` (it wraps for a size near 2^64, which would let a
	// 20-byte frame with no blocks claim 2^64 - 1 bytes).
	u64 BlockCountFor(u64 size, u32 blockSize)
	{
		return size / blockSize + (size % blockSize != 0 ? 1 : 0);
	}

	// The compressed size the table records for `block`.
	u32 ReadBlockBytes(const u8* frame, u32 block)
	{
		return ReadU32(frame + HEADER_FIXED_SIZE + static_cast<size_t>(block) * 4);
	}

	// Whether the blocks the table lists fill the frame exactly and each one records the plain size its place asks for.
	bool DoBlocksMatchTheFrame(const u8* bytes, u64 frameSize, const FrameLayout& layout)
	{
		u64 blockStart = HEADER_FIXED_SIZE + static_cast<u64>(layout.m_BlockCount) * 4;

		for (u32 block = 0; block < layout.m_BlockCount; ++block)
		{
			const u64 blockBytes = ReadBlockBytes(bytes, block);

			if (blockBytes > frameSize - blockStart)
			{
				return false;
			}

			const u64 offset = static_cast<u64>(block) * layout.m_BlockSize;
			const u64 length = std::min<u64>(layout.m_BlockSize, layout.m_Size - offset);

			if (ZSTD_getFrameContentSize(bytes + blockStart, static_cast<size_t>(blockBytes)) != length)
			{
				return false;
			}

			blockStart += blockBytes;
		}

		return blockStart == frameSize;
	}

	// The header must describe exactly this many blocks of this size, the table and the blocks must fill the frame, and
	// the plain size must be within the caller's maximum. Nothing is allocated here.
	compress::Status CheckFrame(const void* frame, u64 frameSize, const compress::CompressOptions& options, FrameLayout& layout)
	{
		if (const compress::Status status = compress::FindDecompressedSize(frame, frameSize, layout.m_Size);
			status != compress::Status::OK)
		{
			return status;
		}

		const u8* bytes = static_cast<const u8*>(frame);
		layout.m_BlockSize = ReadU32(bytes + 12);
		layout.m_BlockCount = ReadU32(bytes + 16);

		const bool isBlockSizeValid =
			layout.m_BlockSize >= compress::MIN_BLOCK_SIZE && layout.m_BlockSize <= compress::MAX_BLOCK_SIZE;

		if (!isBlockSizeValid || layout.m_BlockCount > MAX_BLOCK_COUNT)
		{
			return compress::Status::CORRUPT;
		}

		const u64 expectedBlockCount = BlockCountFor(layout.m_Size, layout.m_BlockSize);

		if (expectedBlockCount != layout.m_BlockCount)
		{
			return compress::Status::CORRUPT;
		}

		const u64 headerEnd = HEADER_FIXED_SIZE + static_cast<u64>(layout.m_BlockCount) * 4;

		if (headerEnd > frameSize)
		{
			return compress::Status::CORRUPT;
		}

		const bool doBlocksMatch = DoBlocksMatchTheFrame(bytes, frameSize, layout);

		if (!doBlocksMatch)
		{
			return compress::Status::CORRUPT;
		}

		if (layout.m_Size > options.m_MaximumOutputBytes)
		{
			return compress::Status::OUTPUT_TOO_LARGE;
		}

		return compress::Status::OK;
	}

	// Decodes every block of a checked frame into `destination`, which holds layout.m_Size bytes.
	compress::Status DecodeBlocks
	(
		const u8* bytes,
		const FrameLayout& layout,
		const compress::CompressOptions& options,
		u8* destination
	)
	{
		const u32 blockCount = layout.m_BlockCount;
		const u32 blockSize = layout.m_BlockSize;
		const u64 size = layout.m_Size;
		// Where each block starts in the frame, and the end of the last one.
		core::Array<u64> blockOffsets(options.m_Allocator);

		if (!core::SetCount(blockOffsets, static_cast<u64>(blockCount) + 1))
		{
			return compress::Status::OUT_OF_MEMORY;
		}

		blockOffsets[0] = HEADER_FIXED_SIZE + static_cast<u64>(blockCount) * 4;

		for (u32 block = 0; block < blockCount; ++block)
		{
			blockOffsets[block + 1] = blockOffsets[block] + ReadBlockBytes(bytes, block);
		}

		std::atomic<bool> isOutOfMemory{ false };
		std::atomic<bool> isCorrupt{ false };
		core::LibraryAllocator adaptor{ .m_Allocator = options.m_Allocator };
		ForEachBlock
		(
			options.m_Jobs,
			blockCount,
			[&](u32 begin, u32 end)
			{
				ZSTD_DCtx* context = ZSTD_createDCtx_advanced(MakeCustomMemory(adaptor));

				if (context == nullptr)
				{
					isOutOfMemory.store(true, std::memory_order_relaxed);

					return;
				}

				for (u32 block = begin; block < end; ++block)
				{
					const u64 offset = static_cast<u64>(block) * blockSize;
					const u64 length = std::min<u64>(blockSize, size - offset);
					const size_t written = ZSTD_decompressDCtx
					(
						context,
						destination + offset,
						static_cast<size_t>(length),
						bytes + blockOffsets[block],
						static_cast<size_t>(blockOffsets[block + 1] - blockOffsets[block])
					);

					const bool isError = ZSTD_isError(written);
					bool isMemoryError = false;

					if (isError)
					{
						isMemoryError = ZSTD_getErrorCode(written) == ZSTD_error_memory_allocation;
					}

					if (isMemoryError)
					{
						isOutOfMemory.store(true, std::memory_order_relaxed);
					}
					else if (isError || written != length)
					{
						isCorrupt.store(true, std::memory_order_relaxed);
					}
				}

				ZSTD_freeDCtx(context);
			}
		);

		// The jobs have finished, so their stores are visible here.
		if (isOutOfMemory.load(std::memory_order_relaxed))
		{
			return compress::Status::OUT_OF_MEMORY;
		}

		return isCorrupt.load(std::memory_order_relaxed) ? compress::Status::CORRUPT : compress::Status::OK;
	}

	// What one compress task chunk needs; the buffers belong to Compress and outlive the jobs.
	struct CompressChunkInputs
	{
		const u8* m_Input;
		u64 m_Size;
		u32 m_BlockSize;
		u64 m_SlotBytes;
		i32 m_Level;
		core::LibraryAllocator& m_Adaptor;
		core::Array<u8>& m_Scratch;
		core::Array<u32>& m_CompressedSizes;
		std::atomic<bool>& m_HasFailed;
	};

	// Compresses blocks [begin, end) into their scratch slots with one context; failures set `m_HasFailed`.
	static void CompressChunk(const CompressChunkInputs& inputs, u32 begin, u32 end)
	{
		// One context per task chunk, reused for every block of the chunk (the parameters stay set on it).
		ZSTD_CCtx* context = ZSTD_createCCtx_advanced(MakeCustomMemory(inputs.m_Adaptor));
		// Each block ends with a checksum of its plain bytes: without it a changed byte can decode to the right
		// length with the wrong content.
		bool isContextReady = context != nullptr;

		if (isContextReady)
		{
			isContextReady = !ZSTD_isError(ZSTD_CCtx_setParameter(context, ZSTD_c_compressionLevel, inputs.m_Level));
		}

		if (isContextReady)
		{
			isContextReady = !ZSTD_isError(ZSTD_CCtx_setParameter(context, ZSTD_c_checksumFlag, 1));
		}

		for (u32 block = begin; block < end; ++block)
		{
			const u64 offset = static_cast<u64>(block) * inputs.m_BlockSize;
			const u64 length = std::min<u64>(inputs.m_BlockSize, inputs.m_Size - offset);

			if (!isContextReady)
			{
				inputs.m_HasFailed.store(true, std::memory_order_relaxed);
				break;
			}

			const size_t written = ZSTD_compress2
			(
				context,
				inputs.m_Scratch.m_Items + static_cast<u64>(block) * inputs.m_SlotBytes,
				ZSTD_compressBound(static_cast<size_t>(length)),
				inputs.m_Input + offset,
				static_cast<size_t>(length)
			);

			if (ZSTD_isError(written))
			{
				inputs.m_HasFailed.store(true, std::memory_order_relaxed);
				continue;
			}

			inputs.m_CompressedSizes[block] = static_cast<u32>(written);
		}

		ZSTD_freeCCtx(context);
	}

	// Writes the header, the size table and the compressed blocks of a finished compress into `out`.
	static compress::Status AssembleFrame
	(
		u64 size,
		u32 blockSize,
		u32 blockCount,
		u64 slotBytes,
		const core::Array<u8>& scratch,
		const core::Array<u32>& compressedSizes,
		std::vector<u8>& out
	)
	{
		u64 total = HEADER_FIXED_SIZE + static_cast<u64>(blockCount) * 4;

		for (u32 compressedSize : compressedSizes)
		{
			total += compressedSize;
		}

		if (total > out.max_size())
		{
			return compress::Status::OUT_OF_MEMORY; // a 32-bit host
		}

		out.assign(static_cast<size_t>(total), 0);
		WriteU32(out, 0, compress::FRAME_MAGIC);
		std::memcpy(out.data() + 4, &size, sizeof size);
		WriteU32(out, 12, blockSize);
		WriteU32(out, 16, blockCount);
		size_t cursor = HEADER_FIXED_SIZE + static_cast<size_t>(blockCount) * 4;

		for (u32 block = 0; block < blockCount; ++block)
		{
			const u32 compressedSize = compressedSizes[block];
			WriteU32(out, HEADER_FIXED_SIZE + static_cast<size_t>(block) * 4, compressedSize);
			std::memcpy(out.data() + cursor, scratch.m_Items + static_cast<u64>(block) * slotBytes, compressedSize);

			cursor += compressedSize;
		}

		return compress::Status::OK;
	}
} // namespace

namespace compress
{
	const char* StatusName(compress::Status status)
	{
		switch (status)
		{
			case compress::Status::OK: return "ok";
			case compress::Status::OUT_OF_MEMORY: return "out of memory";
			case compress::Status::NOT_A_FRAME: return "not a compressed frame";
			case compress::Status::CORRUPT: return "corrupt frame";
			case compress::Status::OUTPUT_TOO_LARGE: return "output larger than the caller allows";
			case compress::Status::INPUT_TOO_LARGE: return "input needs more blocks than a frame can record";
		}

		return "?";
	}

	const char* ZstdVersionString()
	{
		return ZSTD_versionString();
	}

	u64 CompressedSizeBound(u64 size, u32 blockSize)
	{
		blockSize = std::clamp(blockSize, compress::MIN_BLOCK_SIZE, compress::MAX_BLOCK_SIZE);
		const u64 blockCount = BlockCountFor(size, blockSize);
		// Per block: its table entry plus the worst case of its compressed bytes. A size near 2^64 would wrap the sum, so the
		// bound saturates (no frame can be that large, and callers comparing against the bound stay safe).
		const u64 perBlockBytes = 4 + static_cast<u64>(ZSTD_compressBound(blockSize));
		const u64 maximumBlockCount = (std::numeric_limits<u64>::max() - HEADER_FIXED_SIZE) / perBlockBytes;

		if (blockCount > maximumBlockCount)
		{
			return std::numeric_limits<u64>::max();
		}

		return HEADER_FIXED_SIZE + blockCount * perBlockBytes;
	}

	compress::Status Compress(const void* data, u64 size, const compress::CompressOptions& options, std::vector<u8>& out)
	{
		CORE_ASSERT(data != nullptr || size == 0); // a null pointer with a size is a caller bug

		const u32 blockSize = std::clamp(options.m_BlockSize, compress::MIN_BLOCK_SIZE, compress::MAX_BLOCK_SIZE);
		const u64 blockCount64 = BlockCountFor(size, blockSize);

		if (blockCount64 > MAX_BLOCK_COUNT)
		{
			return compress::Status::INPUT_TOO_LARGE; // would not be readable back; pick a larger block size
		}

		const u32 blockCount = static_cast<u32>(blockCount64);
		const i32 level = std::clamp(options.m_Level, ZSTD_minCLevel(), ZSTD_maxCLevel());
		// One slot per block in one buffer, and each block's compressed size. Both are allocated here: the jobs allocate
		// only zstd contexts, so running out of memory is a status.
		const u64 slotBytes = ZSTD_compressBound(blockSize);
		const u64 lastLength = blockCount > 0 ? size - static_cast<u64>(blockCount - 1) * blockSize : 0;
		const u64 scratchBytes = blockCount > 0
			? static_cast<u64>(blockCount - 1) * slotBytes +
				ZSTD_compressBound(static_cast<size_t>(lastLength))
			: 0;
		core::Array<u8> scratch(options.m_Allocator);
		core::Array<u32> compressedSizes(options.m_Allocator);

		const bool isScratchReserved = core::Reserve(scratch, scratchBytes);

		if (!isScratchReserved)
		{
			return compress::Status::OUT_OF_MEMORY;
		}

		const bool isCompressedSizesAllocated = core::SetCount(compressedSizes, blockCount);

		if (!isCompressedSizesAllocated)
		{
			return compress::Status::OUT_OF_MEMORY;
		}

		std::atomic<bool> hasFailed{ false };
		core::LibraryAllocator adaptor{ .m_Allocator = options.m_Allocator };
		const CompressChunkInputs chunkInputs
		{
			.m_Input = static_cast<const u8*>(data),
			.m_Size = size,
			.m_BlockSize = blockSize,
			.m_SlotBytes = slotBytes,
			.m_Level = level,
			.m_Adaptor = adaptor,
			.m_Scratch = scratch,
			.m_CompressedSizes = compressedSizes,
			.m_HasFailed = hasFailed,
		};

		ForEachBlock
		(
			options.m_Jobs,
			blockCount,
			[&](u32 begin, u32 end)
			{
				CompressChunk(chunkInputs, begin, end);
			}
		);

		// Every slot is large enough for the worst case of its block, so a failure here can only be out of memory.
		if (hasFailed.load(std::memory_order_relaxed))
		{
			return compress::Status::OUT_OF_MEMORY;
		}

		return AssembleFrame(size, blockSize, blockCount, slotBytes, scratch, compressedSizes, out);
	}

	compress::Status FindDecompressedSize(const void* frame, u64 frameSize, u64& size)
	{
		const u8* bytes = static_cast<const u8*>(frame);

		if (frame == nullptr || frameSize < HEADER_FIXED_SIZE)
		{
			return compress::Status::NOT_A_FRAME;
		}

		const u32 magic = ReadU32(bytes);

		if (magic != FRAME_MAGIC)
		{
			return compress::Status::NOT_A_FRAME;
		}

		size = ReadU64(bytes + 4);

		return compress::Status::OK;
	}

	// True when [frame, frame + frameSize) lies in [storage, storage + capacity): `out` growing would free the frame.
	static bool IsFrameInside(const void* frame, u64 frameSize, const u8* storage, u64 capacity)
	{
		if (storage == nullptr || frame == nullptr || frameSize == 0 || capacity == 0)
		{
			return false;
		}

		const std::uintptr_t begin = reinterpret_cast<std::uintptr_t>(frame);
		const std::uintptr_t storageBegin = reinterpret_cast<std::uintptr_t>(storage);
		const u64 storageSpan = std::min<u64>(capacity, std::numeric_limits<std::uintptr_t>::max() - storageBegin);

		const u64 frameSpan = std::min<u64>(frameSize, std::numeric_limits<std::uintptr_t>::max() - begin);

		return begin < storageBegin + storageSpan && begin + frameSpan > storageBegin;
	}

	// Keeps a private copy of `frame` through `options.m_Allocator` when `frame` aliases `out`'s storage.
	static bool CopyFrameIfInside
	(
		const void*& frame,
		u64 frameSize,
		const u8* storage,
		u64 capacity,
		core::Array<u8>& frameCopy
	)
	{
		if (!IsFrameInside(frame, frameSize, storage, capacity))
		{
			return true;
		}

		if (frameSize > SIZE_MAX)
		{
			return false;
		}

		const bool isReserved = core::Reserve(frameCopy, frameSize);

		if (!isReserved)
		{
			return false;
		}

		std::memcpy(frameCopy.m_Items, frame, static_cast<size_t>(frameSize));
		frameCopy.m_Count = frameSize;
		frame = frameCopy.m_Items;

		return true;
	}

	compress::Status Decompress
	(
		const void* frame,
		u64 frameSize,
		const compress::CompressOptions& options,
		std::vector<u8>& out
	)
	{
		FrameLayout layout;

		if (const compress::Status status = CheckFrame(frame, frameSize, options, layout); status != compress::Status::OK)
		{
			out.clear();

			return status;
		}

		if (layout.m_Size > out.max_size())
		{
			out.clear();

			return compress::Status::OUT_OF_MEMORY; // a 32-bit host and a raised maximum
		}

		// The caller may decompress a frame in place of the buffer that holds it (Decompress(p.data(), p.size(), o, p)):
		// keep a private copy after CheckFrame succeeds, since out.resize() can free the frame before DecodeBlocks reads it.
		core::Array<u8> frameCopy(options.m_Allocator);

		if (!CopyFrameIfInside(frame, frameSize, out.data(), out.capacity(), frameCopy))
		{
			out.clear();

			return compress::Status::OUT_OF_MEMORY;
		}

		out.clear();
		out.resize(static_cast<size_t>(layout.m_Size));
		const compress::Status status = DecodeBlocks(static_cast<const u8*>(frame), layout, options, out.data());

		if (status != compress::Status::OK)
		{
			out.clear();
		}

		return status;
	}

	compress::Status Decompress
	(
		const void* frame,
		u64 frameSize,
		const compress::CompressOptions& options,
		core::Array<u8>& out
	)
	{
		FrameLayout layout;

		if (const compress::Status status = CheckFrame(frame, frameSize, options, layout); status != compress::Status::OK)
		{
			core::Clear(out);

			return status;
		}

		if (layout.m_Size > SIZE_MAX)
		{
			core::Clear(out);

			return compress::Status::OUT_OF_MEMORY;
		}

		core::Array<u8> frameCopy(options.m_Allocator);

		if (!CopyFrameIfInside(frame, frameSize, out.m_Items, out.m_Capacity, frameCopy))
		{
			core::Clear(out);

			return compress::Status::OUT_OF_MEMORY;
		}

		core::Clear(out);

		if (!core::Reserve(out, layout.m_Size))
		{
			return compress::Status::OUT_OF_MEMORY;
		}

		out.m_Count = layout.m_Size; // DecodeBlocks writes every byte, so there is no fill pass
		const compress::Status status = DecodeBlocks(static_cast<const u8*>(frame), layout, options, out.m_Items);

		if (status != compress::Status::OK)
		{
			core::Clear(out);
		}

		return status;
	}
} // namespace compress
