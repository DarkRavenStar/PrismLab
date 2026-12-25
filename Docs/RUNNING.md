# Running PrismLab

This page shows how to start the three programs a build makes, which flags each one takes, and how to profile.
It is for someone who has built the project ([BUILDING.md](BUILDING.md)) and wants to use it.

A build puts three programs in `Build/<PresetFolder>/Bin/<config>/`:

- `PrismLabEditor`: the node editor, with a live PBR material preview.
- `PrismLabRender`: the renderer on the command line, offscreen.
- `PrismLabCLI`:
  MaterialX import and export, HLSL output and a struct layout report.

The examples use the `msvc` Debug build.
Replace the folder with the one of your preset (see [BUILDING.md](BUILDING.md#what-a-build-produces)).
`PrismLabEditor` and `PrismLabCLI` print their flags with `--help`.
The flags of `PrismLabRender` are in the [table below](#prismlabrender).
The keys and gestures of the editor are listed in [EDITOR_FEATURES.md](EDITOR_FEATURES.md#keyboard-shortcuts-and-mouse-gestures).

## Contents

- [The editor](#the-editor)
- [Headless runs and screenshots](#headless-runs-and-screenshots)
- [Editor flags](#editor-flags)
- [PrismLabRender](#prismlabrender)
- [PrismLabCLI](#prismlabcli)
- [Profiling](#profiling)
- [Android](#android)

## The editor

```powershell
Build/MSVC/Bin/Debug/PrismLabEditor.exe --scene pbr
```

`--scene` picks the demo document the editor opens:

| Scene | What opens |
|---|---|
| `pbr` | a material graph with the live PBR preview, compiled to HLSL as you edit ([picture](Screenshots/PBRLive.png)) |
| `pbr_error` | the same graph with an error, to see how errors are shown ([picture](Screenshots/PBRError.png)) |
| `material` | the "copper" material: 12 nodes, 13 links, two frames ([picture](Screenshots/Material.png)) |
| `showcase` | every node card state: selected, errored, bypassed, collapsed, with preview ([picture](Screenshots/Showcase.png)) |
| `stress` | 200 nodes of every socket type, frames and reroutes; the status bar shows the frame time ([picture](Screenshots/Stress.png)) |
| `empty` | an empty canvas |

Without `--scene` the editor opens `pbr`.
A window that is asked for a scene it cannot build falls back to `material` and says so in the Log; a headless run fails with `unknown scene` instead.
`--selftest` and `--demo` run on the `material` scene only.

### A first look

1. Open the `pbr` scene and click a node.
   The Inspector on the right shows its inputs.
2. Drag a number on a card, or change it in the Inspector.
   The node and the preview follow.
3. Press `Shift+A` and type a node name to add a node.
   Drag from an output dot to an input dot to link two nodes.
4. Press `Ctrl+Z` and `Ctrl+Shift+Z` to undo and redo.
   The History panel shows the undo tree with its branches.
5. Press `F1` to list every key and gesture.
   `F1` does nothing while a text field has the keyboard or a question is open.
6. Open Help > Tours to play a guided tour that builds a graph step by step ([WRITING_TOURS.md](WRITING_TOURS.md)).

[MANUAL_TESTING.md](MANUAL_TESTING.md) walks through every feature with the result to expect and a picture to compare with.

### Moving the view

- **Mouse wheel over the canvas**: zoom at the cursor, 10 percent per notch.
- **Right-button drag, middle-button drag, Space+left drag, or two fingers on a touch screen**: pan.
- **Right click without moving**: context menu.
- **Touch: hold one finger still for half a second**: context menu.
  Moving beyond a small threshold, or a second finger, cancels the hold.
- **`Ctrl+J`, `Home`, `.`**:
  frame the selection with a new frame, fit all, fit the selection.
- **Hold a node, box or link drag at an edge of the canvas**:
  the view pans toward that edge after 0.4 seconds there (at once beyond the edge), faster the closer the cursor is to it.

### Selecting

- **Click a node, Shift+click, Ctrl+click**: select only it, add it, toggle it.
- **Left-drag on empty canvas, also inside a frame**: box select.
  Shift adds, Ctrl inverts, Alt removes.
- **`A` or `Ctrl+A`, `Alt+A`**: select all, select none.
- **Ctrl+Shift+click a node**: preview that node.

### Editing values

- **Drag a number on a card, double-click it to type**: change the value of an unlinked input.
  Shift makes the steps ten times finer.
  A vector has one field per component.
- **Click an on/off box or a colour on a card**: toggle it, or pick a colour.
- **Reset in the Inspector, or right click on a value on a card**:
  back to the default of the node type (for a vector, all of it or the clicked component).

### Nodes and links

- **`Shift+A`, `Ctrl+P`**: add a node, open the command palette.
- **`X`, `M`**: delete, bypass.
- **`Ctrl+Delete` or `Ctrl+Backspace`**: delete the selected nodes and keep the chains through them.
  What fed a removed node is linked to what that node fed, where the types fit.
  Also in the Edit menu and the context menu.
- **Left-drag a node**: move the selection (Ctrl snaps to the grid).
- **Drop a dragged node on a link**: insert it into the link.
  This works for one node without links of its own, with an input and an output that fit.
- **Hold `Alt` while releasing a dragged node**:
  only move it; no link is highlighted and nothing is inserted.
- **Drag from an output or an unlinked input and drop on empty canvas**: create a connected node.
- **Drag a linked input and drop on empty canvas**: remove its link.
- **Drag a link and drop on a node's body**:
  connect its first free input that fits (dragging from an input: its first output that fits).
- **Click a link, then `X` or `Delete`**: remove that link.
- **`Alt`+click a link or a socket**: remove that link, or every link of the socket.

### Clipboard and history

- **`Ctrl+C`, `Ctrl+X`, `Ctrl+V`**:
  copy, cut and paste the selected nodes with the links among them.
  A paste lands at the pointer when it is over the graph, beside the originals otherwise, or in the middle of the view when that place is out of view.
  Also in the Edit menu and the context menu.
- **`Shift+D` or `Ctrl+D`**: duplicate the selected nodes; the clipboard stays as it is.
- **`Ctrl+Z`, `Ctrl+Shift+Z`**: undo and redo.

### Documents

- **`Ctrl+N`, `Ctrl+O`, `Ctrl+S`**: new material document, open a document, save it.
  The first save asks for a name; later ones write the same file.
  `Ctrl+Shift+S` or File > Save document as... picks another file.
  A save over a file keeps what it held beside it, with `.bak` added to the name, replaced at every save.
  When another program wrote the file while the save ran, what it wrote is kept with `.replaced` added to the name, which no save replaces; `.bak` holds what the file held when the save began, and the Log says so.
  Not covered: two programs that both replace the file by renaming another file over it at the same moment.
  When another program changed the file since the editor opened or saved it, Save asks first: Overwrite (that change becomes the `.bak`), Save as... or Cancel.
  The content decides, not the file's time; a file that was deleted is written again without a question.
  A scripted run does not ask: it writes nothing, prints the reason and ends with exit code 1.
  The Outliner's Save asks in the same case with Replace file; it keeps no `.bak`.
  These keys do nothing while a text field has the keyboard.
- **File > Open recent**:
  the last 10 documents opened or saved, newest first, kept in the user settings file.
- **File > Import MaterialX..., Export MaterialX...**: MaterialX interchange.
  A graph holds no pictures: an Image Texture node reads one of four texture slots, which are white in the Viewport and hold the first four images of the loaded model in the Model Viewer.
- **File > Autosave**: Off or every 1, 2, 5 or 10 minutes (2 by default).
  Unsaved changes are copied to a file named `<document>_<run>-<number>_autosave.prismdoc` beside the user settings.
  Off stops the timed copies only: one is still written when the run may end without asking (the graphics device is lost, or the app goes to the background or is low on memory).
  The Log names the file, and the next save removes it.
  An autosave never overwrites a file that is already there: its name gets one more number.
  The user settings (`settings.json`), the autosaves and the crash files are in the folder `SDL_GetPrefPath` gives the application, on Windows `%APPDATA%\PrismLab\PrismLab\`.
  A settings file that cannot be read is left as it is: the Log names it, and settings are not saved in that run.
  With two copies of the editor open, each saves only the settings that it changed and adds the files that it opened, so neither undoes the other's.
  Unsaved edits in the Outliner are copied the same way, to `<model>_<run>-0_autosave.scene.json`.
  The settings field `m_AutosaveIntervalSeconds` takes any value: 0 is off, anything else is at least 10 seconds.
- **After an unclean exit**, the next start asks about an autosave that holds something its document does not, or whose document was never saved.
  When the document was saved again since, the question says so.
  Recover opens it as unsaved changes of that file and renames the autosave file for the new run.
  When the document's file was changed after the autosave, the autosave is left alone and Save asks for a name.
  When another program changed the file earlier, Save asks before it replaces that change.
  For a scene of the Outliner, Recover shows its model and then opens the scene as unsaved edits of the file named in the Outliner before.
  Discard ends the question and keeps the autosave file.
  When that model's file is gone, the Outliner and the Log name the autosave file instead, which Load opens.

### The pictures

- **Left-drag on the material preview (Viewport panel)**: sideways turns the shape, up and down tilts the view.
- **Mouse wheel over the preview, middle-button drag on it**:
  zoom, pan (the pan stops while part of the shape is still in the picture).
- **Left-drag on the Model Viewer picture, mouse wheel over it**: orbit the camera, zoom.
  The Orbit turn waits while the button is held.
- **Double-click the preview or the Model Viewer picture**: that camera goes back to its first view.
- **View menu**: mini map, grid, zoom controls, "Reset panel layout".

## Headless runs and screenshots

The editor runs without a display when it only has to render.
`--smoke`, `--selftest`, `--screenshot` and `--tour-frames` run headless in a hidden window; they use SDL's dummy video driver unless `--renderer` is given.

```powershell
Build/MSVC/Bin/Debug/PrismLabEditor.exe --smoke                                            # prints "smoke ok: 3 frames (0 not drawn), driver dummy, scene pbr, crash folder ..., workers started N of N"
Build/MSVC/Bin/Debug/PrismLabEditor.exe --selftest                                         # scripted canvas checks, one line each, then a summary
Build/MSVC/Bin/Debug/PrismLabEditor.exe --scene pbr --screenshot out.png                   # one PNG, 1920x1080 by default
Build/MSVC/Bin/Debug/PrismLabEditor.exe --scene showcase --screenshot out.png --after 5 --size 1600x900
Build/MSVC/Bin/Debug/PrismLabEditor.exe --demo link --screenshot link.png --after 20       # a scripted interaction: link, box, hover, menu
Build/MSVC/Bin/Debug/PrismLabEditor.exe --open history --screenshot history.png            # focus a panel first
python -I Tools/SceneScreenshots.py --compilers msvc                                       # every scene, checked, into Build/Screenshots
```

- `--after N` renders N frames before the picture is taken (default 8).
  A run that is told to end earlier (Ctrl+C) exits with code 1.
- `--open` takes `palette`, `search`, `framegraph`, `history`, `performance`, `model-viewer`, `model-viewer-graph`, `stress`, `stress-3d` or `stress-viewport`, or several of them separated by commas (`--open palette,history`): the panels come to the front, then the popup opens.
- The demos fake the pointer for one frame inside the app; nothing is sent to the operating system.
- A build made with `ENGINE_EDITOR_SELFTEST=OFF`, which the release packages are, refuses `--selftest` and `--demo` with exit code 2.

### 4K captures and HiDPI displays

`--size` sets how many pixels the window has; `--ui-scale` sets how large the interface is drawn in them.
A 3840x2160 capture at `--ui-scale 2` has the proportions of a 1920x1080 capture at scale 1.
Every interface glyph is rasterized at its final size by Dear ImGui's dynamic font atlas, never as a stretched bitmap.
With `--renderer gpu` the node graph text uses MSDF glyphs, which stay sharp at any size.

```powershell
Build/MSVC/Bin/Release/PrismLabEditor.exe --scene pbr --reset-layout --renderer gpu --size 3840x2160 --ui-scale 2 --screenshot editor_4k.png
```

- Without `--ui-scale`, a headless run uses 1, so that screenshots and tests do not depend on the monitor.
- Without `--ui-scale`, a window uses the display's content scale that the platform does not already apply (SDL's window display scale divided by its pixel density), once.
  It follows the window to a display with another scale.
- The log names the scale and where it came from, with the window and framebuffer sizes.
- The pictures in the Viewport, the Model Viewer and the Renderer Stress panel are rendered at the pixel size of their panel (up to 3840 per side, resized once the panel has settled), so they stay sharp at any scale.

## Editor flags

The flags are generated from the reflected struct `editor::AppOptions` ([Source/Editor/AppOptions.h](../Source/Editor/AppOptions.h)).
Each has a long form (`--app.screenshot-path=out.png`) and, for the common ones, a short alias (`--screenshot out.png`); the aliases are listed in [Source/Editor/EditorArguments.cpp](../Source/Editor/EditorArguments.cpp).
An unknown flag is an error.
The OpenHarmony app also reads extra arguments from an `arguments.txt` in its raw files, one per line; no other build reads one.
`--size` and `--fullscreen` cannot be combined.
`--selftest-frames` needs `--selftest` and no other scripted mode.
`--tour-frames` needs `--tour` and no other scripted mode or `--tour-steps`.

| Alias | Long form | Meaning |
|---|---|---|
| `--scene NAME` | `--app.scene` | demo scene to open |
| `--screenshot FILE` | `--app.screenshot-path` | render headless and write the last frame as a PNG |
| `--after N` | `--app.screenshot-after-frames` | frames before the screenshot |
| `--size WxH` | `--app.size` | window or screenshot size, each side from 1 to 16384 pixels |
| `--ui-scale F` | `--app.ui-scale` | UI scale from 0.5 to 4: fonts, panels, node graph and their hit tests; default 1 headless, the display's scale in a window |
| `--fullscreen` | `--app.is-fullscreen` | a borderless window covering the display |
| `--smoke` | `--app.is-smoke-run` | render a few frames headless and exit |
| `--selftest` | `--app.is-self-test` | run the scripted self test headless and exit |
| `--selftest-frames PREFIX` | `--app.self-test-frame-prefix` | record the self test to numbered PNG files named with this prefix |
| `--tour-frames PREFIX` | `--app.tour-frame-prefix` | record a headless tour to numbered PNG files named with this prefix |
| `--tour-play` | `--app.should-play-tour` | with `--tour`, the tour takes its next step by itself (a presentation, a screen recording); until the tour ends, or a key, click or touch takes the window over (from then on the Next button takes the steps), the on-screen keyboard stays closed, nothing asks and no autosave file is written; recovery of an earlier run is offered at the next start without this flag |
| `--demo NAME` | `--app.demo-name` | scripted demo: `link`, `box`, `hover`, `menu` |
| `--open PANEL[,PANEL...]` | `--app.open-panel` | panels and popups to open on the first frames |
| `--select 1,2` | `--app.select-nodes` | nodes to select on the first frame |
| `--zoom Z`, `--focus N` | `--app.zoom`, `--app.focus-node` | first-frame view |
| `--reset-layout` | `--app.should-reset-layout` | rebuild the default dock layout even when `imgui.ini` has one |
| `--renderer NAME` | `--app.renderer-name` | see below |
| `--cull MODE` | `--app.cull-mode` | `auto`, `cpu` or `gpu`: culling of the editor's renderers; see below |
| `--jobs N` | `--app.worker-thread-count` | job system workers: `-1` = hardware threads minus one, `0` = everything on the main thread (easy to step through) |
| `--tour FILE`, `--tour-steps N` | `--app.tour-path`, `--app.tour-step-count` | start a guided tour and press Next N times |
| `--import FILE.mtlx` | `--app.import-path` | import a MaterialX file on the first frame; a file that does not import fails a headless run |
| `--document FILE.prismdoc` | `--app.document-path` | open an editor document on the first frame; a document that does not open, opens with a warning, or whose material does not compile fails a headless run (a window stays open and shows the problem in the Log) |
| `--save-document FILE.prismdoc` | `--app.save-document-path` | save the open document after `--smoke` or `--screenshot`; a scene that cannot be saved fails the run |
| `--report-timing` | `--app.should-report-timing` | print frame timings at exit |
| `--perf-hud` | `--app.should-show-performance-hud` | show the Performance HUD from the first frame (View > Performance HUD) |
| `--no-frame-limit` | `--app.should-disable-frame-limit` | never rest between frames (for benchmarks); by default frames are limited to save power |
| `--profile` | `--app.should-start-profiler` | start the Tracy client |
| `--zone-summary FILE` | `--app.zone-summary-path` | write a per-zone timing table (count, total, median, p99); exit code 1 when it cannot be written |

`--renderer` takes:

- `vulkan-native`: native Vulkan, never falls back.
- `auto`: native Vulkan, else an SDL renderer.
- an SDL renderer name such as `gpu` or `software`.

A window defaults to `auto`, a headless run to `software`.
When native Vulkan cannot start (no Vulkan 1.3), an Android window draws with `gpu` (SDL's default when `gpu` cannot start) and a desktop window with SDL's default.

`--cull` sets the culling of the editor's renderers (the stress picture and the material preview):

- `auto` (the default): the device's GPU culling probe decides, as in `PrismLabRender --cull auto`.
  On desktop the GPU culls from 30,000 instance rows; a renderer that already culls on the GPU keeps it down to 24,000 rows.
  On Android and OpenHarmony the GPU culls at any size; that choice rests on measurements on a single phone, a Pixel 6 Pro (Mali), at 10,000 instances; other GPUs and smaller scenes are untested, so the one-instance material preview keeps the 30,000 crossover there.
- `cpu` or `gpu`: force a path.

A device without indirect draw, or a GPU culler that cannot be created, leaves that renderer on the CPU path (logged once; a later renderer tries again).
The Performance panel shows the policy and the path each renderer took in its last frame.
A `--smoke` or `--screenshot` run with `cpu` or `gpu` fails when a frame took the other path or a GPU culler failed on a device with indirect draw.
It exits 77 when it cannot check: no frame drawn (no GPU device, or the three `--smoke` frames end before the stress picture), or, for `gpu`, no indirect draw.

Environment variables the editor reads:

- `PRISMLAB_MODELS`, `PRISMLAB_ENVIRONMENTS`:
  start folders of the Model Viewer's model (`.gltf`, `.glb`) and environment (`.hdr`, `.exr`) lists; an unset one starts as the bundled `Assets/` folder, found above the program or the current directory.
- `PRISMLAB_CPU_CANVAS`: draw the node canvas on the CPU.
- `PRISMLAB_FAIL_DEVICE_RECOVERY`:
  a test's switch: after a lost Vulkan device every attempt to make it again fails; `crash` ends the process inside the recovery.
- `PRISMLAB_TEST_AUTOSAVE_FOLDER`:
  a test's switch: a headless run with `--inject-device-loss` edits its document and writes autosaves into this folder.
- `PRISMLAB_PLANNED_BARRIERS`:
  `0` turns the planned Vulkan barriers off; they are on by default.
- `PRISMLAB_VULKAN_VALIDATION`: `1` loads the Vulkan validation layer.

## PrismLabRender

The renderer without the editor: no window and no input, everything offscreen.
The golden-picture GPU tests run it, and it is the way to benchmark the renderer.

```powershell
Build/MSVC/Bin/Debug/PrismLabRender.exe --caps                                              # backend, device and every Vulkan tier with its state
Build/MSVC/Bin/Debug/PrismLabRender.exe --preview sphere.png --roughness 0.3 --metallic 1
Build/MSVC/Bin/Debug/PrismLabRender.exe --viewer grid --screenshot grid.png                  # PBR model viewer, material grid in the bundled studio environment
Build/MSVC/Bin/Debug/PrismLabRender.exe --viewer model.glb --env sky --screenshot model.png   # any glTF 2.0 file (.gltf or .glb)
Build/MSVC/Bin/Debug/PrismLabRender.exe --viewer lit-grid --light sun --shadow on --screenshot lit.png
Build/MSVC/Bin/Debug/PrismLabRender.exe --scene stress --instances 100000 --frames 200 --bench
Build/MSVC/Bin/Release/PrismLabRender.exe --viewer grid --bench --frames 600 --instances 5000  # the viewer's CPU time per frame, by stage
Build/MSVC/Bin/Debug/PrismLabRender.exe --golden-check Source/Render/Tests/Golden/PreviewSphere.png
```

| Flag | Meaning |
|---|---|
| `--backend vulkan\|sdlgpu\|direct3d12\|sdlgpu-vulkan` | the GPU backend; default: native Vulkan when its probe passes, else SDL GPU |
| `--disable-tier bindless,indirect-count,...` | force the fallback of Vulkan feature tiers (`all` turns every tier off) |
| `--shaders DIR` | the compiled shaders, default `Shaders/` next to the program |
| `--preview FILE`, `--shape S`, `--size N`, `--color r,g,b`, `--metallic M`, `--roughness R` | the material preview written as a PNG |
| `--screenshot FILE` | the picture of the viewer or the stress scene |
| `--viewer grid\|lit-grid\|alpha-blend\|clearcoat-transform\|normal-map\|transmission\|FILE` | the model viewer's scene |
| `--env studio\|sky\|FILE.hdr`, `--env-yaw R`, `--yaw R`, `--pitch R`, `--size N` | environment (default `studio`, the procedural sky when `Assets/Studio.exr` is not found) and camera of the viewer (angles in radians); its picture is square, N pixels a side |
| `--bloom on\|off`, `--bloom-intensity F`, `--exposure F`, `--distance-scale F`, `--ibl-size N`, `--background-size N`, `--background-peak L`, `--hdr-format auto\|rgba16f\|rg11b10f` | look of the viewer: bloom, exposure, environment cube sizes, brightest radiance of the visible backdrop, HDR target format |
| `--viewer M --turntable DIR --frames F` | one full orbit of the camera written as `DIR/frame_0000.png` and on, F square frames |
| `--ibl-bench` | bake the environment on one thread and on the job system, print both times and compare the bytes |
| `--light model\|none\|sun\|point\|spot[,...]`, `--shadow on\|off`, `--shadow-size N`, `--sun-scale S` | direct lights of the viewer |
| `--tangents on\|off` | vertex tangents of the `normal-map` scene |
| `--particles N`, `--models a.glb,b.glb`, `--meshes N`, `--material-variants N` | GPU particles; models instanced in the stress scene; number of meshes (at least the 5 shapes, at most 4096); tint variants of the stress scene's materials (default 32, at most 65536); with `--models` the scene is lit by `Assets/Studio.exr` when found |
| `--no-env`, `--no-tint` | the showcase without the default studio environment; every copy keeps the model's own colours |
| `--lods N` | simplified levels of detail per primitive of an imported model |
| `--scene stress`, `--instances N`, `--frames F`, `--animate P`, `--cull cpu\|gpu\|auto`, `--occlusion on\|off`, `--frame-graph`, `--bench`, `--supersample N`, `--packed-instances on\|off`, `--frame-slots 1\|2` | the stress scene and its benchmark; see the notes below |
| `--msaa 1\|2\|4\|8` | samples per pixel (MSAA) of `--preview` and the GPU stress scene: default 1; the device may give fewer than asked, the most it has below the request (`--caps` lists the counts); with `--occlusion on` a count above 1 needs a device with a MAX depth resolve (native Vulkan, `--caps` and the start-up log say whether it has one), because the occlusion pass reads the depth resolved with MAX; elsewhere the GPU stress run is a usage error (exit code 2); golden checks always draw one sample |
| `--viewer ... --bench`, `--frames F`, `--instances N` | the model viewer's benchmark: CPU milliseconds per frame by stage ([Render module page](Modules/Render.md)) |
| `--golden-check FILE`, `--viewer-golden FILE`, `--viewer-studio-golden FILE`, `--viewer-lights-golden FILE`, `--viewer-alpha-golden FILE`, `--viewer-coat-golden FILE`, `--viewer-normal-golden FILE`, each with `[--write]` | render a picture and compare it with a stored golden; `--write` replaces the golden ([TESTING.md](TESTING.md#golden-images)) |
| `--actual-dir DIR` | golden checks also save the rendered image in DIR |
| `--renderdoc-capture PREFIX` | one RenderDoc capture (`PREFIX_frameN.rdc`) of the picture's frame of `--viewer` or the last frame of `--scene stress`, taken through RenderDoc's in-application API: no window, no present, no `renderdoccmd` needed; see the notes below |
| `--stdout-file FILE` | write the output and the messages to a file and end it with `EXIT=<code>` (for Android, which has no console) |

Notes on the stress scene:

- `--supersample N` renders at N times `--size` (1 to 4) and averages down.
- `--frame-slots` asks the device for one or two frame slots.
- `--cull` defaults to `auto`, the recommendation of the GPU culling probe.
- `--frame-graph` prints the frame graph plan.
- `--renderdoc-capture` loads RenderDoc's library (`renderdoc.dll`, `librenderdoc.so`; `PRISMLAB_RENDERDOC_LIBRARY` names another file) before the device is made, only when the option is given, and starts and ends the capture around that one frame.
  If the library is not found the tool prints it and exits with code 1; without the option nothing of RenderDoc is loaded.
  Under `renderdoccmd capture` the injected library is reused.
- `--bench` without `--screenshot` is the CPU benchmark and opens no GPU device.
  It refuses the options of the GPU path (`--backend`, `--cull`, `--occlusion`, `--packed-instances`, `--frame-graph`, `--particles`, `--models`, `--supersample`, `--frame-slots`, `--disable-tier`, `--msaa`, `--renderdoc-capture`) with exit code 2.

An unknown option, an option without its value, or text where a number belongs is a usage error: `PrismLabRender` prints it and exits with code 2.
Exit code 77 means skipped: no suitable GPU, or no compiled shaders; a `--shaders` folder without them is an error (exit code 1).
Options are parsed in [Source/Render/Tools/RenderTool.cpp](../Source/Render/Tools/RenderTool.cpp); its header comment describes the modes.

## PrismLabCLI

```powershell
Build/MSVC/Bin/Debug/PrismLabCLI.exe --version
Build/MSVC/Bin/Debug/PrismLabCLI.exe --export-mtlx sample.mtlx                                  # the built-in "copper" sample (--sample NAME)
Build/MSVC/Bin/Debug/PrismLabCLI.exe --import-mtlx sample.mtlx --export-mtlx again.mtlx --hlsl sample.hlsl
Build/MSVC/Bin/Debug/PrismLabCLI.exe --import-mtlx Source/Material/Tests/Mtlx/StandardSurface.mtlx
```

- `--import-mtlx` reads a MaterialX file, compiles it and lists every node or input it could not map as a warning.
- `--material NAME` picks one material of a file that holds several.
- `--hlsl FILE` writes the compiled HLSL and needs `--import-mtlx`.
- `--cache-lines NAME|all [--cache-line-bytes N]` prints the cache-line layout and padding of the reflected structs whose name contains NAME (or of all of them) and needs no other option ([TOOLS.md](TOOLS.md#prismlabcli---cache-lines)).
- Exit code 0 is success, 1 a failed operation (the reason is on stderr), 2 a usage error.

## Profiling

PrismLab records zones through the `PROFILE_*` macros of [Source/Profile](Modules/Profile.md).

- **Tracy.**
  Start the editor with `--profile`, then connect the Tracy profiler (or `tracy-capture`) to `127.0.0.1`.
  Every job shows as a zone named after the job.
  The Tracy client is built in when `ENGINE_PROFILER=tracy` (the default).
- **Zone statistics without Tracy.** `--zone-summary zones.txt` writes a table of every zone: count, total, median and p99.
- **Frame timings.** `--report-timing` prints the frame times at exit, for example `--scene stress --report-timing --screenshot out.png --after 30`.
- **Live numbers.**
  The Performance tab (beside Log, Frame Graph and History) and the corner HUD (View > Performance HUD, `--perf-hud`) show what the editor measures each frame.
  The graph moves every frame; the numbers change twice a second, so they can be read.
  FPS and the times are the average since the last change; draws, triangles and KiB are those of the newest frame:
  - FPS and the frame time, its p50 and p95 over the last 120 frames, with a sparkline that marks the 8.33 ms (120 FPS) and 16.67 ms (60 FPS) budgets.
  - CPU time (canvas and the rest), and GPU time from the renderer's timestamps (`n/a` without them, and while no panel draws a picture).
  - Draws, triangles and uploaded KiB.
  - The counting heap (Debug builds) and the main thread's scratch arena.
  - Device, backend, resolution, UI scale and thermal state.

## Android

```powershell
python -I Tools/Android.py run --abi x86_64 --args "--scene showcase"
```

This builds the APK, starts the emulator without a window, launches the editor with those flags and saves the log and a screenshot under `Build/AndroidLogs`.

- The editor runs landscape only (`sensorLandscape`): it turns between the two landscape sides with the device.
- It draws with native Vulkan, or with SDL's `gpu` renderer when the device has no Vulkan 1.3, unless `--renderer` names another.
- `python -I Tools/Android.py render` runs `PrismLabRender` on the device.

See [BUILDING.md](BUILDING.md#7-android) and [PLATFORM_STATUS.md](PLATFORM_STATUS.md).
