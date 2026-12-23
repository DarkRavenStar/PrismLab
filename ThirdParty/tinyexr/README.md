# tinyexr and miniz

| Item | Value |
|---|---|
| What | tinyexr: OpenEXR reader/writer in one header, with its own embedded copy of miniz for ZIP-compressed EXR files; miniz: a newer deflate/inflate library, used by the vendored libktx reader |
| Source | vendored copy (RenderDoc `3rdparty/tinyexr` and `3rdparty/miniz`, commit `dff0196bfbd3a30c1f04435692b83aa96c1728f0`). Upstream: https://github.com/syoyo/tinyexr, https://github.com/richgel999/miniz |
| Licence | tinyexr: BSD-3-Clause (text at the top of `tinyexr.h`, which also carries the OpenEXR notices it contains); miniz 2.1.0: public domain / Unlicense (text at the end of `miniz.c`) |
| Size | `tinyexr.h` 501,166 bytes (our copy, with the local changes below); `miniz.h` 70,486; `miniz.c` 324,296 |
| SHA-256 `tinyexr.h` | `e545875493543bed2caca3f6484fc560a0e7eee2f9e4d6167a3c9e06e26ae1c8` |
| SHA-256 `miniz.h` | `9495549a47d4d40d59cf7fe80b0ca0d6603d6999c25b773ff3001c200b4a5ae2` |
| SHA-256 `miniz.c` | `a5edc10aac81a5e5d408e20a03c91a2b2b7e0355e45987ff2821b5df01f08d60` |

`Source/Render/ImageDecodeEXR.cpp` is the only place that defines `TINYEXR_IMPLEMENTATION`.
It sets `TINYEXR_USE_MINIZ` to 1, so tinyexr compiles the miniz embedded in `tinyexr.h` (its source comment says v1.15) in the namespace `miniz`.
The separate copy lives in [../miniz](../miniz); `Source/Render/thirdparty.cmake` builds its `miniz.c` as a small static library (`prismlab_miniz`) and links it into `prismlab_libktx`.

Local changes:

Damaged files ([patch file](../patches/tinyexr/0001-damaged-tiled-files.patch)): a damaged tiled file is refused with an error.
Before, a cut `tiles` attribute ended the program, a tile left of or above the picture was written outside its memory, and a
large `chunkCount` allocated a table the file cannot hold.

Line order ([patch file](../patches/tinyexr/0002-rows-of-files-written-bottom-up.patch)): each block of an OpenEXR file states its
row, and the line order only says in which order the blocks are stored. Before, a file written from the bottom row up
(`DECREASING_Y`) was decoded upside down. Newer upstream versions pass the same constant.

Failed decode ([patch file](../patches/tinyexr/0003-failed-decode-frees-what-it-holds.patch)): a file that is refused
after its header was read (a damaged tile, a missing R, G or B channel) frees the header, the tiles and the channel images it
had allocated. Before, each such file leaked them.

Block count ([patch file](../patches/tinyexr/0004-block-count-of-the-picture.patch)): the number of blocks follows from the size
of the picture. Before, a file whose `chunkCount` attribute named more rows than the picture has was written outside its memory.

Narrow PIZ tiles ([patch file](../patches/tinyexr/0005-narrow-piz-tiles.patch)): a tiled, PIZ compressed file of 32-bit floats
whose width is not a multiple of its tile width opens. Before, it ended the program.

The copy is from 2024; replace it with a current upstream release when convenient.
