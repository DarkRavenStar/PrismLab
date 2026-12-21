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
  The input is cut into independent blocks (256 KiB by default).
  The blocks are the items of one `ParallelFor` on the caller's `jobs::JobSystem`, with a minimum of 1 block per chunk ([Compress.cpp](../../Source/Compression/Compress.cpp#L58-L73)), so the job system decides how many blocks one chunk holds.
  zstd's own thread pool is not built (`ZSTD_MULTITHREAD` off), so the library starts no threads.
  Without a job system the blocks run one after the other and give the same bytes.
- **Memory through the passed allocator.**
  Every zstd context is created with `ZSTD_createCCtx_advanced` / `ZSTD_createDCtx_advanced` and a `ZSTD_customMem` that calls `core::CallbackMalloc` / `core::CallbackFree` on `CompressOptions::m_Allocator`.
  With a job system the allocator must be thread-safe (the default `core::HeapAllocator()` is).
  A test counts the allocations through an `AllocationTracker` and checks that none is left.
- **Explicit errors.**
  `compress::Status` (`OK`, `OUT_OF_MEMORY`, `NOT_A_FRAME`, `CORRUPT`, `OUTPUT_TOO_LARGE`, `INPUT_TOO_LARGE`).
  The decoder checks the header against the data (block count without overflow, sizes, total length) and the plain size against `CompressOptions::m_MaximumOutputBytes` (1 GiB by default) before it allocates anything.
  The `core::Array<u8>` form of `Decompress` allocates through the array's allocator and reports `OUT_OF_MEMORY`; the `std::vector<u8>` form keeps the vector's own allocation, which throws `std::bad_alloc` when memory runs out (nothing catches it, so the program ends).

## Frame layout

Little endian:
`u32` magic `PLZ1`, `u64` uncompressed size, `u32` block size, `u32` block count, one `u32` compressed size per block, then the blocks.
Every block but the last holds exactly one block size of plain data, so a reader can decode any block alone.
Each block carries zstd's 32-bit checksum of its plain bytes, so a block damaged on disk is `CORRUPT` instead of wrong data with `OK`.

```mermaid
flowchart LR
    subgraph frame["one frame (little endian)"]
        direction LR
        H["header, 20 bytes<br/>magic PLZ1, plain size u64,<br/>block size u32, block count u32"] --> T["size table<br/>one u32 per block"] --> B0["block 0<br/>zstd frame + checksum"] --> B1["block 1"] --> Bn["... last block<br/>(may be shorter)"]
    end
```

## How compress and decompress work

