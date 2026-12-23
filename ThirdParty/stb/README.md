# stb_image

| Item | Value |
|---|---|
| What | PNG/JPEG/HDR/... image decoder, one C header |
| Version | v2.27 (`stb_image.h`) |
| Source | https://github.com/nothings/stb; vendored single header with local changes (below); size and SHA-256 are of our copy |
| Licence | MIT or public domain (your choice), text in [LICENSE](LICENSE) |
| Size | 280,536 bytes |
| SHA-256 `stb_image.h` | `a5bc29c9b1d06fde1e0bbba60544df9c7165971f586ff02080502be323250e14` |

`Source/Render/ImageDecode.cpp` defines `STB_IMAGE_IMPLEMENTATION` (PNG, JPEG and HDR only).

Local changes; the JPEG one and the HDR check of a zero-length run are as stb_image has them upstream since v2.28:

- A JPEG file whose Huffman table has more than 256 codes is refused, so the read does not write past the table
  ([patch file](../patches/stb/0001-jpeg-table-of-more-than-256-codes.patch)).
- An HDR picture that ends early is refused: inside a row (before, the read of that row never ended), with rows or pixels
  missing, or before its last values (before, it loaded as a black or wrong picture)
  ([patch file](../patches/stb/0001-hdr-file-that-ends-inside-a-row.patch)).
