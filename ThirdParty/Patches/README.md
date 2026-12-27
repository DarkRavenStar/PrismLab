# Local changes to the bundled libraries

Every change we made to the text of a bundled library is a patch file here, so an update of the library can bring the change back.
A patch goes from the upstream text to ours: `git apply` on an updated upstream copy puts our change in, and `git apply --reverse` on our
tree takes it out again.

| Library | Patch | What it changes |
|---|---|---|
| libktx | [0001-unreadable-header-frees-the-stream.patch](libktx/0001-unreadable-header-frees-the-stream.patch) | `ktxTexture2_constructFromStream` (`lib/texture2.c`) destructs the memory stream when the header cannot be read, so a truncated file does not leak it |
| libktx | [0002-include-path-in-capitals.patch](libktx/0002-include-path-in-capitals.patch) | `lib/miniz_wrapper.cpp` includes the build's zlib wrapper as `Encoder/basisu_miniz.h`, the name of the folder that holds it |
| MikkTSpace | [0001-shift-by-32-in-the-sorts.patch](mikktspace/0001-shift-by-32-in-the-sorts.patch) | the random-seed rotate in `QuickSort` and `QuickSortEdges` (`mikktspace.c`) shifts by `(32-t)&31`, so a shift by 32 (undefined behaviour) cannot happen |
| OffsetAllocator | [0001-fixes-and-memory-callbacks.patch](offset_allocator/0001-fixes-and-memory-callbacks.patch) | the four fixes (allocation count, 16-bit nodes, maximum size, header guard) and the `MemoryCallbacks` that let the Vulkan backend place the node arrays in its own allocator |
| VulkanMemoryAllocator | [0001-calculate-lazily-allocated-bytes.patch](vma/0001-calculate-lazily-allocated-bytes.patch) | adds `vmaCalculateLazilyAllocatedBytes` (declaration and body in `vk_mem_alloc.h`) |
| cgltf | [0001-sparse-values-are-tightly-packed.patch](cgltf/0001-sparse-values-are-tightly-packed.patch) | `cgltf_accessor_unpack_floats` (`cgltf.h`) steps through the values of a sparse accessor by the element size, not by the byte stride of the base buffer view, which gave wrong values and read past the buffer |
| cgltf | [0002-characters-of-two-escapes.patch](cgltf/0002-characters-of-two-escapes.patch) | `cgltf_decode_string` (`cgltf.h`) reads the two escapes of a character beyond U+FFFF as one character: each half was written on its own, which is not valid UTF-8, so a file of that name was not found |
| stb_image | [0001-hdr-file-that-ends-inside-a-row.patch](stb/0001-hdr-file-that-ends-inside-a-row.patch) | `stbi__hdr_load` (`stb_image.h`) refuses an HDR picture that ends early: inside a row (which it read for ever), with rows or pixels missing, or before its last values (which loaded as a black or wrong picture) |
| stb_image | [0002-jpeg-table-of-more-than-256-codes.patch](stb/0002-jpeg-table-of-more-than-256-codes.patch) | `stbi__process_marker` (`stb_image.h`) refuses a JPEG Huffman table of more than 256 codes, which was written past its array |
| tinyexr | [0001-damaged-tiled-files.patch](tinyexr/0001-damaged-tiled-files.patch) | `tinyexr.h` refuses a `tiles` attribute of a wrong size, a tile outside the picture and an offset table larger than the file |
| tinyexr | [0002-rows-of-files-written-bottom-up.patch](tinyexr/0002-rows-of-files-written-bottom-up.patch) | `DecodeChunk` (`tinyexr.h`) puts each row where its block says, so a file with the line order `DECREASING_Y` is not upside down |
| tinyexr | [0003-failed-decode-frees-what-it-holds.patch](tinyexr/0003-failed-decode-frees-what-it-holds.patch) | `DecodeChunk`, `DecodeEXRImage` and `LoadEXRFromMemory` (`tinyexr.h`) free the header, the tiles and the channel images of a file that is refused after its header was read |
| tinyexr | [0004-block-count-of-the-picture.patch](tinyexr/0004-block-count-of-the-picture.patch) | `DecodeEXRImage` (`tinyexr.h`) counts the blocks of a file from the size of its picture, not from its `chunkCount` attribute: rows past the picture were written outside its memory |
| tinyexr | [0005-narrow-piz-tiles.patch](tinyexr/0005-narrow-piz-tiles.patch) | `DecodePixelData` (`tinyexr.h`) steps through a PIZ block of 32-bit floats by the width of its tile: at the right edge of a picture it read past the block, which ended the program |
| tinyexr | [0006-last-run-of-a-piz-block.patch](tinyexr/0006-last-run-of-a-piz-block.patch) | `getCode` (`tinyexr.h`) reads the count of a run from the last byte of a PIZ block too: the last run was left out, and up to 255 values of a sound file stayed wrong |
| tinyexr | [0007-lengths-of-damaged-blocks.patch](tinyexr/0007-lengths-of-damaged-blocks.patch) | `DecompressPiz`, `hufUncompress`, `rleUncompress` and the uncompressed branch of `DecodePixelData` (`tinyexr.h`) check that a block is long enough before they read it, and that Huffman data gives every value of its block: a damaged file was read past its end, or opened as a black picture |
| tinyexr | [0008-not-enough-memory-for-the-picture.patch](tinyexr/0008-not-enough-memory-for-the-picture.patch) | `AllocateImage`, `DecodeChunk` and `LoadEXRFromMemory` (`tinyexr.h`) return an error when there is not enough memory for the picture, which ended the program |
| tinyexr | [0009-large-and-small-tiles.patch](tinyexr/0009-large-and-small-tiles.patch) | `ConvertHeader` and `DecodeChunk` (`tinyexr.h`) accept a tile larger than the picture and a tile of one 16-bit texel: sound files that were refused |
| tinyexr | [0010-integer-channels-and-several-parts.patch](tinyexr/0010-integer-channels-and-several-parts.patch) | `LoadEXRFromMemory` (`tinyexr.h`) converts integer channels to floats, which came out black, and names a multi-part or deep file as what it is |
| FreeType | [0001-no-zlib.patch](freetype/0001-no-zlib.patch) | `include/freetype/config/ftoption.h` leaves `FT_CONFIG_OPTION_USE_ZLIB` off |

