# Third-party notices

PrismLab is released under the MIT licence ([LICENSE](../LICENSE)).
It uses the following third-party code.
The submodules under [`ThirdParty/`](../ThirdParty) are cloned with `git clone --recursive`.
Their licence links point to the upstream file at the pinned commit, because GitHub does not browse submodule paths.
The single-file libraries and fonts are vendored in the repository.

| Component | Where | Version | Licence | Licence text |
|---|---|---|---|---|
| SDL3 | [`ThirdParty/sdl`](../ThirdParty/sdl) (submodule) | main, commit dedb925 | zlib | [LICENSE.txt at dedb925](https://github.com/libsdl-org/SDL/blob/dedb92548627be99a51e2e064f645ac5c7ce6515/LICENSE.txt) |
| Dear ImGui (docking branch) | [`ThirdParty/imgui`](../ThirdParty/imgui) (submodule) | v1.93.0-docking | MIT | [LICENSE.txt at b916186](https://github.com/ocornut/imgui/blob/b916186e66aa3c02b72c6ca17455516512ed8049/LICENSE.txt) |
| glslang | [`ThirdParty/glslang`](../ThirdParty/glslang) (submodule) | 15.4.0 | BSD-3-Clause and others, per its LICENSE.txt | [LICENSE.txt at 8a85691](https://github.com/KhronosGroup/glslang/blob/8a85691a0740d390761a1008b4696f57facd02c4/LICENSE.txt) |
| doctest | [`ThirdParty/doctest`](../ThirdParty/doctest) (submodule) | v2.5.3 | MIT | [LICENSE.txt at 2d0a935](https://github.com/doctest/doctest/blob/2d0a9359a60c51affe2a9bebb1be1dca47868151/LICENSE.txt) |
| mimalloc | [`ThirdParty/mimalloc`](../ThirdParty/mimalloc) (submodule) | v2.1.2 | MIT | [LICENSE at 43ce4bd](https://github.com/microsoft/mimalloc/blob/43ce4bd7fd34bcc730c1c7471c99995597415488/LICENSE) |
| clang-format | [`ThirdParty/clang-format`](../ThirdParty/clang-format) (the licence text; the program itself is only in the Windows archives) | 19.1.5, the copy of Visual Studio 2022 | Apache-2.0 with LLVM exceptions | [ThirdParty/clang-format/LICENSE.TXT](../ThirdParty/clang-format/LICENSE.TXT) |
| cgltf | [`ThirdParty/cgltf`](../ThirdParty/cgltf) | v1.15, with [two local patches](../ThirdParty/Patches/README.md) | MIT | [ThirdParty/cgltf/LICENSE](../ThirdParty/cgltf/LICENSE) |
| stb_image | [`ThirdParty/stb`](../ThirdParty/stb) | v2.27, with [two](../ThirdParty/Patches/stb/0002-jpeg-table-of-more-than-256-codes.patch) [local patches](../ThirdParty/Patches/stb/0001-hdr-file-that-ends-inside-a-row.patch) | MIT or public domain | [ThirdParty/stb/LICENSE](../ThirdParty/stb/LICENSE) |
| tinyexr | [`ThirdParty/tinyexr`](../ThirdParty/tinyexr) | 2024 copy, with ten local patches: [1](../ThirdParty/Patches/tinyexr/0001-damaged-tiled-files.patch), [2](../ThirdParty/Patches/tinyexr/0002-rows-of-files-written-bottom-up.patch), [3](../ThirdParty/Patches/tinyexr/0003-failed-decode-frees-what-it-holds.patch), [4](../ThirdParty/Patches/tinyexr/0004-block-count-of-the-picture.patch), [5](../ThirdParty/Patches/tinyexr/0005-narrow-piz-tiles.patch), [6](../ThirdParty/Patches/tinyexr/0006-last-run-of-a-piz-block.patch), [7](../ThirdParty/Patches/tinyexr/0007-lengths-of-damaged-blocks.patch), [8](../ThirdParty/Patches/tinyexr/0008-not-enough-memory-for-the-picture.patch), [9](../ThirdParty/Patches/tinyexr/0009-large-and-small-tiles.patch), [10](../ThirdParty/Patches/tinyexr/0010-integer-channels-and-several-parts.patch) | BSD-3-Clause | [ThirdParty/tinyexr/LICENSE.txt](../ThirdParty/tinyexr/LICENSE.txt) (from the top of `tinyexr.h`) |
| miniz | [`ThirdParty/miniz`](../ThirdParty/miniz) | 2.1.0 (`MZ_VERSION` "10.1.0" in `miniz.h`) | MIT (one part also public domain, Unlicense) | [ThirdParty/miniz/LICENSE.txt](../ThirdParty/miniz/LICENSE.txt) (from `miniz.c`) |
| Tracy profiler client | [`ThirdParty/tracy`](../ThirdParty/tracy) (the client sources `public/` and the licence texts) | [v0.14.1](https://github.com/wolfpld/tracy/releases/tag/v0.14.1), unchanged copy of the release's source archive | BSD-3-Clause (bundled code: see the notes) | [ThirdParty/tracy/LICENSE](../ThirdParty/tracy/LICENSE) |
| FreeType | [`ThirdParty/freetype`](../ThirdParty/freetype) | 2.14.3 | FreeType Licence (FTL) | [ThirdParty/freetype/FTL.TXT](../ThirdParty/freetype/FTL.TXT) |
| xxHash (XXH3) | [`ThirdParty/xxhash`](../ThirdParty/xxhash) | 0.8.2 (commit 1864a50) | BSD-2-Clause | [ThirdParty/xxhash/LICENSE](../ThirdParty/xxhash/LICENSE) |
| zstd (engine::compress, and the KTX2 reader of libktx) | [`ThirdParty/zstd`](../ThirdParty/zstd) | 1.5.7 | BSD-3-Clause (dual with GPLv2; PrismLab uses it under BSD) | [ThirdParty/zstd/LICENSE](../ThirdParty/zstd/LICENSE) |
| meshoptimizer | [`ThirdParty/meshoptimizer`](../ThirdParty/meshoptimizer) | 1.2 (commit 9d9890c) | MIT | [ThirdParty/meshoptimizer/LICENSE.md](../ThirdParty/meshoptimizer/LICENSE.md) |
| MikkTSpace | [`ThirdParty/mikktspace`](../ThirdParty/mikktspace) | 2011 reference implementation, upstream commit `3e895b4`, with one local patch (see the notes) | zlib | [ThirdParty/mikktspace/LICENSE.txt](../ThirdParty/mikktspace/LICENSE.txt) (from the top of `mikktspace.h`) |
| msdfgen | [`ThirdParty/msdfgen`](../ThirdParty/msdfgen) | 1.13 | MIT | [ThirdParty/msdfgen/LICENSE.txt](../ThirdParty/msdfgen/LICENSE.txt) |
| stb_truetype | [`ThirdParty/stb_truetype`](../ThirdParty/stb_truetype) | 1.25 | MIT or public domain | [ThirdParty/stb_truetype/LICENSE.txt](../ThirdParty/stb_truetype/LICENSE.txt) (from the end of `stb_truetype.h`) |
| Vulkan headers (Khronos `Vulkan-Headers`) | [`ThirdParty/vulkan/include`](../ThirdParty/vulkan/include) | vulkan-sdk-1.4.335.0 (2fa20342) | Apache-2.0 | [ThirdParty/vulkan/LICENSE.md](../ThirdParty/vulkan/LICENSE.md) |
| volk (zeux/volk) | [`ThirdParty/volk`](../ThirdParty/volk) | vulkan-sdk-1.4.335.0 (4f3bcee7) | MIT | [ThirdParty/volk/LICENSE.md](../ThirdParty/volk/LICENSE.md) |
| VulkanMemoryAllocator (AMD GPUOpen) | [`ThirdParty/vma`](../ThirdParty/vma) | 3.3.0 (1d8f600f), with a `vmaCalculateLazilyAllocatedBytes` addition to upstream | MIT | [ThirdParty/vma/LICENSE.txt](../ThirdParty/vma/LICENSE.txt) |
| OffsetAllocator (sebbbi/OffsetAllocator) | [`ThirdParty/offset_allocator`](../ThirdParty/offset_allocator) | git 3610a737, with four fixes (allocation count, 16-bit nodes, maximum size, header guard), plus one local patch (see the notes) | MIT | [ThirdParty/offset_allocator/LICENSE](../ThirdParty/offset_allocator/LICENSE) |
| bc7enc_rdo (BC7 encoder `bc7enc`, BC4/BC5 encoder `rgbcx`, BC7 decoder `bc7decomp`) | [`ThirdParty/bc7enc_rdo`](../ThirdParty/bc7enc_rdo) | copy of upstream [richgel999/bc7enc_rdo](https://github.com/richgel999/bc7enc_rdo) at commit `e6990bc` (see the notes) | MIT or public domain (your choice) | [ThirdParty/bc7enc_rdo/LICENSE](../ThirdParty/bc7enc_rdo/LICENSE) |
| astcenc (ASTC encoder and decoder, library sources only) | [`ThirdParty/astcenc`](../ThirdParty/astcenc) | 5.3.0, [ARM-software/astc-encoder commit bf32abd0](https://github.com/ARM-software/astc-encoder/tree/bf32abd05eccaf3042170b2a85cebdf0bfee5873) | Apache-2.0 | [ThirdParty/astcenc/LICENSE.txt](../ThirdParty/astcenc/LICENSE.txt) |
| libktx (KTX2 reader; no Basis Universal transcoder) | [`ThirdParty/libktx`](../ThirdParty/libktx) | 4.4.2, [KhronosGroup/KTX-Software commit 4d6fc70e](https://github.com/KhronosGroup/KTX-Software/tree/4d6fc70eaf62ad0558e63e8d97eb9766118327a6), with two local patches (see the notes) | Apache-2.0 (dfdutils: see its LICENSE) | [ThirdParty/libktx/LICENSE.md](../ThirdParty/libktx/LICENSE.md), [Apache-2.0.txt](../ThirdParty/libktx/Apache-2.0.txt) |
| MaterialX (MaterialXCore and MaterialXFormat, with the pugixml 1.9 it carries) | [`ThirdParty/materialx`](../ThirdParty/materialx) | [Version pin](../Cmake/MaterialXVersion.cmake), [AcademySoftwareFoundation/MaterialX tag v1.39.5, commit 7b64921e](https://github.com/AcademySoftwareFoundation/MaterialX/tree/7b64921ef1d42f2d57871e9d2c43dc11f041f26b) | Apache-2.0 (pugixml: MIT) | [ThirdParty/materialx/LICENSE](../ThirdParty/materialx/LICENSE), [THIRD-PARTY.md](../ThirdParty/materialx/THIRD-PARTY.md) |
| RenderDoc in-application API header | [`ThirdParty/renderdoc/renderdoc_app.h`](../ThirdParty/renderdoc/renderdoc_app.h) | RenderDoc 1.46, unchanged copy of the header the installer ships | MIT | [ThirdParty/renderdoc/LICENSE.txt](../ThirdParty/renderdoc/LICENSE.txt) (from the top of `renderdoc_app.h`) |
| Noto Sans | [`ThirdParty/fonts`](../ThirdParty/fonts) | 2022 | SIL Open Font License 1.1 | [ThirdParty/fonts/OFL.txt](../ThirdParty/fonts/OFL.txt) |
| Cascadia Code | `ThirdParty/fonts` | see below | SIL Open Font License 1.1 (upstream) | [ThirdParty/fonts/OFL.txt](../ThirdParty/fonts/OFL.txt) |

The Android build also uses the Android SDK and NDK and the Gradle wrapper that SDL's project generator creates; none of them is stored in the repository.

## Notes

- **DirectX Shader Compiler**:
  The LLVM-based [DXC project](https://github.com/microsoft/DirectXShaderCompiler) is distributed under the University of Illinois Open Source License; see its licence, [ThirdParty/dxc/LICENSE.TXT](../ThirdParty/dxc/LICENSE.TXT) ([upstream at 8f55958](https://github.com/microsoft/DirectXShaderCompiler/blob/8f5595872e158796195d1b5526761b5a4216bf40/LICENSE.TXT)).
  The Windows editor zip includes `dxcompiler.dll` and `dxil.dll`; the editor uses the `dxil.dll` of an installed Windows SDK first and the packed one when no SDK copy is found.
  `dxil.dll` is Microsoft's, from the redistributable files of the Windows SDK (`Redist/D3D`), and not open source: the [Microsoft Software License Terms](../ThirdParty/dxc/LICENSE-MS.txt) apply to it, and who uses or passes on the packed file accepts them.
  The licence of PrismLab does not cover that file.
- **Microsoft Visual C++ runtime**:
  The Windows archives hold the runtime DLLs that the programs import (`msvcp140*.dll`, `vcruntime140*.dll`), unchanged copies from the redistributable files of Visual Studio 2022 (`VC/Redist`).
  They are Microsoft's and not open source; Microsoft lists them as [files that a program may carry](https://learn.microsoft.com/en-us/visualstudio/releases/2022/redistribution#visual-c-runtime-files).
  The licence of PrismLab does not cover them.
- **Tracy (`v0.14.1`)**:
  - Upstream [wolfpld/tracy](https://github.com/wolfpld/tracy), Copyright (c) 2017–2026 Bartosz Taudul
  - Bundles `libbacktrace` (BSD-3-Clause, [LICENSE](../ThirdParty/tracy/public/libbacktrace/LICENSE)) and `rpmalloc` (public domain)
  - Also carries LZ4 (BSD-2-Clause), `moodycamel::ConcurrentQueue` (BSD-2-Clause) and `SPSCQueue` (MIT): [LICENSE-bundled-code.txt](../ThirdParty/tracy/LICENSE-bundled-code.txt), copied from the top of those files
- **SDL3**:
  - Carries HIDAPI (used under its original licence, [LICENSE-orig.txt](https://github.com/libsdl-org/SDL/blob/dedb92548627be99a51e2e064f645ac5c7ce6515/src/hidapi/LICENSE-orig.txt)) and `yuv2rgb` (BSD-3-Clause, [LICENSE](https://github.com/libsdl-org/SDL/blob/dedb92548627be99a51e2e064f645ac5c7ce6515/src/video/yuv2rgb/LICENSE))
- **MaterialX**:
  - Copyright Contributors to the MaterialX Project
  - Includes `MaterialXCore`, `MaterialXFormat`, `PugiXML`, and `libraries/stdlib/stdlib_defs.mtlx` (no shader-gen or renderer files)
- **Vulkan Headers & volk**:
  - Header-only Vulkan definitions (`volk` loads entry points at runtime from SDL's Vulkan loader)
- **OffsetAllocator**:
  - Includes the four fixes and a local `MemoryCallbacks` patch ([ThirdParty/Patches/offset_allocator](../ThirdParty/Patches/offset_allocator/0001-fixes-and-memory-callbacks.patch)) so the Vulkan backend allocates node arrays through `DeviceDesc::m_Allocator`
- **libktx**:
  - Includes two local patches:
    - [1](../ThirdParty/Patches/libktx/0001-unreadable-header-frees-the-stream.patch): `ktxTexture2_constructFromStream` ([`ThirdParty/libktx/lib/texture2.c`](../ThirdParty/libktx/lib/texture2.c)) destructs the stream when the header cannot be read, so a truncated file does not leak the memory stream that `ktxTexture2_CreateFromMemory` built
    - [2](../ThirdParty/Patches/libktx/0002-include-path-in-capitals.patch): the path of one include in `lib/miniz_wrapper.cpp`
- **MikkTSpace**:
  - Includes a local patch ([ThirdParty/Patches/mikktspace](../ThirdParty/Patches/mikktspace/0001-shift-by-32-in-the-sorts.patch)): the random-seed rotate in the two sorts of `mikktspace.c` (`QuickSort`, `QuickSortEdges`) shifts by `(32-t)&31`, not `32-t`, so a shift by 32 (undefined behaviour) cannot happen.
    The result is unchanged, see [ThirdParty/mikktspace/README.md](../ThirdParty/mikktspace/README.md)
- **VulkanMemoryAllocator**:
  - Includes the `vmaCalculateLazilyAllocatedBytes` addition ([ThirdParty/Patches/vma](../ThirdParty/Patches/vma/0001-calculate-lazily-allocated-bytes.patch))
- **Local patch files**:
  - Local changes to bundled libraries are listed here, most with a patch file in [ThirdParty/Patches](../ThirdParty/Patches/README.md) and the steps to apply it again after an update; `Tools/CheckRepository.py --rule patches` checks that each patch is applied.
- **Texture & Mesh Codecs**:
  - `bc7enc_rdo`:
    Copyright (c) 2020–2021 Richard Geldreich, Jr. (BC7, BC4/BC5 encoders and decoder only)
  - `astcenc`: Copyright 2011–2025 Arm Limited (library sources only)
  - `libktx`:
    Copyright The Khronos Group Inc. (KTX2 reader only; [`Source/Render/KTXShim`](../Source/Render/KTXShim) maps miniz to [`ThirdParty/miniz`](../ThirdParty/miniz))
  - `meshoptimizer`: Copyright (c) 2016–2026 Arseny Kapoulkine
  - `MikkTSpace`: Copyright (c) 2011 Morten S. Mikkelsen
  - `tinyexr`:
    BSD-3-Clause OpenEXR notices plus embedded public-domain miniz v1.15
- **Core Compression & Hashing**:
  - `zstd` (`1.5.7`): Copyright Meta Platforms, Inc. and affiliates (`lib/{common,compress,decompress}` only)
  - `xxHash` (`0.8.2`): Copyright (c) 2012–2023 Yann Collet (compiled in [`Source/Core/Hash.cpp`](../Source/Core/Hash.cpp))
- **Text & Fonts**:
  - `FreeType` (`2.14.3`):
    Copyright (c) 2026 The FreeType Project (outline loading only: TrueType and CFF)
  - `msdfgen` (`1.13`): Copyright (c) 2014–2025 Viktor Chlumsky (generator only)
  - `stb_truetype` (`1.25`): Copyright (c) 2017 Sean Barrett
  - `FreeType`:
    Upstream https://gitlab.freedesktop.org/freetype/freetype, commit `0a0221a1347e2f1e07c395263540026e9a0aa7c7`; FreeType Licence (BSD-like), also see [LICENSE.TXT](../ThirdParty/freetype/LICENSE.TXT).
    Glyph outlines and metrics for the atlas are loaded by [FreeTypeFont.cpp](../Source/UI/FreeTypeFont.cpp).
    - Built:
      `src/base` (ftbase, ftbbox, ftdebug, ftglyph, ftinit, ftsystem), `truetype`, `sfnt`, `psnames`, `cff`, `psaux`, `pshinter`, plus `src/base/ftbitmap.c` and `src/base/ftmm.c`.
    - Two local changes:
      `include/freetype/config/ftmodule.h` lists only those drivers (no renderers), and `ftoption.h` leaves `FT_CONFIG_OPTION_USE_ZLIB` off (no gzip or WOFF fonts; [patch file](../ThirdParty/Patches/freetype/0001-no-zlib.patch), `ftmodule.h` has none).
  - `msdfgen`:
    Upstream https://github.com/Chlumsky/msdfgen, commit `1874bcf7d9624ccc85b4bc9a85d78116f690f35b` (upstream tag `v1.13`).
    An unmodified trimmed copy of upstream `core/` without `export-svg.*` and `save-*.*`, and `msdfgen.h` without their includes; only the distance field generator is used.
    Compiled as `engine_msdfgen` with `MSDFGEN_PUBLIC=` and `MSDFGEN_USE_CPP11`, without the engine's warning flags.
  - `stb_truetype`:
    Upstream https://github.com/nothings/stb. The alternative outline source (`FontSettings::m_OutlineBackend = STB_TRUETYPE`) supplies TrueType glyph outlines and metrics; its kerning is used with both outline sources.
    No rasterising. `stb_truetype.h` (195,472 bytes, SHA-256 `b45fcddfd6453f813962e0a75a10ee9c3c27a913966d50e1bdd4f8891ccf5204`) is compiled in `MSDFAtlas.cpp` only, with `STBTT_STATIC`.
  - No shipped font needs FreeType:
    Noto Sans (Regular and Bold) and Cascadia Code are TrueType fonts with `glyf` outlines and no CFF table, which `stb_truetype` also loads.
    FreeType is the default outline loader (`FontSettings::m_OutlineBackend`), not a requirement of a font.
    The tests run both loaders on `NotoSans-Regular.ttf` only, so `stb_truetype` on Cascadia Code (a variable font with an `fvar` table) is not tested.
  - `Noto Sans`: Copyright 2022 The Noto Project Authors (SIL OFL 1.1)
  - `Cascadia Code` (`v2407.24`):
    Copyright (c) 2019–Present Microsoft Corporation (SIL OFL 1.1)
- **OpenPBR Naming**:
  - Material node names follow [OpenPBR](https://academysoftwarefoundation.github.io/OpenPBR/); no OpenPBR source code is included.

## Bundled showcase assets and sample models

Six **CC0 1.0 Public Domain** showcase assets are bundled in [`Assets/`](../Assets), so a fresh clone can load PBR models and outdoor and studio IBL without extra downloads:

| Asset | Source | Licence | Credit |
|---|---|---|---|
| [`Assets/Courtyard.exr`](../Assets/Courtyard.exr) | [Blender studio lights](https://projects.blender.org/blender/blender/src/branch/main/release/datafiles/studiolights/world/courtyard.exr) | CC0 1.0 | Public domain outdoor courtyard environment map from Blender |
| [`Assets/Studio.exr`](../Assets/Studio.exr) | [Blender studio lights](https://projects.blender.org/blender/blender/src/branch/main/release/datafiles/studiolights/world/studio.exr) | CC0 1.0 | Public domain studio environment map from Blender |
| [`Assets/ClearCoatCarPaint.glb`](../Assets/ClearCoatCarPaint.glb) | [KhronosGroup/glTF-Sample-Assets](https://github.com/KhronosGroup/glTF-Sample-Assets/tree/e72fc5d446c68161c1c88501b2798adad83480d3/Models/ClearCoatCarPaint) | CC0 1.0 | Public domain |
| [`Assets/ToyCar.glb`](../Assets/ToyCar.glb) | [KhronosGroup/glTF-Sample-Assets](https://github.com/KhronosGroup/glTF-Sample-Assets/tree/e72fc5d446c68161c1c88501b2798adad83480d3/Models/ToyCar) | CC0 1.0 | Public domain |
| [`Assets/FlightHelmet_1k.glb`](../Assets/FlightHelmet_1k.glb) | [KhronosGroup/glTF-Sample-Assets](https://github.com/KhronosGroup/glTF-Sample-Assets/tree/e72fc5d446c68161c1c88501b2798adad83480d3/Models/FlightHelmet) | CC0 1.0 | Public domain; model by Gary Hsu (conversion from Maya), repacked with 1024x1024 textures |
| [`Assets/SciFiHelmet_1k.glb`](../Assets/SciFiHelmet_1k.glb) | [KhronosGroup/glTF-Sample-Assets](https://github.com/KhronosGroup/glTF-Sample-Assets/tree/e72fc5d446c68161c1c88501b2798adad83480d3/Models/SciFiHelmet) | CC0 1.0 | Public domain; repacked with 1024x1024 textures |

Optional tests read models from a local clone of [KhronosGroup/glTF-Sample-Assets](https://github.com/KhronosGroup/glTF-Sample-Assets).
Its `Models` folder is set in row `gltf_samples` of the untracked `Deps.local.tsv` or in the environment variable `PRISMLAB_GLTF_SAMPLES`; nothing is downloaded by a build or test.
The licences below are the ones in each model's `LICENSE.md` and `README.md` in that repository (at commit [e72fc5d](https://github.com/KhronosGroup/glTF-Sample-Assets/tree/e72fc5d446c68161c1c88501b2798adad83480d3/Models)).

| Model | Used by | Licence | Credit |
|---|---|---|---|
| [FlightHelmet](https://github.com/KhronosGroup/glTF-Sample-Assets/tree/e72fc5d446c68161c1c88501b2798adad83480d3/Models/FlightHelmet) | screenshots, import test | CC0 1.0 | Public domain; model by Gary Hsu (conversion from Maya), as the sample assets credit it |
| [WaterBottle](https://github.com/KhronosGroup/glTF-Sample-Assets/tree/e72fc5d446c68161c1c88501b2798adad83480d3/Models/WaterBottle) | screenshots, import test | CC0 1.0 | Public domain; created by Microsoft, as the sample assets credit it |
| [Avocado](https://github.com/KhronosGroup/glTF-Sample-Assets/tree/e72fc5d446c68161c1c88501b2798adad83480d3/Models/Avocado) | import test | CC0 1.0 | Public domain; created by Microsoft, as the sample assets credit it |
| [BoomBox](https://github.com/KhronosGroup/glTF-Sample-Assets/tree/e72fc5d446c68161c1c88501b2798adad83480d3/Models/BoomBox) | import test | CC0 1.0 | Public domain; created by Microsoft, as the sample assets credit it |
| [Box](https://github.com/KhronosGroup/glTF-Sample-Assets/tree/e72fc5d446c68161c1c88501b2798adad83480d3/Models/Box) | import test only | CC BY 4.0 | (c) 2017 Cesium, [CC BY 4.0](https://creativecommons.org/licenses/by/4.0/legalcode) |
| [BoxTextured](https://github.com/KhronosGroup/glTF-Sample-Assets/tree/e72fc5d446c68161c1c88501b2798adad83480d3/Models/BoxTextured) | import test only | CC BY 4.0 with trademark limitations (the Cesium logo on it is a Cesium trademark) | (c) 2017 Cesium |
| [MetalRoughSpheres](https://github.com/KhronosGroup/glTF-Sample-Assets/tree/e72fc5d446c68161c1c88501b2798adad83480d3/Models/MetalRoughSpheres) | import test only | CC BY 4.0 | (c) 2017 Analytical Graphics, Inc.; Ed Mackey, [CC BY 4.0](https://creativecommons.org/licenses/by/4.0/legalcode) |

CC0 asks for no credit; it is given anyway.
The three CC BY models are not shown in any screenshot and are not redistributed; if a render of one is ever published, keep the credit in its caption.
DamagedHelmet is not used: its sample README credits an earlier version under CC BY-NC 4.0.

The editor screenshots in [`Docs/Screenshots`](Screenshots) are captures of PrismLab itself, made with its `--screenshot` mode, and the renders of the primitive scenes are generated by the program.

## Zig stub libraries

[`Cmake/Toolchain/ZigStubLibs/`](../Cmake/Toolchain/ZigStubLibs) holds three tiny hand-made files (`mincore.lib`, `libmincore.a`, `libmincore.dll.a`, 72 bytes each) that contain no third-party code; see its [README](BUILDING.md#zig-stub-libraries).
