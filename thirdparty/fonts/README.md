# Bundled fonts

> **Kind:** Reference

| File | Family | Licence | Source |
|---|---|---|---|
| `NotoSans-Regular.ttf`, `NotoSans-Bold.ttf` | Noto Sans (UI text, titles) | SIL OFL 1.1 | see [../../THIRD_PARTY_NOTICES.md](../../THIRD_PARTY_NOTICES.md) |
| `CascadiaCode.ttf` | Cascadia Code (values, log) | SIL OFL 1.1 | see the notices file: replace with the upstream release before publishing |

Licence text and copyright notices: [OFL.txt](OFL.txt).
The editor loads the files from `<executable folder>/fonts/` on every platform (`SDL_LoadFile`, so Android assets work too); the CMake target copies this folder next to the executable on desktop, the Android APK build must put it into the APK assets (`fonts/`).
If a file is missing, `ui::LoadFonts` falls back to the Windows fonts and then to ImGui's default font.