## Updating a library

1. Replace the library's files with the new upstream release (the version and commit of the library's row in
   [THIRD_PARTY_NOTICES.md](../../Docs/THIRD_PARTY_NOTICES.md)).
2. From the repository root, apply that library's patches in file-name order:
   `git apply ThirdParty/Patches/<library>/0001-<name>.patch`, then `0002-...`.
3. A patch that does not apply cleanly means upstream changed the lines around it: make the change by hand in the new text, regenerate
   the patch with `diff -u --label a/<path> --label b/<path> <upstream file> <our file>` (paths from the repository root), and replace
   the old file.
4. Run `python -I Tools/CheckRepository.py --rule patches --selftest`. It runs `git apply --reverse --check` on every patch, so it fails when
   a patch is not applied in the tree. `python -I Tools/Check.py` runs it too.
5. Change the version in the notices row.

A new local change to a bundled library gets a new patch file with the next number, in the same commit as the change.

## What the patches are measured against

- cgltf, libktx, MikkTSpace, stb_image and tinyexr: the patch is the diff of the commit that made the change, so it is exact against the previous text.
- OffsetAllocator, VulkanMemoryAllocator and FreeType: the repository holds only our text, so the upstream side was rebuilt. OffsetAllocator
  from a plain upstream copy of `offsetAllocator.hpp` and `.cpp` (the notices row names git 3610a737);
  VulkanMemoryAllocator by removing the added function from our `vk_mem_alloc.h`; FreeType by restoring the one option line. These three
  apply to the text they were made from; when you update one, treat a failing hunk as a reason to look, not as a defect of the patch.
- FreeType's `include/freetype/config/ftmodule.h` (the driver list, see the notices) has no patch file: it is a short list of module
  lines, rewritten whole. Its upstream text is not kept here, so the next update starts from the file as it is.
