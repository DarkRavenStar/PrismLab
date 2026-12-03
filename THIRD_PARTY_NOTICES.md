# Third-party notices

PrismLab is released under the MIT licence ([LICENSE](LICENSE)).
It uses the following third-party code.
The submodules under `thirdparty/` are cloned with `git clone --recursive`; their licence links point to the upstream file at the pinned commit, because GitHub does not browse submodule paths; the single-file libraries and fonts are vendored in the repository.

| Component | Where | Version | Licence | Licence text |
|---|---|---|---|---|
| SDL3 | `thirdparty/sdl` (submodule) | main, commit dedb925 (2026-10-25; first with OpenHarmony) | zlib | [LICENSE.txt at dedb925](https://github.com/libsdl-org/SDL/blob/dedb92548627be99a51e2e064f645ac5c7ce6515/LICENSE.txt) |
| Dear ImGui (docking branch) | `thirdparty/imgui` (submodule) | v1.93.0-docking | MIT | [LICENSE.txt at b916186](https://github.com/ocornut/imgui/blob/b916186e66aa3c02b72c6ca17455516512ed8049/LICENSE.txt) |
| glslang | `thirdparty/glslang` (submodule) | 15.4.0 | BSD-3-Clause and others, per its LICENSE.txt | [LICENSE.txt at 8a85691](https://github.com/KhronosGroup/glslang/blob/8a85691a0740d390761a1008b4696f57facd02c4/LICENSE.txt) |
| doctest | `thirdparty/doctest` (submodule) | v2.5.3 | MIT | [LICENSE.txt at 2d0a935](https://github.com/doctest/doctest/blob/2d0a9359a60c51affe2a9bebb1be1dca47868151/LICENSE.txt) |
| mimalloc | `thirdparty/mimalloc` (submodule) | v2.1.2 | MIT | [LICENSE at 43ce4bd](https://github.com/microsoft/mimalloc/blob/43ce4bd7fd34bcc730c1c7471c99995597415488/LICENSE) |
| cgltf | `thirdparty/cgltf` | v1.15 | MIT | [thirdparty/cgltf/LICENSE](thirdparty/cgltf/LICENSE) |
| stb_image | `thirdparty/stb` | v2.27 | MIT or public domain | [thirdparty/stb/LICENSE](thirdparty/stb/LICENSE) |
| tinyexr | `thirdparty/tinyexr` | 2024 copy | BSD-3-Clause | top of [thirdparty/tinyexr/tinyexr.h](thirdparty/tinyexr/tinyexr.h) |
| miniz | `thirdparty/miniz` | 2.1.0 | public domain (Unlicense) | end of [thirdparty/miniz/miniz.c](thirdparty/miniz/miniz.c) |
| Tracy profiler client | `thirdparty/tracy` (the client sources `public/` and the licence) | [v0.14.1](https://github.com/wolfpld/tracy/releases/tag/v0.14.1), unchanged copy of the release's source archive | BSD-3-Clause (bundled code: see the notes) | [thirdparty/tracy/LICENSE](thirdparty/tracy/LICENSE) |
| FreeType | `Engine/Ui/ThirdParty/freetype` | 2.14.3 | FreeType Licence (FTL) | [Engine/Ui/ThirdParty/freetype/FTL.TXT](Engine/Ui/ThirdParty/freetype/FTL.TXT) |
| xxHash (XXH3) | `Engine/Core/ThirdParty/xxhash` | 0.8.2 (commit 1864a50) | BSD-2-Clause | [Engine/Core/ThirdParty/xxhash/LICENSE](Engine/Core/ThirdParty/xxhash/LICENSE) |
| zstd (engine::compress, and the KTX2 reader of libktx) | `Engine/Compress/ThirdParty/zstd` | 1.5.7 | BSD-3-Clause (dual with GPLv2; PrismLab uses it under BSD) | [Engine/Compress/ThirdParty/zstd/LICENSE](Engine/Compress/ThirdParty/zstd/LICENSE) |
| meshoptimizer | `thirdparty/meshoptimizer` | 1.2 (commit 9d9890c) | MIT | [thirdparty/meshoptimizer/LICENSE.md](thirdparty/meshoptimizer/LICENSE.md) |
| MikkTSpace | `thirdparty/mikktspace` | 2011 reference implementation | zlib | top of [thirdparty/mikktspace/mikktspace.h](thirdparty/mikktspace/mikktspace.h) |
| msdfgen | `Engine/Ui/ThirdParty/msdfgen` | 1.13 | MIT | [Engine/Ui/ThirdParty/msdfgen/LICENSE.txt](Engine/Ui/ThirdParty/msdfgen/LICENSE.txt) |
| stb_truetype | `Engine/Ui/ThirdParty/stb_truetype` | 1.25 | MIT or public domain | end of [Engine/Ui/ThirdParty/stb_truetype/stb_truetype.h](Engine/Ui/ThirdParty/stb_truetype/stb_truetype.h) |
| Vulkan headers (Khronos `Vulkan-Headers`) | `thirdparty/vulkan/include` | vulkan-sdk-1.4.335.0 (2fa20342), copied from Godot's `thirdparty/vulkan` | Apache-2.0 | [thirdparty/vulkan/LICENSE.md](thirdparty/vulkan/LICENSE.md) |
| volk (zeux/volk) | `thirdparty/volk` | vulkan-sdk-1.4.335.0 (4f3bcee7), copied from Godot | MIT | [thirdparty/volk/LICENSE.md](thirdparty/volk/LICENSE.md) |
| VulkanMemoryAllocator (AMD GPUOpen) | `thirdparty/vma` | 3.3.0 (1d8f600f), Godot's copy: Godot's include patch reverted, its `vmaCalculateLazilyAllocatedBytes` addition kept | MIT | [thirdparty/vma/LICENSE.txt](thirdparty/vma/LICENSE.txt) |
| OffsetAllocator (sebbbi/OffsetAllocator) | `thirdparty/offset_allocator` | git 3610a737, Godot's copy with its four fixes (allocation count, 16-bit nodes, maximum size, header guard), plus one local patch (see the notes) | MIT | [thirdparty/offset_allocator/LICENSE](thirdparty/offset_allocator/LICENSE) |
| bc7enc_rdo (BC7 encoder `bc7enc`, BC4/BC5 encoder `rgbcx`, BC7 decoder `bc7decomp`) | `thirdparty/bc7enc_rdo` | local copy, identical to the Carrot engine's; upstream [richgel999/bc7enc_rdo](https://github.com/richgel999/bc7enc_rdo), submodule commit `e6990bc` (see the notes); Godot uses cvtt for BC instead ([thirdparty/README.md line 137](https://github.com/godotengine/godot/blob/c8256a8ecec068340753869e423dd478c84ef167/thirdparty/README.md#L137), [ConvectionKernels commit 350416da](https://github.com/elasota/ConvectionKernels/tree/350416daa4e98f1c17ffc273b134d0120a2ef230)) | MIT or public domain (your choice) | [thirdparty/bc7enc_rdo/LICENSE](thirdparty/bc7enc_rdo/LICENSE) |
| astcenc (ASTC encoder and decoder, library sources only) | `thirdparty/astcenc` | 5.3.0, [ARM-software/astc-encoder commit bf32abd0](https://github.com/ARM-software/astc-encoder/tree/bf32abd05eccaf3042170b2a85cebdf0bfee5873), copied from Godot's copy ([thirdparty/README.md line 62](https://github.com/godotengine/godot/blob/c8256a8ecec068340753869e423dd478c84ef167/thirdparty/README.md#L62), godot commit c8256a8) | Apache-2.0 | [thirdparty/astcenc/LICENSE.txt](thirdparty/astcenc/LICENSE.txt) |
| libktx (KTX2 reader; no Basis Universal transcoder) | `thirdparty/libktx` | 4.4.2, [KhronosGroup/KTX-Software commit 4d6fc70e](https://github.com/KhronosGroup/KTX-Software/tree/4d6fc70eaf62ad0558e63e8d97eb9766118327a6), copied from Godot's copy ([thirdparty/README.md line 572](https://github.com/godotengine/godot/blob/c8256a8ecec068340753869e423dd478c84ef167/thirdparty/README.md#L572), godot commit c8256a8) | Apache-2.0 (dfdutils: see its LICENSE) | [thirdparty/libktx/LICENSE.md](thirdparty/libktx/LICENSE.md), [Apache-2.0.txt](thirdparty/libktx/Apache-2.0.txt) |
| MaterialX (MaterialXCore and MaterialXFormat, with the pugixml 1.9 it carries) | `thirdparty/materialx` | 1.39.5, [AcademySoftwareFoundation/MaterialX tag v1.39.5, commit 7b64921e](https://github.com/AcademySoftwareFoundation/MaterialX/tree/7b64921ef1d42f2d57871e9d2c43dc11f041f26b) | Apache-2.0 (pugixml: MIT) | [thirdparty/materialx/LICENSE](thirdparty/materialx/LICENSE), [THIRD-PARTY.md](thirdparty/materialx/THIRD-PARTY.md) |
| Noto Sans | `thirdparty/fonts` | 2022 | SIL Open Font License 1.1 | [thirdparty/fonts/OFL.txt](thirdparty/fonts/OFL.txt) |
| Cascadia Code | `thirdparty/fonts` | see below | SIL Open Font License 1.1 (upstream) | [thirdparty/fonts/OFL.txt](thirdparty/fonts/OFL.txt) |

The Android build also uses the Android SDK and NDK and the Gradle wrapper that SDL's project generator creates; none of them is stored in the repository.

## Notes

- Tracy: upstream [wolfpld/tracy](https://github.com/wolfpld/tracy), release tag v0.14.1; the source archive `codeload.github.com/wolfpld/tracy/zip/refs/tags/v0.14.1` had SHA-256 `908f3a2917fa86a247abfcf85dcf04bad1db6986a4d40f94b70512f3e9e98d5b` (GitHub publishes no digest for source archives). Copyright (c) 2017-2026 Bartosz Taudul. The client bundles libbacktrace (BSD-3-Clause, [thirdparty/tracy/public/libbacktrace/LICENSE](thirdparty/tracy/public/libbacktrace/LICENSE)) and rpmalloc (public domain, header of `thirdparty/tracy/public/client/tracy_rpmalloc.cpp`).

- MikkTSpace: upstream [mmikk/MikkTSpace](https://github.com/mmikk/MikkTSpace) (commit: see below). Copyright (C) 2011 by Morten S. Mikkelsen. The copy is the unchanged reference code (the one NVIDIA Falcor, WickedEngine and Blender-derived engines ship).
  Apart from line endings, both files are identical to `thirdparty/MikkTSpace` in a checkout of [jglrxavpok/Carrot](https://github.com/jglrxavpok/Carrot) that records this submodule at commit `3e895b49d05ea07e4c2133156cfa94369e19e409`; the vcpkg port `mikktspace` (version 2020-10-06, port version 3) pins the same commit.
  They were not compared with the upstream repository itself.
- meshoptimizer: upstream [zeux/meshoptimizer 1.2, commit 9d9890c](https://github.com/zeux/meshoptimizer/tree/9d9890c73011d75920af614485296d1e03e95448). Copyright (c) 2016-2026 Arseny Kapoulkine. The copy is the one the Godot engine vendors (all of upstream `src/`).

- FreeType: upstream [freetype 2.14.3, commit 0a0221a](https://gitlab.freedesktop.org/freetype/freetype/-/tree/0a0221a1347e2f1e07c395263540026e9a0aa7c7). Portions of this software are copyright (c) 2026 The FreeType Project (www.freetype.org). All rights reserved. Only the outline-loading part is built (TrueType and CFF drivers); the copy is the one the Godot engine vendors, with a shorter module list.
- xxHash: upstream [Cyan4973/xxHash at 1864a50](https://github.com/Cyan4973/xxHash/tree/1864a50c9b5cf8500d8e9e61ed92aa0dd3772750) (header `xxhash.h` reports 0.8.2). Copyright (C) 2012-2023 Yann Collet. One header, compiled in `Engine/Core/Hash.cpp` with the streaming part off.
- zstd: upstream [facebook/zstd v1.5.7, commit f8745da](https://github.com/facebook/zstd/tree/f8745da6ff1ad1e7bab384bd1f9d742439278e99). Copyright (c) Meta Platforms, Inc. and affiliates. The copy is the `lib/{common,compress,decompress}` folder that the Godot engine vendors; the x86-64 assembly decoder and the multithreading are not built.

- msdfgen: Copyright (c) 2014 - 2025 Viktor Chlumsky; the trimmed copy is the one the Godot engine vendors (generator only). It makes the multi-channel signed distance fields behind the canvas text.
- stb_truetype: Copyright (c) 2017 Sean Barrett (public domain alternative also offered).
- The Vulkan headers are the header files only (`vulkan_core.h`, `vk_platform.h`, `vulkan.h`, `vulkan_android.h`, `vulkan_ohos.h`, `vk_video/`); no Vulkan library is linked: volk loads the entry points at run time from the loader SDL opens.
- OffsetAllocator local patch: the constructor takes optional `MemoryCallbacks` (allocate and free with a user pointer) for its two node arrays, so the native Vulkan backend allocates them from the allocator passed to the device (`DeviceDesc::m_Allocator`); without callbacks it uses `new[]` / `delete[]` as upstream.
  The driver and VMA take the same allocator through `VkAllocationCallbacks` (`Engine/Core` `VulkanAllocationCallbacks.h`).
- Noto Sans: Copyright 2022 The Noto Project Authors (https://github.com/notofonts/latin-greek-cyrillic).
- Cascadia Code: Copyright (c) 2019 - Present, Microsoft Corporation, with Reserved Font Name Cascadia Code.
  The bundled `CascadiaCode.ttf` is `ttf/CascadiaCode.ttf` (the variable font) from the upstream release v2407.24,
  https://github.com/microsoft/cascadia-code/releases/tag/v2407.24 (`CascadiaCode-2407.24.zip`), which is published under the OFL.
- bc7enc_rdo: Copyright (c) 2020-2021 Richard Geldreich, Jr.; only the BC7, BC4/BC5 and decoder sources are included (not the ispc kernel, the RDO code or LodePNG).
  The included files are identical to those in `thirdparty/bc7enc_rdo` of a checkout of [jglrxavpok/Carrot](https://github.com/jglrxavpok/Carrot) that records this submodule at commit `e6990bc11829c072d9f9e37296f3335072aab4e4`.
  They were not compared with the upstream repository itself.
- MaterialX: Copyright Contributors to the MaterialX Project; only `source/MaterialXCore` and `source/MaterialXFormat` (with `External/PugiXML`) are included, unchanged except that their CMakeLists.txt files are left out (`Source/Material/CMakeLists.txt` builds them and configures `Generated.h`). Of the standard data library only `libraries/stdlib/stdlib_defs.mtlx` is included; it is compiled into the program as a byte array so validation knows the standard nodedefs. No shader generation, renderer, pbrlib or bxdf files. Production reference: Blender builds MaterialX into its library set ([build_files/build_environment/cmake/versions.cmake line 526](https://github.com/blender/blender/blob/62bb346af911fa00a5e576d0830f6e115e36333c/build_files/build_environment/cmake/versions.cmake#L526), version 1.38.8 there).
- astcenc: Copyright 2011-2025 Arm Limited; only the library sources are included (not the command line tool or its image loaders).
- libktx: Copyright The Khronos Group Inc.; reader only (the writer, `Source/Render/TextureKtx2Writer.cpp`, is our own), the Basis Universal transcoder is not included, and `Source/Render/KtxShim` maps its miniz include to the vendored miniz. zstd: Copyright Meta Platforms, Inc. Production reference: Godot ships the same libktx, zstd and astcenc versions (godot commit [c8256a8](https://github.com/godotengine/godot/tree/c8256a8ecec068340753869e423dd478c84ef167), [thirdparty/README.md](https://github.com/godotengine/godot/blob/c8256a8ecec068340753869e423dd478c84ef167/thirdparty/README.md))
- tinyexr contains code under the OpenEXR (BSD-3-Clause) notices that its header reproduces.
  `tinyexr.h` also embeds miniz v1.15 by Rich Geldreich (public domain, the notice is in the header), which the EXR reader compiles.
- The material node names follow the OpenPBR parameter names (https://academysoftwarefoundation.github.io/OpenPBR/); no OpenPBR source code is included.

## Sample models and screenshots

No glTF model is stored in the repository.
The tests and the render tool read models from a local clone of [KhronosGroup/glTF-Sample-Assets](https://github.com/KhronosGroup/glTF-Sample-Assets) (the `Models` folder; row `gltf_samples` of the untracked `deps.local.tsv`, or the environment variable `PRISMLAB_GLTF_SAMPLES`); nothing is downloaded by a build or test.
The licences below are the ones in each model's `LICENSE.md` and `README.md` in that repository (checked at commit [e72fc5d](https://github.com/KhronosGroup/glTF-Sample-Assets/tree/e72fc5d446c68161c1c88501b2798adad83480d3/Models), 2026-11-23).
Renders of Avocado, BoomBox, FlightHelmet and WaterBottle appear in `docs/screenshots` and in the READMEs, so these four are credited here.

| Model | Used by | Licence | Credit |
|---|---|---|---|
| [FlightHelmet](https://github.com/KhronosGroup/glTF-Sample-Assets/tree/e72fc5d446c68161c1c88501b2798adad83480d3/Models/FlightHelmet) | screenshots, import test | CC0 1.0 | Public domain; model by Gary Hsu (conversion from Maya), as the sample assets credit it |
| [WaterBottle](https://github.com/KhronosGroup/glTF-Sample-Assets/tree/e72fc5d446c68161c1c88501b2798adad83480d3/Models/WaterBottle) | screenshots, import test | CC0 1.0 | Public domain; created by Microsoft, as the sample assets credit it |
| [Avocado](https://github.com/KhronosGroup/glTF-Sample-Assets/tree/e72fc5d446c68161c1c88501b2798adad83480d3/Models/Avocado) | screenshots (stress showcase), import test | CC0 1.0 | Public domain; created by Microsoft, as the sample assets credit it |
| [BoomBox](https://github.com/KhronosGroup/glTF-Sample-Assets/tree/e72fc5d446c68161c1c88501b2798adad83480d3/Models/BoomBox) | screenshots (stress showcase), import test | CC0 1.0 | Public domain; created by Microsoft, as the sample assets credit it |
| [Box](https://github.com/KhronosGroup/glTF-Sample-Assets/tree/e72fc5d446c68161c1c88501b2798adad83480d3/Models/Box) | import test only | CC BY 4.0 | (c) 2017 Cesium, [CC BY 4.0](https://creativecommons.org/licenses/by/4.0/legalcode) |
| [BoxTextured](https://github.com/KhronosGroup/glTF-Sample-Assets/tree/e72fc5d446c68161c1c88501b2798adad83480d3/Models/BoxTextured) | import test only | CC BY 4.0 with trademark limitations (the Cesium logo on it is a Cesium trademark) | (c) 2017 Cesium |
| [MetalRoughSpheres](https://github.com/KhronosGroup/glTF-Sample-Assets/tree/e72fc5d446c68161c1c88501b2798adad83480d3/Models/MetalRoughSpheres) | import test only | CC BY 4.0 | (c) 2017 Analytical Graphics, Inc.; Ed Mackey, [CC BY 4.0](https://creativecommons.org/licenses/by/4.0/legalcode) |

CC0 asks for no credit; it is given anyway.
The three CC BY models are not shown in any screenshot and are not redistributed; if a render of one is ever published, keep the credit in its caption.
DamagedHelmet is not used: its sample README credits an earlier version under CC BY-NC 4.0.

The editor screenshots in `docs/screenshots` are captures of PrismLab itself (its own `--screenshot` mode, no operating-system window, file path or user data), and the renders of the primitive scenes are generated by the program.

## Zig stub libraries

`cmake/toolchain/zig_stub_libs/` holds three tiny hand-made files (`mincore.lib`, `libmincore.a`, `libmincore.dll.a`, 72 bytes each) that contain no third-party code; see its [README](cmake/toolchain/zig_stub_libs/README.md).
