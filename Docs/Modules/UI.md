# Source/UI

This page explains `Source/UI`:
the theme, semantic colours, fonts, the zoomable node canvas on Dear ImGui, the reflected inspector, and a text renderer that stays sharp at every zoom level.
Read it to draw a canvas or inspector panel, or to change how text is rendered.

The two targets are:

- **`engine::ui_text`**:
  MSDF glyph atlas, text layout, text style, CPU reference of the text shader.
  Needs: `engine::core` and `engine::reflect` (public); `engine::jobs`, `engine::platform`, msdfgen and FreeType (private).
- **`engine::ui`**:
  `Theme`, `Canvas`, `CanvasDraw`, `Inspector`, `Tooltip`, `ValueDrag`, `FingerScroll` (a finger drag scrolls a list), the Dear ImGui text adapter.
  Needs: `engine::ui_text`, `engine::profile`, a target named `imgui` (`ENGINE_BUILD_UI=ON`).

The canvas draws node titles at every zoom, and socket names, values and previews down to 35 percent at UI scale 1 (17.5 percent at scale 2).
Off-screen nodes and links are culled.

## The node canvas

`ui::DrawCanvas` ([Canvas.h](../../Source/UI/Canvas.h#L534), [CanvasDraw.cpp](../../Source/UI/CanvasDraw.cpp#L4791-L4829)) draws and edits a node graph inside the current Dear ImGui window.
It owns no document.
The caller fills a `GraphView` each frame: spans of plain rows (`NodeRow`, `SocketRow`, `LinkRow`, `FrameRow`, [GraphView.h](../../Source/UI/GraphView.h#L131-L147)), a socket-type compatibility table, and a `m_Revision` number that changes whenever the document changes (an edit, undo or redo).
The canvas keeps only view and interaction state in `CanvasState` (pan and zoom, selection bitsets, the running drag, hover, caches) and reports what the user did as `CanvasEvents` (moved nodes, added and removed links, an edited value, a request to delete or paste).
The document applies the events.
So the canvas never writes into the graph, and the same canvas serves the material graph, the frame graph and the mock documents.

### Coordinates and layout

- World to screen is `origin + (world - pan) * zoom * pixelScale` ([CanvasMath.h](../../Source/UI/CanvasMath.h#L64-L73)).
  Zoom is 0.1 to 2.5 (`MIN_ZOOM`, `MAX_ZOOM`), a wheel notch is a factor 1.1, and zooming keeps the world point under the cursor still.
  `pixelScale` is the UI scale, so a card keeps its size on a high-density screen.
- There is no layout solver.
  A card is `NODE_WIDTH` (240) wide; its height is `header 30 + padding 8 + rows * 24 + padding 4`, plus 96 when it shows a preview (the preview is 92 and its padding 4) ([NodeCardHeight](../../Source/UI/Canvas.cpp#L542-L580)).
  A socket takes one row, except an unlinked vector input, which takes one row per component, and a linked input, which takes one.
  The position of every socket follows from its row, so the sockets are one array of world positions ([ComputeLayout](../../Source/UI/Canvas.cpp#L584-L663)).
- `ComputeLayout` rebuilds the layout arrays (card rectangles, socket positions and owners, the link that feeds each input, bounds) only when the graph revision, the counts or the move drag change.
  A frame in which nothing changed reads the arrays as they are.

### One frame

`DrawCanvas` runs these steps in order:

1. Clear the events, take the UI scale, reserve the canvas item.
2. Compute the layout, the overlay rectangles (minimap, zoom buttons), the wheel pan or zoom, and the pointer in world space.
3. Update hover (socket, card, link, frame, value field), then handle the press, the running drag (pan, move, box select, link, minimap, value edit), and the keys.
   Dragging near an edge pans the view after a short delay.
4. Clamp the pan, then draw the layers:
   background, grid, frames, links, cards (with their sockets, values and previews), the live link, the selection box, the empty hint, the overlay buttons and the minimap.
5. Flush the queued text, show tooltips and the value popup, and store `CanvasStats` (visible nodes and links, draw commands, CPU milliseconds of the call).

Culling is done on rectangles:
a card is skipped when its rectangle grown by 12 world units (its glow and shadow) does not overlap the visible world rectangle, and, on the CPU path, a link is skipped when the bounds of its Bezier curve do not overlap the screen (the GPU path sends every link and the GPU clips them) ([DrawNodeCards](../../Source/UI/CanvasDraw.cpp#L4322-L4367), [DrawLinks](../../Source/UI/CanvasDraw.cpp#L2048-L2096)).
A link is a cubic Bezier with horizontal tangents whose handle length follows the horizontal distance, clamped to 40..220 world units ([MakeLinkCurve](../../Source/UI/CanvasMath.h#L112-L113)).

**Level of detail.**
Below 0.35 pixels per world unit (`CANVAS_LOD_LOW_ZOOM`) a card is drawn as a coloured block with a title bar, without shadow, sockets, labels, values or preview, and a link as 6 segments.
Text that would be under 4 pixels is not drawn, and a card title that small is drawn at 10 pixels, word-wrapped over the card and cut with an ellipsis, so a zoomed-out graph still names its nodes ([Canvas.h](../../Source/UI/Canvas.h#L35-L46)).
Hit tests and selection of cards, sockets and links read the layout, not the drawing, so they do not change with the level of detail.
Only the value fields stop reacting when they are not drawn, so a drag that starts on one moves the card.

### Text order without a draw call per string

Glyph quads are queued per layer in `MSDFTextBatch` and drawn in one run.
Queued text must not show through a card drawn above it.
So every card whose text is queued is added to a `RectOverlapGrid`, and a later card whose rectangle overlaps one of them first flushes the queue ([RectOverlapGrid.h](../../Source/UI/RectOverlapGrid.h#L1-L12), [the flush in DrawNodeCards](../../Source/UI/CanvasDraw.cpp#L4341-L4345)).
The grid is 32 x 32 cells over the canvas rectangle.
A rectangle is filed in every cell it touches, and a query tests only the rectangles of the cells it touches, so N cards cost about O(N) and not O(N^2).
It lives on the stack (at most 512 rectangles and 4096 cell entries, and when it is full the canvas flushes and empties it) and is reset in O(1) by a generation counter.
On a canvas of cards that do not overlap, all card text is drawn once.
Before batching, a stress scene made 4,315 draw commands on the canvas (comment in [MSDFCanvasText.h](../../Source/UI/MSDFCanvasText.h#L48-L51)).

### Hit tests

A mouse hit test could test every card, socket and link each frame.
`BuildHitGrid` ([Canvas.cpp](../../Source/UI/Canvas.cpp#L677-L736)) prepares a `HitGrid` instead: the same 32 x 32 cells over the visible world rectangle, filled by a counting sort (count, prefix sum, place) into one flat array, so there is no allocation per cell and nothing to chase ([RectOverlapGrid.h](../../Source/UI/RectOverlapGrid.h#L60-L104)).
Cards are filed grown by the socket hit radius and frames by their header; the link layer, filed with the link hover distance, is built when the first link test asks.
A hit test reads the one cell under the cursor (1 to 3 ids on a normal canvas), tests those items exactly, topmost first, and returns the result.
The grid only prunes: whatever it cannot hold (more than 2^30 nodes, frames or links, a point outside the area, a socket radius larger than the one the grid was built for) falls back to the test of every item, and the answer is the same.
The grid is emptied only when a byte comparison finds that a layout it was built from changed, so hovering a still canvas builds it once ([EmptyHitGridIfChanged](../../Source/UI/Canvas.cpp#L67-L98)).

### GPU-driven drawing (native Vulkan)

On the native Vulkan editor the canvas does not tessellate cards and wires into Dear ImGui vertex buffers.
`CanvasOptions::m_Gpu` carries a callback, and when it is set `DrawCanvas` fills `CanvasGPUScene` instead ([CanvasGPU.h](../../Source/UI/CanvasGPU.h), [CanvasGPUBuild.h](../../Source/UI/CanvasGPUBuild.h)) and adds Dear ImGui draw callbacks that the editor answers ([VulkanCanvas.cpp](../../Source/Editor/VulkanCanvas.cpp)).
The editor turns it on unless the environment variable `PRISMLAB_CPU_CANVAS` is set ([EditorHost.cpp](../../Source/Editor/EditorHost.cpp#L2298-L2304)).

```mermaid
flowchart LR
    GV["GraphView rows"] --> CL["ComputeLayout"] --> B["BuildCanvasGPUScene<br/>write a record only if it differs"]
    B --> T["three tables:<br/>NodeGPU 64 B, WireGPU 64 B, PinGPU 48 B"]
    B --> V["CanvasGPUView<br/>pan, zoom (push constants)"]
    T -->|"pending ranges per frame slot"| U["upload only the changed ranges<br/>to storage buffers"]
    U --> P["4 pipelines: grid, wires, cards, pins<br/>one instanced triangle strip each"]
    V --> P
```

- The tables are std430 rows read as `float4` from storage buffers:
  no vertex buffers, one instanced quad per card, wire and pin, and the shader draws the shape from a signed distance function (rounded boxes for cards, circle, diamond or square for pins, the nearest point on the cubic for wires) ([CanvasSSBO.hlsl](../../Source/Render/Shaders/CanvasSSBO.hlsl#L1-L8)).
- Panning and zooming change only the camera, which travels as push constants.
  A record is stored only when its bytes differ from the stored ones (`StoreRecord` compares with `memcmp`), so a frame that only pans or zooms uploads nothing ([CanvasGPU.h](../../Source/UI/CanvasGPU.h#L193-L208)).
- Because the GPU may still read a table while the CPU writes the next frame, each table keeps one list of pending ranges per frame slot (2 slots); more than 64 ranges collapse into one covering range.
- The text of the cards is still queued and flushed through the MSDF text batch above.
- Without the callback (software or SDL renderers, or the environment variable), the same canvas tessellates the grid, cards, sockets and links into the Dear ImGui draw list on the CPU.

## Theme, fonts and UI scale

[Theme.h](../../Source/UI/Theme.h) holds the palette.
Panels ask for a meaning (`ColorRole::NODE_BODY`, `STATUS_ERROR`, ...), never for raw RGB, and the socket and node-category colours are tables indexed by `SocketType` and `NodeCategory`.
A `ui::Context` owns the three fonts (regular, bold, monospace), the optional MSDF backends for them and the UI scale, so two windows or two tests can hold different ones.
`ApplyScaledStyle` rebuilds the Dear ImGui style from the unscaled palette every time and scales every size by the UI scale (so a second call never compounds), and Dear ImGui 1.93 rasterises each glyph at its final pixel size, which keeps text sharp ([Theme.h](../../Source/UI/Theme.h#L144-L148)).
The canvas multiplies its geometry by the same scale through `View::m_PixelScale`.
A phone's window fills its screen: there the editor lowers the display's scale until the shorter side of the screen holds the menu bar and its longest menu, but never below three quarters of it ([UIScale.h](../../Source/Editor/UIScale.h)).

## The inspector

The inspector shows any reflected struct without code for the struct ([Inspector.h](../../Source/UI/Inspector.h#L1-L14)).

1. `BuildInspectorRows` walks the struct's `reflect::TypeInfo` once and writes one `InspectorRow` per field: a widget kind (checkbox, drag float, drag float array, drag int, combo, group begin and end, read-only text), the label (`m_SpecularSize` becomes "Specular Size"), the path (`m_Position.x`), the byte offset from the root, and the `min`, `max`, `step` and `tooltip` attributes.
   A nested struct is a group; a field marked transient is skipped; a container is listed read-only, except a fixed array of `f32`, which has a drag field per element.
   The rows are plain data and are built without any Dear ImGui call, so they are tested headless.
2. `DrawInspector` draws the rows every frame and does not write into the object.
   For each widget the user changed it appends a `FieldEdit` with the type id, the path and the old and new bytes of the field.
3. The caller records the edit in the undo tree ([Undo.md](Undo.md)) or applies it with `ApplyFieldEdit`.

Because an edit is a byte patch of one field, undo and redo need no knowledge of the type, and a new field on a tagged struct appears in the inspector with no inspector change.
A frame without an edit allocates nothing (test `EngineUIInspectorAllocationTests`, below).

## Crisp text at any zoom (MSDF)

Dear ImGui bakes glyphs per pixel size.
Text on a canvas that zooms continuously is therefore either re-baked at every size or scaled from one bake and blurs.
`engine::ui_text` converts every glyph once, at 32 pixels per em, into a three-channel signed distance field (multi-channel SDF, Viktor Chlumsky's method).
The fragment shader takes the median of the three channels.
It turns the distance into coverage with a ramp exactly one screen pixel wide.
Edges are therefore sharp from 0.25x to 8x, and corners stay sharp.
Weight, outline and shadow are offsets of the same distance, so they cost one extra texture tap at most.

### How the atlas and the shader work

**Building the atlas** ([BuildMSDFAtlas](../../Source/UI/MSDFAtlas.cpp#L494-L550)):

1. Read the font's outlines and metrics with FreeType (default) or stb_truetype, for the code point ranges of `FontSettings` (ASCII and Latin-1 by default), on the calling thread, and read kerning with stb_truetype.
2. Size one cell per glyph:
   the outline's box in texels (`m_PixelsPerEm` per em) plus a margin of `ceil(m_FieldRangePixels / 2)` texels on every side, which is where the distance field lives outside the outline.
3. Pack the cells with a shelf packer, tallest first ([GlyphPacking.h](../../Source/UI/GlyphPacking.h)).
   The atlas starts at 256 x 256 and grows (256 x 256, 512 x 256, 512 x 512, 1024 x 512, ... width first) up to `m_MaxAtlasSize`, 2048 by default, taking the first size where everything fits.
   The same input gives the same placement.
4. Generate the fields:
   one `ParallelFor` item per glyph with a minimum of 1, and each item writes only its own cell, so the job system needs no lock and the bytes are the same for any worker count ([GenerateAtlasFields](../../Source/UI/MSDFAtlas.cpp#L301-L326)).
   For each glyph, msdfgen colours the edges of the outline so that corners separate into different channels (corners sharper than `m_CornerAngleDegrees`, 3 by default), then computes for each texel the signed distance to the nearest edge of each colour class, scaled over the field range, and stores it as three bytes ([GenerateGlyphField](../../Source/UI/MSDFAtlas.cpp#L139-L183)).
   Texels no glyph writes are black with alpha 255, meaning "far outside".
5. Fill the glyph table (sorted by code point; positions in em relative to the pen) and the kerning table.
   `BuildGlyphLookup` adds a direct table for code points below 256 and a hash (open addressing, linear probing, at most half full) for kerning pairs, so layout does no search for Latin text.

The pixels are RGBA8, 4 bytes per texel; the editor's 3 faces are 3.1 MB of pixels ([MSDFAtlasCache.h](../../Source/UI/MSDFAtlasCache.h#L5-L7)).
Cost of the bake: msdfgen measures every texel of a cell against the edges of its outline, so the work grows with cell area times edge count, and it is divided over the workers.
It is paid once; the cache file below removes it from later starts.

**Laying out a string** ([AppendTextQuads](../../Source/UI/MSDFText.h#L210-L222)):
decode UTF-8, look up each glyph, move the pen by its advance plus the kerning pair, and emit 4 vertices for the glyph's quad (position in pixels, uv into the atlas, colour per vertex).
A character the atlas lacks draws `?`.
Cost: O(characters), one table index per Latin character.

**Shading** ([MSDFTextShading.hlsli](../../Source/Render/Shaders/MSDFTextShading.hlsli#L16-L46), the same maths as `ShadeMSDFPixel` on the CPU):

1. `screenPxRange = max(0.5 * dot(fieldRange / atlasSize, 1 / fwidth(uv)), 1)` is how many screen pixels the field range covers.
   It is never below 1, because an edge ramp wider than a pixel would blur.
2. `distance = median(r, g, b) - 0.5 + weight`.
   The median of the three channels is what keeps corners sharp.
3. Coverage is `saturate(distance / (2 * halfWidth) + 0.5)` with `halfWidth = 0.5 / screenPxRange`, a ramp exactly one screen pixel wide centred on the edge.
4. Outline:
   the same distance shifted by the outline width, composited under the fill.
   Shadow: a second texture tap at the uv minus the shadow offset, with its own softness, composited under both.
   Fill over outline over shadow is composited premultiplied and returned as straight alpha.

So one tap per pixel covers fill and outline, and a shadow adds a second.
The ramp width follows the zoom through `fwidth`, which is why the same atlas is sharp at 0.25x and at 8x.

**Why not a bitmap font or a single-channel field.**
A bitmap font is sharp only at the size it was baked at, and Dear ImGui bakes a glyph per pixel size, so a continuous zoom either re-bakes or blurs.
A single-channel distance field scales but rounds sharp corners; the three channels with edge colouring keep them, and the atlas stores RGBA8 either way.
The tests for edge sharpness (below) check the result.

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
    about 2 ms to load from the disk cache
  - the file comment [MSDFAtlasCache.h](../../Source/UI/MSDFAtlasCache.h#L5-L7) records where the load time went: 2.3 MB of fonts and 3.1 MB of pixels, and a byte-wise FNV-1a footer took 4.0 ms of a 5.9 ms warm start, where XXH3 takes 0.2 ms
- `atlas.m_Pixels` is an RGBA8 image of `m_Width` x `m_Height` texels.
  Upload it as a **linear** texture (UNORM, not sRGB): the channels are distances, not colours.
- Example size:
  the default ranges give 191 glyphs ([MSDFAtlas.cpp](../../Source/UI/MSDFAtlas.cpp#L325-L326)); the atlas size depends on the font.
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
SDL's GPU renderer, which is asked for with `PrismLabEditor --renderer gpu` (`Source/Editor/MSDFTextHost.cpp`) and is the SDL fallback on Android when native Vulkan cannot start (the code path exists), and native Vulkan, the default of every window that is not headless (`--renderer vulkan-native`, `Source/Editor/MSDFTextVulkan.h`).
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
Two still show, because they are the text itself and no explanation: the other lines of a Log entry, and the whole name of a field that is cut (`ui::RestOfTextTooltip`).

### Dragging numbers

Holding Shift makes every number drag ten times finer: on the node cards, in the inspector and in colour pickers.
Wrap a Dear ImGui drag or colour widget in `ui::BeginValueDragWidget` / `ui::EndValueDragWidget` ([ValueDrag.h](../../Source/UI/ValueDrag.h)) and give it `ui::ValueDragTooltip` ([Tooltip.h](../../Source/UI/Tooltip.h)), which names the key.
The colours of materials and lights are linear: call `ui::DrawDisplaySwatch` ([ColorSwatch.h](../../Source/UI/ColorSwatch.h)) after such a colour widget, so that its button shows the colour as the previews do.
Dear ImGui's own Alt (a hundred times finer) and its keyboard tweaking are unchanged.

### Tests

- `EngineUITextTests` covers:
  - rectangle packing
  - atlas content and cells
  - determinism with and without jobs
  - layout
  - style limits
  - edge sharpness from 0.25x to 8x
  - outline and shadow
- `EngineUIInspectorAllocationTests` draws the inspector headless:
  a frame without an edit allocates nothing, and an edit carries the whole field.
- `PrismLabRenderTextGPUTests` (`Source/Render/Tests`):
  the text at 0.25x, 1x and 8x on Direct3D 12 and Vulkan against stored images in `Source/Render/Tests/Golden/MSDFTextZoom*.png`.
  `PrismLabRenderTextGPUTests --write` writes the images from the CPU reference.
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
One documented exception allocates on the global heap while the atlas is built: msdfgen (shapes, edge lists, field bitmaps) and the atlas builder's own `std::vector`s.
Pair kerning comes from stb_truetype for both backends.
FreeType reads only the legacy `kern` table, because GPOS pair adjustments need HarfBuzz.
stb_truetype reads both, and the default font kerns through GPOS.
FreeType objects are not thread-safe, so the outline loading runs on the calling thread.
The distance fields are still generated in parallel on the job system.
Only the outline-loading part is built (TrueType and CFF drivers).
The vendored copy has two local changes: the module list in `ftmodule.h` and the zlib switch in `ftoption.h`.
