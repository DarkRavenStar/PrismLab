# Running PrismLab

A build makes three programs in `build/<preset>/bin/<config>/`: the editor, the renderer tool and the command-line tool.
The examples use the `msvc` Debug build; replace the folder with the one of your preset (see [BUILDING.md](BUILDING.md#what-a-build-produces)).
`prismlab_editor` and `prismlab_cli` print their flags with `--help`; the flags of `prismlab_render` are in the table below.

## Contents

- [The editor](#the-editor)
- [Headless runs and screenshots](#headless-runs-and-screenshots)
- [Editor flags](#editor-flags)
- [prismlab_render](#prismlab_render)
- [prismlab_cli](#prismlab_cli)
- [Profiling](#profiling)
- [Android](#android)

## The editor

```powershell
build/msvc/bin/Debug/prismlab_editor.exe --scene pbr
```

| Scene | What opens |
|---|---|
| `pbr` | a material graph with the live PBR preview, compiled to HLSL as you edit ([picture](Screenshots/pbr_live.png)) |
| `pbr_error` | the same graph with an error, to see how errors are shown ([picture](Screenshots/pbr_error.png)) |
| `material` | the "copper" material: 12 nodes, 13 links, two frames ([picture](Screenshots/material.png)) |
| `showcase` | every node card state: selected, errored, bypassed, collapsed, with preview ([picture](Screenshots/showcase.png)) |
| `stress` | 200 nodes of every socket type, frames and reroutes; the status bar shows the frame time ([picture](Screenshots/stress.png)) |
| `empty` | an empty canvas |

Without `--scene` the editor opens `pbr`, or `material` when the material catalogue cannot be built.

Things to try:

| Do | Result |
|---|---|
| mouse wheel over the canvas | zoom at the cursor, 10 percent per notch |
| right-button drag, middle-button drag, Space+left drag, or two fingers on a touch screen | pan |
| right click without moving | context menu |
| touch: hold one finger still for half a second | context menu (movement beyond a small threshold or a second finger cancels the hold) |
| drag a number on a card, double-click it to type | change the value of an unlinked input (Shift: ten times finer); a vector has one field per component |
| click an on/off box or a colour on a card | toggle it, pick a colour |
| Reset in the Inspector, or right click on a value on a card | back to the default of the node type (a vector: all of it, or the clicked component) |
| left-drag on empty canvas, also inside a frame | box select; Shift adds, Ctrl inverts, Alt removes |
| click a link, then `X` or `Delete` | remove that link |
| `Alt`+click a link or a socket | remove that link, or every link of the socket |
| click a node, Shift+click, Ctrl+click | select only it, add it, toggle it |
| left-drag a node | move the selection (Ctrl: snap to the grid) |
| drop a dragged node on a link | insert it into the link: one node, without links of its own, with an input and an output that fit |
| hold `Alt` while releasing a dragged node | only move it: no link is highlighted and nothing is inserted |
| Ctrl+Shift+click a node | preview that node |
| `A` or `Ctrl+A`, `Alt+A` | select all, select none |
| drag from an output or an unlinked input and drop on empty canvas | create a connected node |
| drag a linked input and drop on empty canvas | remove its link |
| drag a link and drop on a node's body | connect its first free input that fits (dragging from an input: its first output that fits) |
| hold a node, box or link drag at an edge of the canvas | pan toward that edge after 0.4 seconds there (beyond the edge at once), faster the closer the cursor is to it |
| `Shift+A`, `Ctrl+P` | add a node, command palette |
| `X`, `M` | delete, bypass |
| `Ctrl+Delete`, `Ctrl+Backspace` | delete the selected nodes and keep the chains through them: what fed a removed node is linked to what that node fed, where the types fit; also in the Edit menu and the context menu |
| `Ctrl+C`, `Ctrl+X`, `Ctrl+V` | copy, cut and paste the selected nodes with the links among them; a paste lands at the pointer when it is over the graph, beside the originals otherwise; also in the Edit menu and the context menu |
| `Shift+D` or `Ctrl+D` | duplicate the selected nodes; the clipboard stays as it is |
| `Ctrl+J`, `Home`, `.` | frame the selection, fit all, fit the selection |
| `Ctrl+Z`, `Ctrl+Shift+Z` | undo and redo; the History panel shows the undo tree and its branches |
| click a node | the Inspector shows its inputs; edit a value and watch the node and the preview |
| `F1` | list every key and mouse gesture of the editor; not while a text field has the keyboard or a question is open |
| `Ctrl+N`, `Ctrl+O`, `Ctrl+S` | new material document, open a document, save it (the first save asks for a name, later ones write the same file; `Ctrl+Shift+S` or File > Save document as... picks another; a save over a file keeps what it held beside it, with `.bak` added to the name, replaced at every save); not while a text field has the keyboard |
| File > Open recent | the last 10 documents opened or saved, newest first; kept in the user settings file |
| File > Autosave | every 2 minutes by default, Off or another interval; unsaved changes are copied to a file named `<document>_<run>-<number>_autosave.prismdoc` beside the user settings (with one more number when a file of that name is there already, so that no autosave of an earlier run is overwritten), which the Log names and the next save removes. When the editor did not close cleanly, the next start asks about an autosave that is newer than its document or belongs to a document that was never saved: Recover opens it as unsaved changes of that file and renames the autosave file for the new run (later autosaves write it again; when the document's file was written after the autosave, it is left alone and Save asks for a name), Discard ends the question and keeps the autosave file. The settings file field `m_AutosaveIntervalSeconds` takes any value (0 is off, at least 10 otherwise) |
| left-drag on the material preview (Viewport panel) | sideways turns the shape, up and down tilts the view |
| mouse wheel over the material preview, middle-button drag on it | zoom, pan (the pan stops while part of the shape is still in the picture) |
| left-drag on the Model Viewer picture, mouse wheel over it | orbit the camera (the Orbit turn waits while the button is held), zoom |
| double-click the material preview or the Model Viewer picture | that camera goes back to its first view |
| File > Import MaterialX..., Export MaterialX... | MaterialX interchange |
| Help > Tours | guided tours that build a graph step by step ([WRITING_TOURS.md](WRITING_TOURS.md)) |
| View menu | mini map, grid, zoom, "Reset panel layout" |

[MANUAL_TESTING.md](MANUAL_TESTING.md) walks through every feature with the result to expect and a picture to compare with.

## Headless runs and screenshots

The editor runs without a display when it only has to render: `--smoke`, `--selftest` and `--screenshot` use SDL's dummy video driver and a hidden window.

```powershell
build/msvc/bin/Debug/prismlab_editor.exe --smoke                                            # prints "smoke ok: 3 frames (0 not drawn), driver dummy, scene pbr, crash folder ..., workers started N of N"
build/msvc/bin/Debug/prismlab_editor.exe --selftest                                         # scripted canvas checks, one line each, then a summary
build/msvc/bin/Debug/prismlab_editor.exe --scene pbr --screenshot out.png                   # one PNG, 1920x1080 by default
build/msvc/bin/Debug/prismlab_editor.exe --scene showcase --screenshot out.png --after 5 --size 1600x900
build/msvc/bin/Debug/prismlab_editor.exe --demo link --screenshot link.png --after 20       # a scripted interaction: link, box, hover, menu
build/msvc/bin/Debug/prismlab_editor.exe --open history --screenshot history.png            # focus a panel first
python -I Tools/scene_screenshots.py --compilers msvc                                       # every scene, checked, into build/screenshots
```

`--after N` renders N frames before the picture is taken (default 8).
`--open` takes `palette`, `search`, `framegraph`, `history`, `performance`, `model-viewer`, `model-viewer-graph`, `stress`, `stress-3d` or `stress-viewport`.
The demos fake the pointer for one frame inside the app; nothing is sent to the operating system.

### 4K captures and HiDPI displays

`--size` sets how many pixels the window has; `--ui-scale` sets how large the interface is drawn in them.
A 3840x2160 capture at `--ui-scale 2` has the proportions of a 1920x1080 capture at scale 1, with every interface glyph rasterized at its final size by Dear ImGui's dynamic font atlas (never a stretched bitmap); with `--renderer gpu` the node graph text uses MSDF glyphs, which stay sharp at any size:

```powershell
build/msvc/bin/Release/prismlab_editor.exe --scene pbr --reset-layout --renderer gpu --size 3840x2160 --ui-scale 2 --screenshot pilot_4k.png
```

Without `--ui-scale`, a headless run uses 1 so that screenshots and tests do not depend on the monitor, and a window uses the display's content scale that the platform does not already apply (SDL's window display scale divided by its pixel density), once; it follows the window to a display with another scale.
The log names the scale and where it came from, with the window and framebuffer sizes.
The pictures in the Viewport, the Model Viewer and the Renderer Stress panel are rendered at the pixel size of their panel (up to 3840 per side, resized once the panel has settled), so they stay sharp at any scale.

## Editor flags

The flags are generated from the reflected struct `editor::AppOptions` ([Source/Editor/AppOptions.h](../Source/Editor/AppOptions.h)).
Each has a long form (`--app.screenshot-path=out.png`) and, for the common ones, a short alias (`--screenshot out.png`).

| Alias | Long form | Meaning |
|---|---|---|
| `--scene NAME` | `--app.scene` | demo scene to open |
| `--screenshot FILE` | `--app.screenshot-path` | render headless and write the last frame as a PNG |
| `--after N` | `--app.screenshot-after-frames` | frames before the screenshot |
| `--size WxH` | `--app.size` | window or screenshot size |
| `--ui-scale F` | `--app.ui-scale` | UI scale from 0.5 to 4: fonts, panels, node graph and their hit tests; default 1 headless, the display's scale in a window |
| `--fullscreen` | `--app.is-fullscreen` | a borderless window covering the display |
| `--smoke` | `--app.is-smoke-run` | render a few frames headless and exit |
| `--selftest` | `--app.is-self-test` | run the scripted self test headless and exit |
| `--selftest-frames PREFIX` | `--app.self-test-frame-prefix` | record the self test to numbered PNG files named with this prefix |
| `--tour-frames PREFIX` | `--app.tour-frame-prefix` | record a headless tour to numbered PNG files named with this prefix |
| `--demo NAME` | `--app.demo-name` | scripted demo: `link`, `box`, `hover`, `menu` |
| `--open PANEL` | `--app.open-panel` | panel or popup to open on the first frames |
| `--select 1,2` | `--app.select-nodes` | nodes to select on the first frame |
| `--zoom Z`, `--focus N` | `--app.zoom`, `--app.focus-node` | first-frame view |
| `--reset-layout` | `--app.should-reset-layout` | rebuild the default dock layout even when `imgui.ini` has one |
| `--renderer NAME` | `--app.renderer-name` | `vulkan-native` (never falls back), `auto` (native Vulkan, else an SDL renderer), or an SDL renderer: `gpu`, `software`, ...; a window defaults to `auto`, a headless run to `software`; when native Vulkan cannot start (no Vulkan 1.3) an Android window draws with `gpu` (SDL's default when `gpu` cannot start) and a desktop window with SDL's default |
| `--jobs N` | `--app.worker-thread-count` | job system workers: `-1` = hardware threads minus one, `0` = everything on the main thread (easy to step through) |
| `--tour FILE`, `--tour-steps N` | `--app.tour-path`, `--app.tour-step-count` | start a guided tour and press Next N times |
| `--import FILE.mtlx` | `--app.import-path` | import a MaterialX file on the first frame; a file that does not import fails a headless run |
| `--report-timing` | `--app.should-report-timing` | print frame timings at exit |
| `--perf-hud` | `--app.should-show-performance-hud` | show the Performance HUD from the first frame (View > Performance HUD) |
| `--no-frame-limit` | `--app.should-disable-frame-limit` | never rest between frames (for benchmarks); by default frames are limited to save power |
| `--profile` | `--app.should-start-profiler` | start the Tracy client |
| `--zone-summary FILE` | `--app.zone-summary-path` | write a per-zone timing table (count, total, median, p99) |

## prismlab_render

The renderer without the editor: no window and no input, everything offscreen.
The golden-picture GPU tests run it, and it is the way to benchmark the renderer.

```powershell
build/msvc/bin/Debug/prismlab_render.exe --caps                                              # backend, device and every Vulkan tier with its state
build/msvc/bin/Debug/prismlab_render.exe --preview sphere.png --roughness 0.3 --metallic 1
build/msvc/bin/Debug/prismlab_render.exe --viewer grid --screenshot grid.png                  # PBR model viewer, material grid in the procedural sky
build/msvc/bin/Debug/prismlab_render.exe --viewer model.glb --env sky --screenshot model.png   # any glTF 2.0 file (.gltf or .glb)
build/msvc/bin/Debug/prismlab_render.exe --viewer lit-grid --light sun --shadow on --screenshot lit.png
build/msvc/bin/Debug/prismlab_render.exe --scene stress --instances 100000 --frames 200 --bench
build/msvc/bin/Release/prismlab_render.exe --viewer grid --bench --frames 600 --instances 5000  # the viewer's CPU time per frame, by stage
build/msvc/bin/Debug/prismlab_render.exe --golden-check Source/Render/Tests/Golden/preview_sphere.png
```

| Flag | Meaning |
|---|---|
| `--backend vulkan\|sdlgpu\|direct3d12\|sdlgpu-vulkan` | the GPU backend; default: native Vulkan when its probe passes, else SDL GPU |
| `--disable-tier bindless,indirect-count,...` | force the fallback of Vulkan feature tiers (`all` turns every tier off) |
| `--shaders DIR` | the compiled shaders, default `shaders/` next to the program |
| `--preview FILE`, `--shape S`, `--size N`, `--color r,g,b`, `--metallic M`, `--roughness R` | the material preview written as a PNG |
| `--screenshot FILE` | the picture of the viewer or the stress scene |
| `--viewer grid\|lit-grid\|alpha-blend\|clearcoat-transform\|normal-map\|transmission\|FILE` | the model viewer's scene |
| `--env studio\|sky\|FILE.hdr`, `--env-yaw R`, `--yaw R`, `--pitch R`, `--size N` | environment and camera of the viewer (angles in radians) |
| `--bloom on\|off`, `--bloom-intensity F`, `--exposure F`, `--distance-scale F`, `--ibl-size N`, `--background-size N`, `--background-peak L` | look of the viewer: bloom, exposure, environment cube sizes, brightest radiance of the visible backdrop |
| `--turntable DIR --frames F` | one full orbit of the camera written as `DIR/frame_0000.png` and on, F square frames |
| `--ibl-bench` | bake the environment on one thread and on the job system, print both times and compare the bytes |
| `--light model\|none\|sun\|point\|spot[,...]`, `--shadow on\|off`, `--shadow-size N`, `--sun-scale S` | direct lights of the viewer |
| `--tangents on\|off` | vertex tangents of the `normal-map` scene |
| `--particles N`, `--models a.glb,b.glb`, `--meshes N`, `--material-variants N` | GPU particles; models instanced in the stress scene; number of meshes; tint variants of the stress scene's materials (default 32); with `--models` the scene is lit by `Assets/studio.exr` when found |
| `--no-env`, `--no-tint` | the showcase without the default studio environment; every copy keeps the model's own colours |
| `--lods N` | simplified levels of detail per primitive of an imported model |
| `--scene stress`, `--instances N`, `--frames F`, `--animate P`, `--cull cpu\|gpu\|auto`, `--occlusion on\|off`, `--frame-graph`, `--bench`, `--supersample N`, `--packed-instances`, `--frame-slots 1\|2` | the stress scene and its benchmark; `--supersample N` renders at N times `--size` (1 to 4) and averages down; `--frame-slots` asks the device for one or two frame slots; `--cull` defaults to `auto` (the GPU culling probe's recommendation); `--frame-graph` prints the frame graph plan. `--bench` without `--screenshot` is the CPU benchmark (no GPU device): it refuses the GPU path's options (`--backend`, `--cull`, `--occlusion`, `--frame-graph`, `--particles`, `--models`, ...) with exit code 2 |
| `--viewer ... --bench`, `--frames F`, `--instances N` | the model viewer's benchmark: CPU milliseconds per frame by stage ([Render module page](Modules/Render.md)) |
| `--golden-check FILE`, `--viewer-golden FILE`, ... `[--write]` | render a picture and compare it with a stored golden; `--write` replaces the golden ([TESTING.md](TESTING.md#golden-images)) |
| `--actual-dir DIR` | golden checks also save the rendered image in DIR |
| `--stdout-file FILE` | write the output to a file and end it with `EXIT=<code>` (for Android, which has no console) |

An unknown option, or an option without its value, is a usage error: `prismlab_render` prints it and exits with code 2.

Exit code 77 means skipped: no suitable GPU, or no compiled shaders.
Options are parsed in [Source/Render/Tools/RenderTool.cpp](../Source/Render/Tools/RenderTool.cpp); its header comment describes the modes.
`PRISMLAB_VULKAN_VALIDATION=1` loads the Vulkan validation layer.

## prismlab_cli

```powershell
build/msvc/bin/Debug/prismlab_cli.exe --version
build/msvc/bin/Debug/prismlab_cli.exe --export-mtlx sample.mtlx                                  # the built-in "copper" sample (--sample NAME)
build/msvc/bin/Debug/prismlab_cli.exe --import-mtlx sample.mtlx --export-mtlx again.mtlx --hlsl sample.hlsl
build/msvc/bin/Debug/prismlab_cli.exe --import-mtlx Source/Material/Tests/Mtlx/standard_surface.mtlx
```

`--import-mtlx` reads a MaterialX file, compiles it and lists every node or input it could not map as a warning.
`--material NAME` picks one material of a file that holds several.
`--cache-lines NAME|all [--cache-line-bytes N]` prints the cache-line layout and padding of a reflected struct (or of all of them) and needs no other option.
Exit code 0 is success, 1 a failed operation (the reason is on stderr), 2 a usage error.

## Profiling

PrismLab records zones through the `PROFILE_*` macros of [Source/Profile](Modules/Profile.md).

- **Tracy.** Start the editor with `--profile`, then connect the Tracy profiler (or `tracy-capture`) to `127.0.0.1`.
  Every job shows as a zone named after the job.
  The Tracy client is built in when `ENGINE_PROFILER=tracy` (the default).
- **Zone statistics without Tracy.** `--zone-summary zones.txt` writes a table of every zone: count, total, median and p99.
- **Frame timings.** `--report-timing` prints the frame times at exit, for example `--scene stress --report-timing --screenshot out.png --after 30`.
- **Live numbers.** The Performance tab (beside Log, Frame Graph and History) and the corner HUD (View > Performance HUD, `--perf-hud`) show what the editor measures each frame: FPS, frame time with p50 and p95 over the last 120 frames and a sparkline marking the 8.33 ms (120 FPS) and 16.67 ms (60 FPS) budgets, CPU time (canvas and the rest), GPU time from the renderer's timestamps (`n/a` without them), draws, triangles, uploaded KiB, the counting heap (Debug builds) and the main thread's scratch arena, device, backend, resolution, UI scale and thermal state.

## Android

`python -I Tools/android.py run --abi x86_64 --args "--scene showcase"` builds the APK, starts the emulator without a window, launches the editor with those flags and saves the log and a screenshot under `build/android-logs`.
The editor runs landscape only (`sensorLandscape`: it turns between the two landscape sides with the device) and draws with native Vulkan, or with SDL's `gpu` renderer when the device has no Vulkan 1.3, unless `--renderer` names another.
`python -I Tools/android.py render` runs `prismlab_render` on the device.
See [BUILDING.md](BUILDING.md#android) and [PLATFORM_STATUS.md](PLATFORM_STATUS.md).
