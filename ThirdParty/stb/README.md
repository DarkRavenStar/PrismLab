# stb_image

| Item | Value |
|---|---|
| What | PNG/JPEG/HDR/... image decoder, one C header |
| Version | v2.27 (`stb_image.h`) |
| Source | https://github.com/nothings/stb; vendored single header with one local change (below); size and SHA-256 are of our copy |
| Licence | MIT or public domain (your choice), text in [LICENSE](LICENSE) |
| Size | 279,375 bytes |
| SHA-256 `stb_image.h` | `37201e1e5f4ed8d2b02e0d6a3674a51809171db4d529f1904a842bf5ad6ca260` |

`Source/Render/ImageDecode.cpp` defines `STB_IMAGE_IMPLEMENTATION` (PNG, JPEG and HDR only).

Local change: an HDR picture that ends inside a row is refused; before, the read of that row never ended.
The change is the one stb_image has upstream since v2.28; its text is in
[the patch file](../patches/stb/0001-hdr-file-that-ends-inside-a-row.patch).
