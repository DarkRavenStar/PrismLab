# Third-party notices

PrismLab is released under the MIT licence ([LICENSE](LICENSE)).
It uses the following third-party code.
The submodules under `thirdparty/` are cloned with `git clone --recursive`; the single-file libraries and fonts are vendored in the repository.

| Component | Where | Version | Licence | Licence text |
|---|---|---|---|---|
| SDL3 | `thirdparty/sdl` (submodule) | main, commit dedb925 (2026-10-25; first with OpenHarmony) | zlib | [thirdparty/sdl/LICENSE.txt](thirdparty/sdl/LICENSE.txt) |
| Dear ImGui (docking branch) | `thirdparty/imgui` (submodule) | v1.93.0-docking | MIT | [thirdparty/imgui/LICENSE.txt](thirdparty/imgui/LICENSE.txt) |
| doctest | `thirdparty/doctest` (submodule) | v2.5.3 | MIT | [thirdparty/doctest/LICENSE.txt](thirdparty/doctest/LICENSE.txt) |
| mimalloc | `thirdparty/mimalloc` (submodule) | v2.1.2 | MIT | [thirdparty/mimalloc/LICENSE](thirdparty/mimalloc/LICENSE) |
| cgltf | `thirdparty/cgltf` | v1.15 | MIT | [thirdparty/cgltf/LICENSE](thirdparty/cgltf/LICENSE) |
| stb_image | `thirdparty/stb` | v2.27 | MIT or public domain | [thirdparty/stb/LICENSE](thirdparty/stb/LICENSE) |
| tinyexr | `thirdparty/tinyexr` | 2024 copy | BSD-3-Clause | top of [thirdparty/tinyexr/tinyexr.h](thirdparty/tinyexr/tinyexr.h) |
| miniz | `thirdparty/miniz` | 2.1.0 | public domain (Unlicense) | end of [thirdparty/miniz/miniz.c](thirdparty/miniz/miniz.c) |
| msdfgen | `engine/ui/third_party/msdfgen` | 1.13 | MIT | [engine/ui/third_party/msdfgen/LICENSE.txt](engine/ui/third_party/msdfgen/LICENSE.txt) |
| stb_truetype | `engine/ui/third_party/stb_truetype` | 1.25 | MIT or public domain | end of [engine/ui/third_party/stb_truetype/stb_truetype.h](engine/ui/third_party/stb_truetype/stb_truetype.h) |
| Noto Sans | `thirdparty/fonts` | 2022 | SIL Open Font License 1.1 | [thirdparty/fonts/OFL.txt](thirdparty/fonts/OFL.txt) |
| Cascadia Code | `thirdparty/fonts` | see below | SIL Open Font License 1.1 (upstream) | [thirdparty/fonts/OFL.txt](thirdparty/fonts/OFL.txt) |

The Android build also uses the Android SDK and NDK and the Gradle wrapper that SDL's project generator creates; none of them is stored in the repository.

## Notes

- msdfgen: Copyright (c) 2014 - 2025 Viktor Chlumsky; the trimmed copy is the one the Godot engine vendors (generator only). It makes the multi-channel signed distance fields behind the canvas text.
- stb_truetype: Copyright (c) 2017 Sean Barrett (public domain alternative also offered).
- Noto Sans: Copyright 2022 The Noto Project Authors (https://github.com/notofonts/latin-greek-cyrillic).
- Cascadia Code: Copyright (c) 2019 - Present, Microsoft Corporation, with Reserved Font Name Cascadia Code.
  The bundled `CascadiaCode.ttf` carries the notice "Microsoft supplied font" in its name table, so it is the copy shipped with Windows, whose terms are Microsoft's, not the OFL.
  Before publishing, replace it with the file from the upstream release at https://github.com/microsoft/cascadia-code/releases, which is under the OFL.
- tinyexr contains code under the OpenEXR (BSD-3-Clause) notices that its header reproduces.
- The material node names follow the OpenPBR parameter names (https://academysoftwarefoundation.github.io/OpenPBR/); no OpenPBR source code is included.
- MaterialX (.mtlx) files are read and written by PrismLab's own small XML reader (`source/material/Xml.cpp`); no MaterialX SDK or XML library is included, and the MaterialX node and input names are used as data only.
