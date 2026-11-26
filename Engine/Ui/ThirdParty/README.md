# Engine/Ui third-party code

| Item | Version | Source | Licence | What is used |
|---|---|---|---|---|
| msdfgen | 1.13 (commit `1874bcf7d9624ccc85b4bc9a85d78116f690f35b`) | https://github.com/Chlumsky/msdfgen | MIT, [msdfgen/LICENSE.txt](msdfgen/LICENSE.txt) | `core/` and `msdfgen.h`: the distance field generator. Font loading, image saving and SVG export are not included. |
| FreeType | 2.14.3 (commit `0a0221a1347e2f1e07c395263540026e9a0aa7c7`) | https://gitlab.freedesktop.org/freetype/freetype, via the copy the Godot engine vendors | FreeType Licence (BSD-like), [freetype/FTL.TXT](freetype/FTL.TXT) and [freetype/LICENSE.TXT](freetype/LICENSE.TXT) | Glyph outlines and metrics for the atlas ([FreeTypeFont.cpp](../FreeTypeFont.cpp)). Built: `src/base` (ftbase, ftbbox, ftdebug, ftglyph, ftinit, ftsystem), `truetype`, `sfnt`, `psnames`, `cff`, `psaux`, `pshinter`. Plus `ftbitmap.c` and `ftmm.c` of `src/base`. Two local changes: `include/freetype/config/ftmodule.h` lists only those drivers (no renderers), and `ftoption.h` leaves `FT_CONFIG_OPTION_USE_ZLIB` off (no gzip or WOFF fonts). Credit line required by the FTL: see THIRD_PARTY_NOTICES.md. |
| stb_truetype | 1.25 | https://github.com/nothings/stb | MIT or public domain, end of [stb_truetype/stb_truetype.h](stb_truetype/stb_truetype.h) | The alternative outline source (`FontSettings::m_OutlineBackend = STB_TRUETYPE`), kept beside FreeType: glyph outlines and metrics of TrueType files; its kerning is used with both outline sources. No rasterising. |

`msdfgen` is the unmodified trimmed copy that the Godot engine ships (its `core/` files without `export-svg.*` and `save-*.*`, and an `msdfgen.h` without the includes of those files).
It is compiled as the target `engine_msdfgen` with `MSDFGEN_PUBLIC=` and `MSDFGEN_USE_CPP11`, and without the engine's warning flags.
`stb_truetype.h` (195,472 bytes, SHA-256 `b45fcddfd6453f813962e0a75a10ee9c3c27a913966d50e1bdd4f8891ccf5204`) is compiled in `MsdfAtlas.cpp` only, with `STBTT_STATIC`.
