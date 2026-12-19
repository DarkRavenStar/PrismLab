# Source/UI

This page explains `Source/UI`: the theme, semantic colours, fonts, the zoomable node canvas on Dear ImGui, the reflected inspector, and a text renderer that stays sharp at every zoom level.
Read it to draw a canvas or inspector panel, or to change how text is rendered.

The two targets are:

- **`engine::ui_text`**: MSDF glyph atlas, text layout, text style, CPU reference of the text shader. Needs: `engine::core`, `engine::reflect`, `engine::jobs` (private).
- **`engine::ui`**: `Theme`, `Canvas`, `CanvasDraw`, `Inspector`, `Tooltip`, `ValueDrag`, the Dear ImGui text adapter. Needs: `engine::ui_text`, `engine::profile`, a target named `imgui` (`ENGINE_BUILD_UI=ON`).

The canvas draws node titles, socket names, values and previews at every zoom, including the 10 percent minimum.
Off-screen nodes and links are culled.

## Crisp text at any zoom (MSDF)

Dear ImGui bakes glyphs per pixel size.
Text on a canvas that zooms continuously is therefore either re-baked at every size or scaled from one bake and blurs.
`engine::ui_text` converts every glyph once, at 32 pixels per em, into a three-channel signed distance field (multi-channel SDF, Viktor Chlumsky's method).
The fragment shader takes the median of the three channels.
It turns the distance into coverage with a ramp exactly one screen pixel wide.
Edges are therefore sharp from 0.25x to 8x, and corners stay sharp.
Weight, outline and shadow are offsets of the same distance, so they cost one extra texture tap at most.

### Build the atlas

```cpp
#include <UI/MSDFText.h>

ui::MSDFAtlas atlas;
jobs::JobSystem jobSystem(3);                       // the caller's job system; pass nullptr to build on this thread
bool ok = ui::BuildMSDFAtlas(fontBytes, fontSize, ui::FontSettings{}, &jobSystem, atlas, core::HeapAllocator());
```

- `FontSettings` (reflected) holds these settings:
  - the resolution, `m_PixelsPerEm`
  - the distance range in texels, `m_FieldRangePixels`, at least 2
  - the corner angle
  - the code point ranges, ASCII and Latin-1 by default
- The glyph fields are generated in parallel with `jobs::ParallelFor`.
  The result is byte for byte the same with or without a job system.
- `ui::BuildMSDFAtlasCached(..., cacheDirectory, slot)` (`UI/MSDFAtlasCache.h`) is the same call through a cache file, `msdf_atlas_<slot>.bin`:
  - the file holds the pixels, the glyph table and the kerning pairs, tagged with a key (the font's bytes and every setting that changes the atlas, XXH3) and ended by an XXH3 footer
  - a matching file is loaded instead of baked; a cut, damaged, other-version or other-key file is baked again and replaced (written as `<file>.tmp`, then renamed)
  - the editor keeps the files of its three faces in the preference folder (`SDL_GetPrefPath`); the tests use a temporary folder
  - the three faces:
    about 140 ms to bake on 3 workers, about 2 ms to load (measured before 2026-12-18, not repeated)
- `atlas.m_Pixels` is an RGBA8 image of `m_Width` x `m_Height` texels.
  Upload it as a **linear** texture (UNORM, not sRGB): the channels are distances, not colours.
- Example size: 191 glyphs in a 512 x 512 atlas.
- Kerning comes from stb_truetype for both loaders: the legacy `kern` table and GPOS pair adjustments.
  FreeType alone could not read GPOS.

### Draw it with Dear ImGui

```cpp
#include <UI/MSDFCanvasText.h>
#include <UI/Theme.h>

ui::MSDFTextBackend backend;
backend.m_Atlas = &atlas;
backend.m_AtlasTexture = myImTextureId;             // the uploaded atlas
backend.m_BeginCallback = SwitchToMSDFShader;       // ImDrawCallback: the host binds the MSDF fragment shader
backend.m_EndCallback = SwitchBackToDefaultShader;
ui::SetMSDFText(&backend, &backend, &backend);      // the canvas now draws its text through it

ui::AddMSDFText(drawList, backend, lineHeight, position, color, "Base Color", nullptr);   // like ImDrawList::AddText
```

Fonts live in a `ui::Context` (`ui::SetCurrentContext(&context)` makes it the one the calls without a context argument use; `ui::LoadFonts(context, sources)`, `ui::SetMSDFText(context, ...)` and `CanvasOptions::m_Context` name one explicitly), so two windows or tests can hold different fonts.
The canvas uses the backend automatically when `ui::Fonts::m_MSDFRegular`, `m_MSDFBold` or `m_MSDFMonospace` is set (`ui::SetMSDFText`).
A font without a backend keeps Dear ImGui's bitmap glyphs.
Sizes are Dear ImGui's: a font size is the height of one line, the number `ImDrawList::AddText` takes.

The editor does this on two renderers (`Source/Editor/MSDFTextHost.h`):
SDL's GPU renderer, which is the default on Android and can be asked for with `prismlab_editor --renderer gpu` (`Source/Editor/MSDFTextHost.cpp`), and native Vulkan, the default of a desktop window (`--renderer vulkan-native`, `Source/Editor/MSDFTextVulkan.h`).
On SDL's GPU renderer the callbacks switch SDL to `PSMSDFTextSDL` of `Source/Render/Shaders/MSDFText.hlsl` through `SDL_GPURenderState` and back.
On native Vulkan they switch to the pipeline of `Shaders/MSDFTextImGui.hlsl` between two Dear ImGui draw commands.
`ui::BuildTextUniforms` fills the constant buffer.
Every other renderer (software, or SDL's default renderer) cannot run the shader, so it draws with the bitmap fonts.

### Draw it without Dear ImGui

```cpp
std::vector<ui::TextVertex> vertices;
ui::AppendTextQuads(atlas, "Roughness", 16.0f * zoom, x, baselineY, 0xfff2f2f2u, ui::StyleReachEm(style), vertices);
// 4 vertices per glyph, indices 0 1 2 0 2 3; draw with MSDFText.hlsl (VSMSDFText / PSMSDFText)
```

`render::MSDFTextRenderer` does this on a `render::Device` (the SDL GPU backend on Direct3D 12 or Vulkan, and the native Vulkan backend).
It lives in `Source/Render/UI/MSDFTextRenderer.h`.
`ui::RasterizeTextQuads` draws the same quads on the CPU with the same math as the shader (`ui::ShadeMSDFPixel`), for tests and tools without a GPU.

### Style

`ui::TextStyle` (reflected) sets the weight, the outline width and colour, and the shadow offset, softness and colour.
Lengths are in em, so a style scales with the zoom.
They can reach as far as half the field range (`ui::MaxStyleReachEm`).
`ui::ClampTextStyle` enforces that limit.
`ui::StyleReachEm` is the margin to add to every quad so effects are not cut off.

### Tooltips

Rest the pointer on a control of the editor to read what it does, with its range and its keyboard shortcut.
In code, call `ui::ItemTooltip("...")` ([Tooltip.h](../../Source/UI/Tooltip.h)) right after the widget; it also covers disabled items.
A reflected field shown by the inspector gets its text from `META_PROPERTY(tooltip = "...")`.
`View > Tooltips` in the editor turns them all off (`ui::SetTooltipsShown`); the choice is saved with the user settings.

### Dragging numbers

Holding Shift makes every number drag ten times finer: on the node cards, in the inspector and in colour pickers.
Wrap a Dear ImGui drag or colour widget in `ui::BeginValueDragWidget` / `ui::EndValueDragWidget` ([ValueDrag.h](../../Source/UI/ValueDrag.h)) and give it `ui::ValueDragTooltip`, which names the key.
Dear ImGui's own Alt (a hundred times finer) and its keyboard tweaking are unchanged.

### Tests

- `engine_ui_text_tests` covers:
  - rectangle packing
  - atlas content and cells
  - determinism with and without jobs
  - layout
  - style limits
  - edge sharpness from 0.25x to 8x
  - outline and shadow
- `engine_ui_inspector_allocation_tests` draws the inspector headless:
  a frame without an edit allocates nothing, and an edit carries the whole field.
- `prismlab_render_text_gpu_tests` (`Source/Render/Tests`):
  the text at 0.25x, 1x and 8x on Direct3D 12 and Vulkan against stored images in `Source/Render/Tests/Golden/msdf_text_zoom_*.png`.
  `prismlab_render_text_gpu_tests --write` writes the images from the CPU reference.
  Exit code 77 means skipped (no GPU or no compiled shaders).

### Third-party code

- [msdfgen](../../ThirdParty/msdfgen): MIT, generator only.
- [FreeType](../../ThirdParty/freetype):
  FTL.
  It provides glyph outlines and metrics, and is the default source.
- [stb_truetype](../../ThirdParty/stb_truetype):
  public domain or MIT.
  It does the same job and is kept beside FreeType.

See [Docs/THIRD_PARTY_NOTICES.md](../THIRD_PARTY_NOTICES.md).

Outline sources: `FontSettings::m_OutlineBackend` picks `FREETYPE` (default) or `STB_TRUETYPE`.
Both give the same atlas for TrueType fonts (test `FreeTypeAndStbGiveTheSameAtlas`):

- cell sizes are within one texel
- advances and kerning pair counts are equal
- the rendered line differs by well under one grey level
FreeType reads the font through the allocator passed to `BuildMSDFAtlas(..., atlas, allocator)`.
Its library object is made with `FT_New_Library` and an `FT_Memory`.
The callbacks of that `FT_Memory` call `core::AllocateUnsized` / `ReallocateUnsized` / `FreeUnsized`.
Everything is released before the call returns (test `FreeTypeReadsTheFontThroughThePassedAllocator`).
Pair kerning comes from stb_truetype for both backends.
FreeType reads only the legacy `kern` table, because GPOS pair adjustments need HarfBuzz.
stb_truetype reads both, and the default font kerns through GPOS.
FreeType objects are not thread-safe, so the outline loading runs on the calling thread.
The distance fields are still generated in parallel on the job system.
Only the outline-loading part is built (TrueType and CFF drivers).
The vendored copy has two local changes: the module list in `ftmodule.h` and the zlib switch in `ftoption.h`.
