# Manual testing

This page is a guided check of everything the project can do, in about 30 minutes.
It is for a tester or contributor who wants to see each feature work with their own eyes.
Every section gives numbered steps and what to expect.

Commands are for a PowerShell terminal opened in the repository root unless it says otherwise.
They use the `window` preset; after a build with another preset, replace `build\window` with `build\<preset>` (for example `build\msvc`).
Steps that open a window or need your eyes are marked: check those by eye.
Pictures that show what to expect are committed in [Docs/Screenshots](Screenshots).

## 1. Open the workspace

1. VS Code: File > Open Folder, the repository root.
   In a fresh clone run `python -I Tools/Deps.py init` first (task `prismlab: deps init`); it downloads the pinned dependencies.
2. Check the dependencies and compilers are found:
   ```
   python -I Tools/Deps.py status
   python -I Tools/Toolchains.py list
   ```
   You should see `sdl`, `imgui`, `doctest`, `mimalloc` and `glslang` all `ok`, and every preset you installed (`window msvc clang-cl clang zig android-arm64 android-x86_64 ohos-arm64 ohos-x86_64 linux-gcc linux-clang`) `found`.
3. IntelliSense (clangd) reads `compile_commands.json` in the repository root (`.clangd` sets `CompilationDatabase: .`).
   The first build task or F5 writes it when it is missing; run `prismlab: generate compile_commands.json` to write it again.
   The task `prismlab: ensure compile_commands.json` also writes it when the folder opens, if you allow automatic tasks (**Tasks: Manage Automatic Tasks**; off by default).
   Then run the command **clangd: Restart language server** (Ctrl+Shift+P).
   The restart is needed because a clangd that started before the compile database existed keeps the flags it guessed, and every header shows "Unknown type name 'u8'" or "undeclared identifier 'core'".
   Closing and reopening the file or touching `.clangd` does not help.
   Only a new clangd process does.
   Switch Source/Header (Alt+O) works from headers after clangd's background index has finished the first time.

## 2. VS Code: extensions, tasks and debugging

The files in `.vscode` that this page uses are `extensions.json`, `tasks.json` and `launch.json` (the folder also holds `settings.json` and `c_cpp_properties.json`).

### Extensions (`extensions.json`)

VS Code offers to install these when you open the folder (or run **Extensions: Show Recommended Extensions**).

- `llvm-vs-code-extensions.vscode-clangd`: IntelliSense (step 1).
- `ms-vscode.cmake-tools`: CMake support.
- `ms-vscode.cpptools`:
  Microsoft C/C++, which provides the `cppdbg` and `cppvsdbg` debuggers used by `launch.json`.
  `.vscode/settings.json` already sets `C_Cpp.intelliSenseEngine` to `disabled`, so clangd does the IntelliSense.
- `TimGJones.hlsltools`: highlighting and navigation in the `.hlsl` shaders.

The project's formatter extension, `codeformat-cpp`, is not in this list; see [TOOLS.md](TOOLS.md#the-vs-code-extension) and [its manual test](#formatter-and-vs-code-extension).

### Tasks (`tasks.json`, Terminal > Run Task)

Each task only calls one of the commands below.
Run it from Terminal > Run Task and check that it does the same as the command.

| Task | Same as |
|---|---|
| `prismlab: deps init` | `python -IB Tools/Deps.py init` |
| `prismlab: toolchains` | `python -IB Tools/Toolchains.py list` |
| `window: configure` | `python -IB Tools/Toolchains.py run window -- cmake --preset window` |
| `prismlab: ensure compile_commands.json` (runs when the folder opens, if automatic tasks are allowed), `prismlab: generate compile_commands.json` | `python -IB Tools/GenCompileCommands.py --if-missing`, `python -IB Tools/GenCompileCommands.py` |
| `window: build` | `python -IB Tools/RunEditor.py --preset window` (fetches missing submodules, configures if needed, builds) |
| `window: test` (builds first) | `python -IB Tools/Toolchains.py run window -- ctest --preset window` |
| `window: run editor` (builds first) | starts `build\window\bin\Debug\prismlab_editor.exe` |
| `msvc: configure` | `python -IB Tools/Toolchains.py run msvc -- cmake --preset msvc` |
| `msvc: build` (Ctrl+Shift+B) | `python -IB Tools/RunEditor.py` (fetches missing submodules, configures if needed, builds) |
| `msvc: test` (builds first) | `python -IB Tools/Toolchains.py run msvc -- ctest --preset msvc` |
| `msvc: build (release)` | `python -IB Tools/RunEditor.py --release` |
| `msvc: test (release)` (builds first) | `python -IB Tools/Toolchains.py run msvc -- ctest --preset msvc-release --output-on-failure` |
| `clang-cl: build` | `python -IB Tools/RunEditor.py --preset clang-cl` |
| `prismlab: lint` | `python -IB Tools/Lint.py` |
| `prismlab: format active file`, `prismlab: format all (check)`, `prismlab: format all` | `python -IB Tools/Format.py` with `--file <file>`, `--all --check`, `--all` |
| `prismlab: check (window)` | `python -IB Tools/Check.py` |
| `prismlab: check (all compilers)` | `python -IB Tools/Check.py --compilers all` |
| `android: doctor` | `python -IB Tools/Android.py doctor` |
| `android: build (x86_64)` | `python -IB Tools/Android.py build --abi x86_64` |
| `android: build (arm64-v8a)` | `python -IB Tools/Android.py build --abi arm64-v8a` |
| `android: run headless` | `python -IB Tools/Android.py run` |
| `android: render checks` | `python -IB Tools/Android.py render --gpu host` |
| `android: show emulator` | `python -IB Tools/Android.py show` |
| `android: stop emulator` | `python -IB Tools/Android.py stop` |

