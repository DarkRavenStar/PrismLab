# engine/ui

Theme, semantic colours, fonts and the zoomable node canvas on Dear ImGui, plus a text renderer that stays sharp at every zoom level.

| Target | What | Needs |
|---|---|---|
| `engine::ui_text` | MSDF glyph atlas, text layout, text style, CPU reference of the text shader | `engine::core`, `engine::reflect`, `engine::jobs` (private) |
| `engine::ui` | `Theme`, `Canvas`, `CanvasDraw`, the Dear ImGui text adapter | `engine::ui_text`, a target named `imgui` (`ENGINE_BUILD_UI=ON`) |

## Crisp text at any zoom (MSDF)

Dear ImGui bakes glyphs per pixel size, so text on a canvas that zooms continuously is either re-baked at every size or scaled from one bake and blurs.
`engine::ui_text` converts every glyph once, at 32 pixels per em, into a three-channel signed distance field (multi-channel SDF, Viktor Chlumsky's method).
The fragment shader takes the median of the three channels and turns the distance into coverage with a ramp exactly one screen pixel wide, so edges are sharp from 0.25x to 8x and corners stay sharp.
Weight, outline and shadow are offsets of the same distance, so they cost one extra texture tap at most.

### Build the atlas

```cpp
#include <ui/MsdfText.h>

ui::MsdfAtlas atlas;
jobs::JobSystem jobSystem(3);                       // the caller's job system; pass nullptr to build on this thread
bool ok = ui::BuildMsdfAtlas(fontBytes, fontSize, ui::FontSettings{}, &jobSystem, atlas);
```

- `FontSettings` (reflected) holds the resolution (`m_PixelsPerEm`), the distance range in texels (`m_FieldRangePixels`, at least 2), the corner angle and the code point ranges (ASCII and Latin-1 by default).
- The glyph fields are generated in parallel with `JobSystem::ParallelFor`; the result is byte for byte the same with or without a job system.
- `atlas.m_Pixels` is an RGBA8 image of `m_Width` x `m_Height` texels. Upload it as a **linear** texture (UNORM, not sRGB): the channels are distances, not colours.
- Typical cost: 191 glyphs in a 512 x 512 atlas.
- Kerning comes from the font's legacy `kern` table only; fonts with GPOS-only kerning lay out with plain advances.

### Draw it with Dear ImGui

```cpp
#include <ui/MsdfCanvasText.h>

ui::MsdfTextBackend backend;
backend.m_Atlas = &atlas;
backend.m_AtlasTexture = myImTextureId;             // the uploaded atlas
backend.m_BeginCallback = SwitchToMsdfShader;       // ImDrawCallback: the host binds the MSDF fragment shader
backend.m_EndCallback = SwitchBackToDefaultShader;
ui::SetMsdfText(&backend, &backend, &backend);      // the canvas now draws its text through it

ui::AddMsdfText(drawList, backend, lineHeight, position, color, "Base Color", nullptr);   // like ImDrawList::AddText
```

The canvas uses the backend automatically when `ui::Fonts::m_MsdfRegular`, `m_MsdfBold` or `m_MsdfMonospace` is set (`ui::SetMsdfText`); a font without a backend keeps Dear ImGui's bitmap glyphs.
Sizes are Dear ImGui's: a font size is the height of one line, the number `ImDrawList::AddText` takes.

The editor does this for SDL's GPU renderer: start it with `prismlab_editor --renderer gpu` (`source/editor/MsdfTextHost.cpp`).
The callbacks switch SDL to `PSMsdfTextSdl` of `source/render/shaders/MsdfText.hlsl` through `SDL_GPURenderState` and back; `ui::BuildTextUniforms` fills its constant buffer.
Other renderers (software, Direct3D 11) cannot run the shader, so they draw with the bitmap fonts.

### Draw it without Dear ImGui

```cpp
std::vector<ui::TextVertex> vertices;
ui::AppendTextQuads(atlas, "Roughness", 16.0f * zoom, x, baselineY, 0xfff2f2f2u, ui::StyleReachEm(style), vertices);
// 4 vertices per glyph, indices 0 1 2 0 2 3; draw with MsdfText.hlsl (VSMsdfText / PSMsdfText)
```

`render::MsdfTextRenderer` (`source/render/ui/MsdfTextRenderer.h`) does this on an SDL GPU device (Direct3D 12 and Vulkan).
`ui::RasterizeTextQuads` draws the same quads on the CPU with the same math as the shader (`ui::ShadeMsdfPixel`), for tests and tools without a GPU.

### Style

`ui::TextStyle` (reflected) sets the weight, the outline width and colour, and the shadow offset, softness and colour.
Lengths are in em, so a style scales with the zoom.
They can reach as far as half the field range (`ui::MaxStyleReachEm`); `ui::ClampTextStyle` enforces it, and `ui::StyleReachEm` is the margin to add to every quad so effects are not cut off.

### Tests

- `engine_ui_text_tests`: rectangle packing; atlas content, cells, determinism with and without jobs; layout; style limits; edge sharpness from 0.25x to 8x; outline and shadow.
- `prismlab_render_text_test` (`source/render/tests`): the text at 0.25x, 1x and 8x on Direct3D 12 and Vulkan against stored images in `source/render/tests/golden/msdf_text_zoom_*.png`.
  The images are written from the CPU reference: `prismlab_render_text_test --write`.
  Exit code 77 means skipped (no GPU or no compiled shaders).

### Third-party code

[msdfgen](third_party/msdfgen) (MIT, generator only), [FreeType](third_party/freetype) (FTL, glyph outlines, metrics and kerning; the default source) and [stb_truetype](third_party/stb_truetype) (public domain or MIT, the same job, kept beside FreeType); see [third_party/README.md](third_party/README.md).

Outline sources: `FontSettings::m_OutlineBackend` picks `FREETYPE` (default) or `STB_TRUETYPE`; both give the same atlas for TrueType fonts (cell sizes within one texel, advances and kerning pair counts equal, the rendered line differs by well under one grey level; test `FreeTypeAndStbGiveTheSameAtlas`).
FreeType reads the font through the allocator passed to `BuildMsdfAtlas(..., atlas, allocator)`: its library object is made with `FT_New_Library` and an `FT_Memory` whose callbacks call `core::AllocateUnsized` / `ReallocateUnsized` / `FreeUnsized`, everything is released before the call returns (test `FreeTypeReadsTheFontThroughThePassedAllocator`).
Pair kerning comes from stb_truetype for both backends: FreeType reads only the legacy `kern` table (GPOS pair adjustments need HarfBuzz), stb_truetype reads both, and the default font kerns through GPOS.
FreeType objects are not thread-safe, so the outline loading runs on the calling thread; the distance fields are still generated in parallel on the job system.
Only the outline-loading part is built (TrueType and CFF drivers); the module list in `ftmodule.h` and the zlib switch in `ftoption.h` are the two local changes to the vendored copy.
