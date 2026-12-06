# tinyexr and miniz

| Item | Value |
|---|---|
| What | tinyexr: OpenEXR reader/writer in one header, with its own embedded copy of miniz for ZIP-compressed EXR files; miniz: a newer deflate/inflate library, used by the vendored libktx reader |
| Source | vendored copy (RenderDoc `3rdparty/tinyexr` and `3rdparty/miniz`, commit `dff0196bfbd3a30c1f04435692b83aa96c1728f0`). Upstream: https://github.com/syoyo/tinyexr, https://github.com/richgel999/miniz |
| Licence | tinyexr: BSD-3-Clause (text at the top of `tinyexr.h`, which also carries the OpenEXR notices it contains); miniz 2.1.0: public domain / Unlicense (text at the end of `miniz.c`) |
| Size | `tinyexr.h` 500,459 bytes; `miniz.h` 70,486; `miniz.c` 324,296 |
| SHA-256 `tinyexr.h` | `21ade4028b934d6adf7f1dfc2164b89d3ca289724f219c5f9e67f46b018e7be1` |
| SHA-256 `miniz.h` | `9495549a47d4d40d59cf7fe80b0ca0d6603d6999c25b773ff3001c200b4a5ae2` |
| SHA-256 `miniz.c` | `a5edc10aac81a5e5d408e20a03c91a2b2b7e0355e45987ff2821b5df01f08d60` |

`Source/Render/ImageDecodeExr.cpp` is the only place that defines `TINYEXR_IMPLEMENTATION`.
It sets `TINYEXR_USE_MINIZ` to 1, so tinyexr compiles the miniz embedded in `tinyexr.h` (its source comment says v1.15) in the namespace `miniz`.
The separate copy lives in [../miniz](../miniz); `Source/Render/thirdparty.cmake` builds its `miniz.c` as a small static library (`prismlab_miniz`) and links it into `prismlab_libktx`.
The copy is from 2024; replace it with a current upstream release when convenient.
