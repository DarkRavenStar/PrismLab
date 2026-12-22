# stb_image

| Item | Value |
|---|---|
| What | PNG/JPEG/HDR/... image decoder, one C header |
| Version | v2.27 (`stb_image.h`) |
| Source | https://github.com/nothings/stb; vendored single header with local changes (below); size and SHA-256 are of our copy |
| Licence | MIT or public domain (your choice), text in [LICENSE](LICENSE) |
| Size | 279,501 bytes |
| SHA-256 `stb_image.h` | `33b65e0d9e9645ff61783e5bea4c150c50e2aea5c3f997e36204bdb25d28dd96` |

`Source/Render/ImageDecode.cpp` defines `STB_IMAGE_IMPLEMENTATION` (PNG, JPEG and HDR only).

Local changes, both as stb_image has them upstream since v2.28:

- A JPEG file whose Huffman table has more than 256 codes is refused, so the read does not write past the table
  ([patch file](../patches/stb/0001-jpeg-table-of-more-than-256-codes.patch)).
- An HDR picture that ends inside a row is refused; before, the read of that row never ended
  ([patch file](../patches/stb/0001-hdr-file-that-ends-inside-a-row.patch)).