Compress ([Compress.cpp](../../Source/Compression/Compress.cpp#L402-L472)):

1. The block size is clamped to 4 KiB ..
   1 GiB (`MIN_BLOCK_SIZE`, `MAX_BLOCK_SIZE` in [Compress.h](../../Source/Compression/Compress.h#L36-L37)) and the level to what zstd supports.
   The block count is `ceil(size / blockSize)`.
   More than 2^24 blocks is refused, because the reader would refuse such a frame.
2. The calling thread allocates everything the jobs write into:
   one scratch buffer with one slot of `ZSTD_compressBound(blockSize)` bytes per block, and one `u32` compressed size per block.
   The jobs allocate only zstd contexts, so a failed big allocation is a status (`OUT_OF_MEMORY`) before any job runs.
3. `ParallelFor` over the blocks.
   Each chunk creates one zstd context (level and checksum flag set once) and compresses its blocks one after another with `ZSTD_compress2`, each into its own slot ([CompressChunk](../../Source/Compression/Compress.cpp#L277-L318)).
   No two blocks share an output byte, so there is no lock; the only shared write is an atomic failure flag.
4. The calling thread writes the header and the size table, then copies the used part of every slot into `out`, back to back ([AssembleFrame](../../Source/Compression/Compress.cpp#L329-L369)).

Decompress ([Compress.cpp](../../Source/Compression/Compress.cpp#L531-L625)):

1. `CheckFrame` ([Compress.cpp](../../Source/Compression/Compress.cpp#L124-L173)) validates before anything is allocated:
   - magic and minimum length (`NOT_A_FRAME`)
   - block size in range, and a block count equal to `ceil(size / blockSize)`, computed without overflow
   - the size table and the blocks fill the frame exactly, and every block's own zstd header states the plain size its position needs (`CORRUPT` otherwise)
   - the plain size is at most `m_MaximumOutputBytes` (`OUTPUT_TOO_LARGE`)
2. When the input frame lies inside the storage of `out` (decompressing in place), a private copy is made first, because resizing `out` could free the frame.
3. The output gets exactly the recorded size.
   A prefix sum of the size table gives the start of every block.
   `ParallelFor` over the blocks: each chunk creates one decompression context and decodes block `b` straight into `out + b * blockSize`.
   A block that errors, or decodes to another length, sets `CORRUPT`; the checksum is what catches a changed byte that keeps the length.

```mermaid
flowchart TD
    A["Compress(data, size, options)"] --> B["clamp block size and level<br/>blocks = ceil(size / blockSize)"]
    B --> C["calling thread allocates<br/>scratch: one compressBound slot per block<br/>sizes: u32 per block"]
    C --> D{"ParallelFor over blocks<br/>(job system, or serial if null)"}
    D --> E1["chunk 1: one ZSTD_CCtx,<br/>compress its blocks into their slots"]
    D --> E2["chunk 2: ..."]
    D --> E3["chunk N: ..."]
    E1 --> F["calling thread: header + size table<br/>+ copy each slot's used bytes into out"]
    E2 --> F
    E3 --> F
```

### Cost, memory and the trade-off

- **Time.**
  Work is linear in the input size: zstd's speed at the chosen level, spread over the blocks.
  Decoding is the same shape.
  A frame with fewer blocks than workers cannot use all of them: an input of one block (the default is 256 KiB) runs on one thread.
  No throughput measurement of this module is recorded in [Docs/Benchmarks](../Benchmarks); see the follow-up in the test list below.
- **Memory.**
  Compress holds the scratch buffer, which is about the input size (zstd's worst-case bound per block, `ZSTD_compressBound`, is a little above the block size), plus the output vector, plus one zstd context per running chunk.
  Decompress holds the output and 8 bytes per block for the start offsets.
  The size table costs 4 bytes per block, 4 bytes per 256 KiB at the default.
- **Ratio.**
  Blocks are compressed independently, so a block cannot refer to bytes of an earlier one.
  A smaller block gives more parallel work, random access and less damage from one bad block; a larger block gives zstd more history and a better ratio.
  Shader cache entries are a few KiB to a few MiB ([Compress.h](../../Source/Compression/Compress.h#L39-L42)), so most are one block or a few.
  The ratio on shader-like text is printed by the test `ReportsCompressionRatio`; no number from it is recorded here.
- **Why blocks and not a single stream.**
  A single stream is serial, cannot be read from the middle, and one damaged byte loses everything after it.
  zstd's own threading (`ZSTD_MULTITHREAD`) would start threads outside the job system and take memory outside the passed allocator, which this project does not allow ([Compress.h](../../Source/Compression/Compress.h#L4-L12)).
  With one block per task the same job system, allocator and error type serve this module as the rest of the engine.
- **Same bytes with or without workers.**
  Each block's output depends only on its input bytes and the level, and the table fixes the order, so the frame does not depend on how the chunks were scheduled (checked by a test).

## Where it is used

`material::ShaderService` writes its on-disk shader cache as one frame per blob:
the compile job calls `compress::Compress` after a successful compile ([ShaderService.cpp](../../Source/Material/ShaderService.cpp#L707-L715)), and `LoadReusableBlob`, called from `SubmitShader`, decompresses on the submitting thread ([ShaderService.cpp](../../Source/Material/ShaderService.cpp#L1269-L1278)).
A file that is not a valid frame (an old uncompressed entry, a damaged file) counts as a cache miss and is rebuilt.
The shader cache passes default options (no `m_Jobs`), so it compresses and decompresses its blocks one after the other; a typical blob is smaller than one 256 KiB block, so little would be gained.
Large assets do: pass `m_Jobs`.

This module is plain byte compression.
It does not compress textures for the GPU: BC7, BC5 and BC4 on desktop and ASTC 4x4 on Android and HarmonyOS are chosen and encoded in [Source/Render/TextureCompression.h](../../Source/Render/TextureCompression.h), and that code does not call this module.
zstd is also linked for the KTX2 reader of libktx, which calls it directly and not through this module ([THIRD_PARTY_NOTICES.md](../THIRD_PARTY_NOTICES.md)).

## zstd copy

The folders `common/`, `compress/`, `decompress/` and `zstd.h`, `zstd_errors.h` of zstd 1.5.7, taken from the release as it is; only the build settings differ ([CMakeLists.txt](../../Source/Compression/CMakeLists.txt)).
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

Follow-up, not measured:
a throughput and ratio table (MB/s of compress and decompress at 1, 4 and 8 workers, ratio at block sizes 64 KiB to 4 MiB, on a large asset) needs a benchmark target.
None exists yet.
