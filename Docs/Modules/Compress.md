# Source/Compression (`compress::`)

This page explains `Source/Compression`, which compresses and decompresses byte blobs in parallel blocks.
Read it before you compress a large asset or change the frame format.
It wraps zstd 1.5.7 behind plain structs and free functions.
The zstd copy is in [ThirdParty/zstd](../../ThirdParty/zstd) under BSD-3-Clause.
The API is [Compress.h](../../Source/Compression/Compress.h).

```cpp
std::vector<u8> packed;
compress::Compress(blob.data(), blob.size(), { .m_Level = 3, .m_Jobs = &jobSystem }, packed);
std::vector<u8> restored;
if (compress::Decompress(packed.data(), packed.size(), { .m_Jobs = &jobSystem }, restored) != compress::Status::OK) { /* corrupt */ }
```

## How it fits

- **Parallel work through the job system.**
  The input is cut into independent blocks (256 KiB by default); each block is one `ParallelFor` task of the caller's `jobs::JobSystem`. zstd's own thread pool is not built (`ZSTD_MULTITHREAD` off), so the library starts no threads. Without a job system the blocks run one after the other and give the same bytes.
- **Memory through the passed allocator.**
  Every zstd context is created with `ZSTD_createCCtx_advanced` / `ZSTD_createDCtx_advanced` and a `ZSTD_customMem` that calls `core::CallbackMalloc` / `core::CallbackFree` on `CompressOptions::m_Allocator`. With a job system the allocator must be thread-safe (the default `core::HeapAllocator()` is). A test counts the allocations through an `AllocationTracker` and checks that none is left.
- **Explicit errors.**
  `compress::Status` (`OK`, `OUT_OF_MEMORY`, `NOT_A_FRAME`, `CORRUPT`, `OUTPUT_TOO_LARGE`). The decoder checks the header against the data (block count without overflow, sizes, total length) and the plain size against `CompressOptions::m_MaximumOutputBytes` (1 GiB by default) before it allocates anything. The `core::Array<u8>` form of `Decompress` allocates through the array's allocator and reports `OUT_OF_MEMORY`; the `std::vector<u8>` form keeps the vector's own allocation, which throws when memory runs out.

## Frame layout

Little endian: `u32` magic `PLZ1`, `u64` uncompressed size, `u32` block size, `u32` block count, one `u32` compressed size per block, then the blocks.
Every block but the last holds exactly one block size of plain data, so a reader can decode any block alone.
Each block carries zstd's 32-bit checksum of its plain bytes, so a block damaged on disk is `CORRUPT` instead of wrong data with `OK`.

## Where it is used

`material::ShaderService` writes its on-disk shader cache as one frame per blob (a file that is not a valid frame counts as a cache miss).
Shader blobs are far smaller than one block, so the cache itself does not use the job system.
Large assets do: pass `m_Jobs`.

## zstd copy

The folders `common/`, `compress/`, `decompress/` and `zstd.h`, `zstd_errors.h` of zstd 1.5.7 (commit f8745da), unchanged.
The x86-64 assembly Huffman decoder, `huf_decompress_amd64.S`, is not included, and `ZSTD_DISABLE_ASM` is set.
So every compiler builds the same C: MSVC, GCC, clang, zig and Android.
`pool.c` and `threading.c` are in the folder but compile to stubs without `ZSTD_MULTITHREAD`; `zstdmt_compress.c` is compiled too, but its context cannot be created.

## Test

`engine_compress_tests` covers:

- round trips from 0 bytes to 1 MB
- identical frames with and without a job system
- incompressible data
- truncated, damaged and lying frames
- allocator accounting
- the compression ratio on generated shader-like text, which the test prints
