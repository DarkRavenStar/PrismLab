# Bundled fonts

| File | Family | Licence | Source |
|---|---|---|---|
| `NotoSans-Regular.ttf`, `NotoSans-Bold.ttf` | Noto Sans (UI text, titles) | SIL OFL 1.1 | see [third-party notices](../../Docs/THIRD_PARTY_NOTICES.md) |
| `CascadiaCode.ttf` | Cascadia Code (values, log) | SIL OFL 1.1 | upstream release v2407.24 (`ttf/CascadiaCode.ttf`), see the notices file |

Licence text and copyright notices: [OFL.txt](OFL.txt).
The editor (`Source/Editor/EditorHost.cpp`) reads `fonts/<file>` through `platform::ReadWholeAsset`, then with `SDL_LoadFile` from the executable's folder.
On desktop the CMake target copies this folder next to the executable; `Tools/Android.py` copies it into the APK assets (`fonts/`).
If a file is missing, the editor logs a warning and `ui::LoadFonts` (`Source/UI/Theme.cpp`) falls back:
a missing bold or monospace font uses the regular one, and a missing regular font uses Dear ImGui's default font.