### Android steps

The tasks use the x86_64 ABI unless the label says otherwise.
The SDK, NDK, JDK and emulator image requirements are in [BUILDING.md](BUILDING.md#7-android).
Run `prismlab: deps init` once first.

1. `android: doctor`: lists what was found; fix anything `MISSING`.
2. `android: build (x86_64)`:
   builds the APK.
   The first build on a machine needs the network; later ones run offline from the Gradle cache.
3. `android: run headless`:
   builds, starts an emulator without a window, installs and launches the editor, saves the log and a screenshot in `build\android-logs`, then stops the emulator.
4. `android: render checks`:
   runs the renderer's capability and golden image checks on a headless emulator using this machine's GPU; the default software GPU gives native Vulkan no device (needs DXC, [BUILDING.md](BUILDING.md#1-prerequisites)); results are in `build\android-render`.
5. `android: show emulator` (opens a window, check by eye):
   starts an emulator with a window, installs and launches the editor and leaves both running.
   It reuses an APK that is already built; after a code change run `python -I Tools/Android.py show --rebuild`.
6. `android: stop emulator`:
   ends it (the first emulator `adb` lists, if several run).
   Do this before `run headless`, `render checks` or another `show`, which refuse to start while an emulator is running.

Other flags (`--avd`, `--args`, `--size`, `--touch`, `--gpu`) have no task; add them on the command line.

### Debugging (`launch.json`, Run and Debug)

Each entry builds first, and the build configures the tree when it has to.
The `gdb` entries need `gdb` on PATH (it comes with MinGW-w64).
The `cppvsdbg` entries use the Visual Studio debugger.

| Entry | Program started | Builds with |
|---|---|---|
| `msvc: editor (Debug)`, `msvc: editor (Release)` | `prismlab_editor.exe` of the `msvc` build | `msvc: build`, `msvc: build (release)` |
| `clang-cl: editor (Debug)` | `prismlab_editor.exe` of the `clang-cl` build | `clang-cl: build` |
| `window: editor (gdb)` | `prismlab_editor.exe` | `window: build` |
| `window: editor --smoke (gdb)` | `prismlab_editor.exe --smoke` | `window: build` |
| `window: tests (gdb)` | `prismlab_tests.exe` | `window: build` |
| `msvc: cli --version (cppvsdbg)` | `prismlab_cli.exe --version` | `msvc: build` |
| `msvc: tests (cppvsdbg)` | `prismlab_tests.exe` | `msvc: build` |

## 3. One command for everything

```
python -I Tools/Check.py
```

Prints a table:
configure, build, test, smoke, manifest for the default `window` tree (MinGW GCC + Ninja + ccache), then `format`, `lint`, `tools`, `spirv` and `windows`.
Expected: all PASS.
If the `test` step fails, `build/check-logs/window-test.log` names the failing test (for example a GPU golden image test on a machine without a suitable GPU).
`--compilers all` runs the same for every compiler and takes much longer; the time depends on the machine (not measured here).
A build can fail to link while a test program from an earlier run is still running (Windows locks the file).
Check with `tasklist`, end that process and run again.

## 4. The editor, each scene

Interactive launch.
This opens a window on your desktop, so check it by eye.
Step 5 runs the same code headless:

```
build\window\bin\Debug\prismlab_editor.exe --scene material
build\window\bin\Debug\prismlab_editor.exe --scene showcase
build\window\bin\Debug\prismlab_editor.exe --scene stress
build\window\bin\Debug\prismlab_editor.exe --scene empty
```

| Scene | What you should see | Picture |
|---|---|---|
| `material` | the "copper" material: 12 nodes, 13 links, two frames (Procedural colour, Surface detail), node thumbnails, preview sphere bottom left, the log and history tabs bottom right | [material.png](Screenshots/material.png) |
| `showcase` | every card state in a frame: selected, errored, bypassed, collapsed, with preview; 15 nodes, 4 links | [showcase.png](Screenshots/showcase.png) |
| `stress` | 200 nodes of all socket types, frames and reroutes; status bar shows the frame time | [stress.png](Screenshots/stress.png) |
| `empty` | an empty canvas, the library on the left | (none committed) |

Things to try on any scene:

| Do | Expect |
|---|---|
| mouse wheel over the canvas | zoom at the cursor (10 percent per notch, 10 to 250 percent); node text, values and previews are drawn down to 35 percent (at UI scale 1), below that a card is a block with its title |
| right-button drag, middle-button drag or Space+left drag (two fingers on a touch screen) | pan; no menu opens |
| right click without moving | context menu |
| drag a number on a card (an unlinked input) left or right | the value changes by 0.005 per pixel (whole numbers by 1), ten times finer with Shift; the node stays; one `Ctrl+Z` takes the whole drag back |
| double-click a number on a card, type, press `Enter` | the typed value; `Escape` keeps the old one |
| add a Mapping node (`empty` or `material` scene) | each unlinked vector input with a value shows one field per component, `x`, `y`, `z`, on its own row; linking the input collapses it to one row |
| drag the `y` field of a vector on a card, then press `Ctrl+Z` once | only `y` changes (0.005 per pixel, ten times finer with Shift); the whole drag is taken back; `Escape` or a right click during the drag restores the start value |
| double-click a vector field, type, press `Enter` | that component takes the typed value; the others stay |
| drag or double-click an `x`, `y` or `z` field of a vector input in the Inspector, undo, redo | the card and the Inspector show the same values; one drag is one undo step |
| click an on/off box or a colour on a card | the box toggles; the colour opens a picker |
| the Reset button beside a changed input in the Inspector, "Reset all inputs", or right click on a value on a card | back to the default of the node type, as one undo step; for a vector, "Reset to default" restores every component |
| right click a changed vector field, on a card or in the Inspector, then "Reset y to default" (or `x`, `z`) | only that component goes back to its default, as one undo step |
| in a document that can be saved (`--scene pbr`), add a Mapping node, change the components of a vector input, save, reopen the file; also export and import MaterialX | all components are as they were |
| left-drag on empty canvas, also inside a frame | box select, replacing the selection; a click there clears it |
| Shift, Ctrl or Alt held at the start of a box | the box adds to the selection, inverts what it covers, or removes it |
| click a link, then `X` or `Delete` | the clicked link is outlined and the node selection is cleared; the key removes that link as one undo step; a drag that starts on a link is a box select |
| `Alt`+click a link; `Alt`+click a socket with links | the link is removed; every link of the socket is removed, as one undo step. `Alt` held while dragging a box still removes from the selection |
| click a node; Shift+click; Ctrl+click | selects only it; adds it; toggles it |
| left-drag a node | a selected node moves the whole selection, as one undo step; an unselected one is selected alone first, or added with Shift or Ctrl; Ctrl held while moving snaps to the grid |
| drag one node without links onto a link | the link is outlined; the release puts the node into it (its first fitting input and output) and moves it, as one undo step; a node that has a link, several nodes, and a node no end of which fits are only moved |
| the same drag with `Alt` held at the release | no link is outlined while `Alt` is down; the node only moves, and links and the selection stay as they were |
| Ctrl+Shift+click a node | it becomes the previewed node; the selection stays |
| `A` or `Ctrl+A`; `Alt+A` | select all; select none |
| select linked nodes, `Ctrl+C`, move the pointer to another place on the graph, `Ctrl+V` | copies with the same settings, input values and links among them, the top left corner at the pointer, selected; links to other nodes are not copied; one `Ctrl+Z` removes the copies |
| `Ctrl+X`, then Edit > Paste | the selected nodes and their links go, as one undo step (frames stay); the menu paste puts them back 48 units down and right of where they were, or in the middle of the view when that place is out of view |
| on the `empty` scene, link three Math nodes in a chain, click the middle one, `Ctrl+Delete`, then undo | the middle node goes and the first one feeds the input that the middle one fed (where the types do not fit, that link only goes); one undo brings the node and both links back |
| `Shift+D` or `Ctrl+D` | a selected copy 48 units down and right, as one undo step; the clipboard stays as it is |
| right click on empty canvas > Paste | the copied nodes at the point that was clicked |
| copy any other text, `Ctrl+V` on the graph | nothing changes and the Log says why; copied nodes paste into another document of the same type, and the Log names each node type it does not have |
| type in a text field, then `Ctrl+C`, `Ctrl+X`, `Ctrl+V` | the field handles the keys; the graph does not change |
| drag from an output or an unlinked input and drop on empty canvas | the add-node search opens and the chosen node is connected; the half-way drag is [demo_link.png](Screenshots/demo_link.png) |
| drag a linked input and drop on empty canvas | its link is removed, as one undo step, and nothing else opens |
| drag a link and drop on a node's body | the live link snaps to the first free input that fits (dragging from an input: the first output that fits) and connects there, as one undo step; with nothing that fits, and on the node a link was picked up from, nothing changes |
| drag a node, a box or a link to an edge of the canvas, or beyond it, and hold still | within 32 pixels of the edge the view pans toward it once the cursor has stayed there for 0.4 seconds, and beyond the edge at once; it is slow at the inner side and at full speed from the edge on; the dragged nodes and the box stay with the cursor; the pan stays after the release or `Escape` |
| `Shift+A`, `Ctrl+P`, `X`, `M`, `Ctrl+J`, `Home`, `.`, `Ctrl+Z` / `Ctrl+Shift+Z` | add node (typing in its popup filters the node types: [search.png](Screenshots/search.png)), command palette ([palette.png](Screenshots/palette.png)), delete, bypass, frame selection, fit all, fit selection, undo / redo |
| type in the Library search box | the list filters |
| click a node | the Inspector (right) shows its inputs, edit a value there and watch the node card |
| Ctrl+click the node width in the Inspector, type 100000, press Enter | the value stays inside its range and becomes 480 |
| View menu | Minimap, Grid, zoom controls; "Reset panel layout" restores the docking layout |

## 5. Headless runs and screenshots

```
build\window\bin\Debug\prismlab_editor.exe --smoke
mkdir build\screenshots
build\window\bin\Debug\prismlab_editor.exe --scene showcase --screenshot build\screenshots\m_showcase.png --after 5
python -I Tools/SceneScreenshots.py --compilers window
```

`--smoke` prints `smoke ok: 3 frames (0 not drawn), driver dummy`, then the crash folder and `workers started N of N` (every job worker took its thread role and registered for crash reports).
The editor does not create the folder of a screenshot; `mkdir` reports an error when the folder is already there, which is fine.
The screenshot command prints `screenshot written: ... (frame 5, 1920x1080)`.
Open the PNG and compare it with [showcase.png](Screenshots/showcase.png).
`Tools/SceneScreenshots.py` renders all six scenes for the listed compilers into `build/screenshots/<compiler>-<scene>.png` and prints a PASS row each.
The interaction demos need no input: the app fakes the pointer for one frame.
Compare each result with its committed picture.

```
build\window\bin\Debug\prismlab_editor.exe --demo link  --screenshot build\screenshots\m_link.png  --after 20  # demo_link.png
build\window\bin\Debug\prismlab_editor.exe --demo box   --screenshot build\screenshots\m_box.png   --after 20  # demo_box.png
build\window\bin\Debug\prismlab_editor.exe --demo hover --screenshot build\screenshots\m_hover.png --after 20  # demo_hover.png
build\window\bin\Debug\prismlab_editor.exe --demo menu  --screenshot build\screenshots\m_menu.png  --after 20  # demo_menu.png
```

The committed pictures are [demo_link.png](Screenshots/demo_link.png), [demo_box.png](Screenshots/demo_box.png), [demo_hover.png](Screenshots/demo_hover.png) and [demo_menu.png](Screenshots/demo_menu.png).

Built-in self test of the canvas interaction: `build\window\bin\Debug\prismlab_editor.exe --selftest` (prints one line per check, then a summary).

To record the self test, create an empty output directory and pass a filename prefix.
Each case shows its result in a strip above the editor, along with the mouse position and button.
The recording holds the pointer on controls so their tooltips can appear.
The command writes sequential six-digit PNGs starting at `000001.png`; use a fresh directory to avoid mixing recordings. `ffmpeg` must be on PATH for encoding.

```powershell
New-Item -ItemType Directory -Force build\selftest-frames
build\window\bin\Debug\prismlab_editor.exe --selftest --selftest-frames build\selftest-frames\frame
python -I Tools/EncodeTour.py build\selftest-frames\frame build\selftest.mp4 --fps 30
```

## 6. Material editor and renderer

In the editor (`--scene pbr`), select the RGB or Value node and change its colour or value in the Inspector.
The chip at the top right shows the compile result (`Compile: OK ... ms`).
The editor compiles the material graph.
The scene `pbr` is the default of `--smoke`.
It shows 8 nodes: OpenPbrSurface, MixColor, Fresnel and so on.
The compile chip reads `Compile: OK`, the time and the instruction count, and the log line is `Compiled material: N instructions`.
Pictures: [pbr_live.png](Screenshots/pbr_live.png) and [pbr_error.png](Screenshots/pbr_error.png).
Command: `build\window\bin\Debug\prismlab_editor.exe --scene pbr --screenshot build\screenshots\m_pbr.png --after 8`.
In the headless screenshots of the older scenes the preview is a CPU placeholder.
In a live material preview, the Viewport title reports shader compilation and failure; a failed update keeps the last good shader visible when one exists, and the shader error appears once in the Log panel.
While no GPU picture is available, the CPU placeholder footer reports whether shader compilation is in progress or has failed.
The renderer tool and its tests exercise the compiled-material GPU path.
Run them to see the results:

```
build\window\bin\Debug\prismlab_render.exe --caps
build\window\bin\Debug\prismlab_render.exe --preview build\screenshots\m_preview.png --shape sphere --size 256 --color 0.8,0.3,0.2 --metallic 0 --roughness 0.4
build\window\bin\Debug\prismlab_render.exe --scene stress --instances 10000 --frames 60 --animate 1 --screenshot build\screenshots\m_render_stress.png
build\window\bin\Debug\prismlab_render.exe --scene stress --bench --instances 100000 --frames 20
```

Expect:

- `--caps` prints the backend and driver (native Vulkan when its probe passes, else SDL GPU).
  A real window-less device is created, so the GPU is used.
- A lit sphere PNG.
- A 10000-instance PNG with about 2500 visible. [render_stress_10000.png](Screenshots/render_stress_10000.png) is the committed one.
- A table with one row of CPU times for 100000 instances.

Material pictures: [render_material_checker_fresnel.png](Screenshots/render_material_checker_fresnel.png), [render_material_orange_metal.png](Screenshots/render_material_orange_metal.png).

### MaterialX import and export

In the editor (`--scene pbr`):

1. File > Export MaterialX... writes `material.mtlx`.
2. File > New: Empty.
3. File > Import MaterialX... and choose that file.

The copper checker material comes back with the same nodes, values and layout.
The log shows `MaterialX ... imported: 8 nodes, 7 links, 0 warnings`.

File > Import MaterialX... with `Source/Material/Tests/Mtlx/unsupported_nodes.mtlx` shows one warning line for each node or input PrismLab cannot map, such as noise, ramp and colour add.
It still opens the rest.
Export is greyed out when the open document is not a material graph.
Command line (no window):

```
build\window\bin\Debug\prismlab_cli.exe --export-mtlx build\sample.mtlx
build\window\bin\Debug\prismlab_cli.exe --import-mtlx build\sample.mtlx --export-mtlx build\again.mtlx --hlsl build\sample.hlsl
build\window\bin\Debug\prismlab_cli.exe --import-mtlx Source\Material\Tests\Mtlx\standard_surface.mtlx
```

Expect `exported`, then `imported ...: 8 nodes, 7 links, 0 warnings` and `compile: ok`.
`again.mtlx` is identical to `sample.mtlx`.
The third command prints two warnings: coloured opacity and the ignored `coat` input.
The golden export is [Source/Material/Tests/Golden/copper.mtlx](../Source/Material/Tests/Golden/copper.mtlx).

### Camera control of the pictures

By hand, with a window and a GPU (check by eye): start `prismlab_editor --scene pbr`.

| Do | Expect |
|---|---|
| left-drag on the material preview in the Viewport panel | sideways turns the shape; up and down tilts the view, which stops short of straight above and below |
| mouse wheel over the preview | zoom, from half to twice the first distance |
| middle-button drag on the preview | the shape follows the pointer, and stops while part of it is still in the picture |
| double-click the preview after turning, zooming and panning | the first view is back |
| left-drag on the Model Viewer picture, also leaving it with the button held | the camera orbits, the window stays where it is; with Orbit ticked the automatic turn waits and goes on after the release |
| mouse wheel over the Model Viewer picture | zoom, without scrolling the panel |
| double-click the Model Viewer picture after orbiting and zooming | the first view is back |
| Environment rotation slider after a drag | turns the view further from where the drag left it |
| left-drag or wheel on another panel | neither picture moves |

## 7. Stress scene numbers

```
build\window\bin\Debug\prismlab_editor.exe --scene stress --report-timing --screenshot build\screenshots\m_stress.png --after 30
```

Expect a line `timing scene=stress ... visible_nodes=200`, followed by the frame timings.

## 8. Android emulator

```
python -I Tools/Android.py doctor
python -I Tools/Android.py run --abi x86_64 --args "--scene showcase" --touch
```

The app splits `--args` at spaces; quote an argument that holds one, for example `--args "--import '/sdcard/Android/data/org.prismlab.editor/files/My Files/a.mtlx'"` (the app asks for no storage permission, so by path it reads its own folders only).

The command does the following:

- Builds the APK.
- Starts a headless emulator with an image that runs the chosen ABI (`--avd NAME` picks one).
- Installs and launches the editor.
- Takes a screenshot.
- Injects a two-finger pinch and drag.
- Reads the log and stops the emulator.

Expect the lines `emulator ... booted`, `apk installed`, `screenshot ...`, `touch (injected two-finger events): pinch out zoom <start> -> <end> (OK)` (the end value depends on the run; the recorded run gave 1.137), `two-finger drag: pan ... (OK)`, `rendered 3 frames: video driver android, renderer <name>` (`vulkan-native`, or the SDL renderer's name when native Vulkan cannot start), `emulator stopped`, exit code 0.
Pictures:

- [android_showcase.png](Screenshots/android_showcase.png) is the view before.
- [android_showcase_touch.png](Screenshots/android_showcase_touch.png) is the view after the pinch and drag.
  It shows 165 percent, and the zoom comes from SDL's own pinch event.

The pictures may differ in small details from the current build.

The log is `build/android-logs/logcat-x86_64.txt`.
arm64: `python -I Tools/Android.py run --abi arm64-v8a --touch` runs the arm64 APK on an emulator image that translates arm64, such as the API 36 x86_64 image with Google APIs.
Details and what is not covered: [PLATFORM_STATUS.md](PLATFORM_STATUS.md).

## 9. Linux (WSL)

```
python -I Tools/Check.py --compilers linux-gcc,linux-clang
wsl -d <your distro> -- bash -c "cd <WSL path of the prismlab folder> && ./build/linux-gcc/bin/Debug/prismlab_editor --scene showcase --screenshot build/screenshots/m_wsl.png --after 5"
```

Expect two PASS rows, because tests and smoke run in Linux.
Then expect `screenshot written: build/screenshots/m_wsl.png (frame 5, 1920x1080)`.
[linux_showcase.png](Screenshots/linux_showcase.png) is this scene rendered on Linux; it may differ in small details from the current build.
The `pbr` scene rendered in WSL is [linux_pbr.png](Screenshots/linux_pbr.png).
`python -I Tools/SceneScreenshots.py --compilers window,linux-gcc` renders all six scenes (pbr, pbr_error, material, stress, showcase, empty) for both.

## 10. Other compilers

- `python -I Tools/Check.py --compilers clang-cl,clang,zig`.
  Zig builds the editor too.
  It has no resource compiler, so it has no manifest.
- `python -I Tools/Check.py --compilers android-arm64,android-x86_64`.
  This builds the native library only.

## Outliner (the editor scene)

Headless, no window: `python -I Tools/Check.py --compilers msvc` runs two things.

- `prismlab_scene_tests`:
  hierarchy invariants, propagation against a serial reference, JSON round trip, undo, glTF fill and the world matrices for the model viewer.
- `prismlab_editor --selftest`.
  Its `outliner:` cases (12) click, ctrl-click, rename (F2), drag-reparent, toggle visibility and undo rows of the Outliner.
  They also round-trip the scene through reflected JSON.

Expect PASS in the `test` column.
The names of the cases show when you run the self test itself: `build/msvc/bin/Debug/prismlab_editor.exe --selftest` prints `[PASS] outliner: ...` lines and `selftest: N passed, 0 failed`.

By hand, with a window (check by eye): start `prismlab_editor`.
The Outliner dock is on the left, under the Library.
It shows the built-in model as `material grid` with one child per sphere.

1. Click a row:
   it highlights, the section under the tree shows the node (name, position, rotation, scale, visible).
2. Drag a position value in that section.
   Each drag is one Undo step, and the Model Viewer picture moves the sphere.
3. Double-click a row, or select it and press F2.
   Type a name and press Enter.
   Undo restores the old name.
4. Drag a row onto another row.
   It becomes a child.
   Drag it onto the empty area below the tree.
   It becomes a root.
   Dropping a row onto its own subtree shows `reparent: the new parent is inside the node's own subtree` and changes nothing.
5. Untick the checkbox at the right of a row: the node and its children disappear from the Model Viewer.
6. Save, then change something, then Load.
   The toolbar asks first: Cancel keeps the change, Discard and load restores the saved state from the scene file `scene.json`, which is in the folder that holds the settings.
   The path is in the box in the panel, and the line above the tree shows the full path after a save (Save asks before it replaces a file that this scene was neither saved to nor loaded from).
   Undo reverses Add and Delete too; Load clears the Undo history.
7. Pick a `.gltf`/`.glb` in the Model Viewer panel: the Outliner shows the file's node hierarchy.
8. Change something in the Outliner without saving, then pick another model:
   the scene and the picture stay, and the Outliner shows "Discard edits and show the model".
   Press Save or that button: the chosen model appears.
   Picking the previous model again instead removes the button and keeps the change.

## Undo tree and History panel

1. Start the editor with `--scene pbr` (the `material` scene cannot be saved, see step 6) and open View > History (undo tree).
   It sits as a tab beside the Log.
2. Move a node, change a value on a card, then press Ctrl+Z once.
   The History panel still lists the undone step, as an empty dot.
3. Change another value.
   A second column appears: the new branch starts from the same state as the undone step.
4. Click the undone step's row.
   The canvas shows that state, and the dot of the clicked row is filled.
   Ctrl+Shift+Z from its parent now follows this branch.
5. Ctrl+Alt+Z and Ctrl+Alt+Shift+Z walk the states in the order they were made, across branches (Vim's `g-` and `g+`).
6. Save the document (File > Save document, or Ctrl+S).
   The status bar loses its `*`, and the saved row reads `(saved)`.
   Any edit or undo brings the `*` back.
7. In the debugger (Visual Studio or VS Code with `cppvsdbg`), watch `workspace.m_Document` and expand `m_Tables.m_Graph.m_History`.
   `[steps]` and `[changes]` list the rows with labels and typed values ([Source/Undo/undo.natvis](../Source/Undo/undo.natvis)).
   For GDB, see [the Undo module page](Modules/Undo.md).

## File shortcuts

By hand, with a window (check by eye).

1. Start `prismlab_editor --scene pbr`, move a node and press Ctrl+S.
   A save dialog asks for a file; after it the status bar loses its `*`.
2. Move a node and press Ctrl+S again.
   The same file is written without a dialog, and the Log says `Saved` with its path.
3. Press Ctrl+N.
   A new material document opens: a surface linked to the output.
4. Move a node and press Ctrl+O, then Ctrl+N.
   Each time the popup "Unsaved changes" comes first; Cancel keeps the document.
5. Click into the Library search box and press Ctrl+S, Ctrl+O and Ctrl+N.
   Nothing happens while the field has the keyboard.
6. File > Save document as... asks for a new file, and later saves write that one.
7. Start with `--scene showcase` and press Ctrl+S.
   The Log says that only a material graph can be saved.

## Recent files

By hand, with a window (check by eye).

1. Start `prismlab_editor --scene pbr`, save the document as `first.prismdoc`, then use File > Save document as...
   with `second.prismdoc`.
2. File > Open recent lists `second.prismdoc` above `first.prismdoc`, each once.
3. Move a node and choose `first.prismdoc` there.
   The popup "Unsaved changes" comes first; Discard opens the file, which moves to the top of the list.
4. Quit and start again: the list is still there.
5. Delete `second.prismdoc` outside the editor and choose it in the list.
   The Log says that it is gone, the list drops it, and the open document stays.
6. Save a document as `##third.prismdoc`:
   the list shows the whole name, and choosing it opens the file.

## A file that another program changed

By hand, with a window (check by eye).

1. Open the same document in two editors, move a node in each and save in the first.
2. Press `Ctrl+S` in the second: the popup "File changed" names the file.
   Cancel (or Escape) writes nothing, and the status bar keeps its `*`.
3. Press `Ctrl+S` again and choose Overwrite: the file holds the second editor's change, and the `.bak` beside it the first one's.
4. Save in the first editor: it asks too.
   Save as... opens the save dialog and leaves the file alone.

## Autosave

By hand, with a window (check by eye).

1. Start `prismlab_editor --scene pbr`.
   The Log says where autosave files go.
2. Choose File > Autosave > Every minute, move a node and wait a minute.
   The Log says `Autosaved to` with a file ending in `_autosave.prismdoc`, and the status bar keeps its `*`.
3. Wait another minute without an edit: no new line appears.
4. Open the autosave file with File > Open document... in a second editor: it shows the moved node.
5. Save in the first editor:
   the autosave file is gone, and the file you saved holds the change.
6. Choose Off, move a node and wait: nothing is written.
   Quit and start again: Off is still chosen.
7. An autosave file stays after a crash or after discarded changes, and a later run does not overwrite it unless
   it recovers it.
   The next start does not ask about changes that were discarded, or undone back to the saved state.
8. Choose Every minute, save the document, move a node, wait for `Autosaved to` and end the editor process from
   the system's task manager.
   Start the editor again: the popup "Recover last session" names the document.
9. Press Recover:
   the moved node is back, the status bar shows `*`, and the file changes only when you save.
   The autosave file has a new name, with `-0` before `_autosave`.
10. Repeat step 8 and press Discard:
    the next start asks nothing about it, and the autosave file is still there.
    Quit through the editor: the next start asks nothing; delete the autosave files when done.
11. Choose a model in the Model Viewer, hide one of its nodes in the Outliner, wait for `Autosaved the Outliner scene to`
    and end the editor process from the system's task manager.
    The next start asks about the Outliner scene of that model; Recover shows the model with the node still hidden.

## Unsaved changes

By hand, with a window (check by eye).

1. Start `prismlab_editor --scene pbr`, move a node, then close the window.
   The popup "Unsaved changes" offers Save, Discard and Cancel.
2. Press Cancel (or Escape).
   The editor stays open with the move, and the status bar still shows `*`.
3. Choose File > Quit, File > New:
   Empty, File > Open document... and File > Import MaterialX... in turn, and press Cancel each time.
   The same popup comes before each of them, and before the file dialog.
4. Choose File > New: Empty, press Save and close the file dialog without a file.
   The popup stays.
   Press Save again and choose a file:
   the document is saved, then the empty scene opens.
5. Start with `--scene showcase` (a scene that cannot be saved), move a node and close the window:
   Save is greyed out.
6. Minimize the editor with unsaved changes and close it from the taskbar:
   the window comes back with the popup.
7. Scripted runs never ask:
   `--smoke`, `--screenshot`, `--selftest` and `--demo` exit without asking.
8. Change only the Outliner scene (press Add) and close the window:
   the popup names the Outliner scene and the file Save writes it to, and Save writes it and closes the editor.
   File > New: Empty does not ask about the scene, because it keeps it.
9. Change the scene and the material document, close the window and press Save:
   the scene is written, the save dialog asks for the document file, and the editor closes after both are saved.
10. Where the file dialog does not block the window: move a node, choose File > New: Empty and press Save.
    Leave the dialog open, press Discard in the popup, then confirm the dialog with an existing file.
    The file stays as it was, and the Log says that nothing was written.
11. Start where that folder already holds a `scene.json`, press Add in the Outliner and then Save.
    The Outliner offers "Replace file" and Cancel, and the file stays as it was until "Replace file" is pressed.
    A second Save writes at once.

## Guided tour

1. Edit something, then choose Help > Tours > Node editor basics.
   The editor asks whether to save first, because the tour opens a fresh document.
   Choose Discard and start.
2. Press Start, then Next through the steps.
   Each step adds, connects or changes something; a pulsing outline marks the panel or node the text talks about.
3. Press Back a few times, then Next again.
   The same states come back, and the History panel does not grow.
4. Between two steps, move a node yourself.
   The tour window says you changed the graph and offers Return to the tour.
   Your move stays in the History as a branch.
5. Headless check of one step:
   ```
   build/window/bin/Debug/prismlab_editor.exe --tour Source/Editor/Tours/node_editor_basics.tour.json --tour-steps 11 --open history --screenshot tour.png --size 1600x900
   ```
   Writing tours: [WRITING_TOURS.md](WRITING_TOURS.md).

## Formatter and VS Code extension

Check the formatter and its VS Code extension (codeformat opt-in) by hand, for example before a release.
Run the steps in order from `Tools/CodeFormat`.
Steps 1 to 4 are the automated suites; steps 5 to 12 are the opt-in behaviour, formatting on save and the editor features.
Each step names the result to expect.

1. Run `.\CodeFormat.bat build`.
   Expect: exit code 0; `codeformat.exe` and `codeformat-cpp.vsix` are built.
2. Run `Formatter\build\msvc\Release\codeformat_tests.exe`.
   The golden folder is compiled into the program.
   Expect: `0 failures`.
3. Run `python -I Formatter\Tests\TestCLI.py Formatter\build\msvc\Release\codeformat.exe`.
   Expect: no line starts with `FAIL`.
4. Run `npm --prefix vscode run test:unit`.
   Expect: `fail 0`.
5. Copy a folder with a `.cpp` to a scratch place, then run `.\CodeFormat.bat init <scratch>` and `.\CodeFormat.bat format <scratch>\a.cpp`.
   Expect: the file changes (`(` on its own line, trailing commas).
6. Repeat step 5's `format`, then run `.\CodeFormat.bat check <scratch>\a.cpp`.
   Expect: exit code 0 and nothing listed (a second run changes nothing).
7. Delete `<scratch>\.codeformat`, then `check` a file with unaligned code.
   Expect: it is listed as a plain clang-format difference, and no codeformat passes are applied.
8. Run `.\CodeFormat.bat install`, reload VS Code, open the scratch folder, break the indentation and press Ctrl+S.
   Expect: the file is formatted; with the marker deleted nothing is formatted, unless `codeformat.formatOutsideProjects` is on.
9. In VS Code with better-cpp-syntax, open `vscode/test/fixtures/layout_colours.cpp`.
   Expect: lines 12 to 20 and 22 to 28 have the colours of lines 8 and 9 (function yellow, types teal); see the [picture](CodeFormat/Examples/layout_colours_before_after.png).
10. Open the settings and search `codeformat.parts`.
    Expect: four switches (Format, Initializers, Syntax, Lint).
    In the scratch folder, turn Lint off and reload: the `codeformat` marks in Problems go away.
    Turn Lint on again and reload; step 12 needs it (the workspace settings of this repository keep it off).
11. Open `vscode/test/fixtures/guide_links.cpp` and Ctrl+click the path in its comment.
    Expect: the guide opens.
12. In an opted-in file of the scratch folder, break the indentation of a line.
    Expect: after about a second an information mark (source `codeformat`) appears on it; Format Document removes it.

## What is not testable yet

- HarmonyOS, and OpenHarmony on a device (OpenHarmony x86_64 runs in an emulator, arm64 only compiles).
- A real touch screen; iOS and macOS (no preset).
- What has been run on each platform is in [PLATFORM_STATUS.md](PLATFORM_STATUS.md).
