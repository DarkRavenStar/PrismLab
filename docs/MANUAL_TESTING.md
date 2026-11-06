# Manual testing

Numbered steps to see everything that exists, in about 30 minutes.
Commands are for a PowerShell terminal opened in the repository root unless it says otherwise.
Every command below was run on 2026-11-01; the only things not run are marked **not run** (they open a window or need a look at the screen).
Pictures that show what to expect are committed in [docs/screenshots](screenshots).

## 1. Open the workspace

1. VS Code: File > Open Folder, the repository root. **Not run yet.**
2. Check the dependencies and compilers are found:
   ```
   python -I tools/deps.py status
   python -I tools/toolchains.py list
   ```
   You should see `engine`, `sdl`, `imgui`, `tools` all `ok`, and every preset (`window msvc clang-cl clang zig android-arm64 android-x86_64 linux-gcc linux-clang`) `found`.
3. IntelliSense (clangd) reads `build/window/compile_commands.json` of each repo (`engine`, `tools/metagen`, `tools/codeformat`, `prismlab`).
   Run the `window: configure` task (prismlab) and `cmake --preset window` in `engine`, `tools/metagen` and `tools/codeformat` once, then run the command **clangd: Restart language server** (Ctrl+Shift+P).
   Why the restart: a clangd that started before the compile database existed keeps the flags it guessed (every header shows "Unknown type name 'u8'" or "undeclared identifier 'core'"); this was reproduced with a language-server test client, and neither closing and reopening the file nor touching `.clangd` repaired it, only a new clangd process does.
   Switch Source/Header (Alt+O) works from headers after clangd's background index has finished the first time.

## 2. VS Code tasks (Terminal > Run Task)

The tasks only call the commands below, so the commands are the test. **Clicking the tasks in VS Code: not run.**

| Task | Same as |
|---|---|
| `window: configure` | `python -I tools/toolchains.py run window -- cmake --preset window` |
| `window: build` (Ctrl+Shift+B) | `python -I tools/toolchains.py run window -- cmake --build --preset window` |
| `window: test` | `python -I tools/toolchains.py run window -- ctest --preset window` |
| `window: run editor` | starts `build\window\bin\Debug\prismlab_editor.exe` |
| `prismlab: check (window)` / `(all compilers)` | `python -I tools/check.py` / `python -I tools/check.py --compilers all` |

Debugging: Run and Debug > `window: editor (gdb)` (needs `gdb` on PATH, it comes with MinGW-w64) or `msvc: editor (cppvsdbg)`. **Not run** (`gdb --batch -ex run` on the smoke run exited normally).

## 3. One command for everything

```
python -I tools/check.py
```

Prints a table: configure, build, test, smoke, manifest for the default `window` tree (MinGW GCC + Ninja + ccache), then `format`.
Expected: all PASS. If the `test` step fails, `build/check-logs/window-test.log` names the failing test (for example a GPU golden image test on a machine without a suitable GPU).
`--compilers all` (about 4 minutes) runs the same for every compiler. `msvc` can fail to link while a stuck `prismlab_render_material_test.exe` from an earlier run is still alive (see `tasklist`); end that process and run again.

## 4. The editor, each scene

Interactive launch (opens a window on your desktop; **not run**, the same code ran headless in step 5):

```
build\window\bin\Debug\prismlab_editor.exe --scene material
build\window\bin\Debug\prismlab_editor.exe --scene showcase
build\window\bin\Debug\prismlab_editor.exe --scene stress
build\window\bin\Debug\prismlab_editor.exe --scene empty
```

| Scene | What you should see | Picture |
|---|---|---|
| `material` | the "copper" material: 12 nodes, 13 links, two frames (Procedural colour, Surface detail), node thumbnails, preview sphere bottom left, log bottom right | [material.png](screenshots/material.png) |
| `showcase` | every card state in a frame: selected, errored, bypassed, collapsed, with preview; 15 nodes, 4 links | [showcase.png](screenshots/showcase.png) |
| `stress` | 200 nodes of all socket types, frames and reroutes; status bar shows the frame time | [stress.png](screenshots/stress.png) |
| `empty` | an empty canvas, the library on the left | (none committed) |

Things to try on any scene:

| Do | Expect |
|---|---|
| mouse wheel over the canvas | zoom at the cursor (10 percent per notch, 10 to 250 percent) |
| middle-button drag (or two fingers on a touch screen) | pan |
| left-drag on empty canvas | box select; left-drag a node moves it |
| drag from a socket and drop on empty canvas | the Inspector text says this creates a connected node; the half-way drag is [demo_link.png](screenshots/demo_link.png) |
| `Shift+A`, `Ctrl+P`, `X`, `M`, `Ctrl+J`, `Home`, `.`, `Ctrl+Z` / `Ctrl+Shift+Z` | add node, command palette ([palette.png](screenshots/palette.png)), delete, bypass, frame selection, fit all, fit selection, undo / redo |
| type in the Library search box | the list filters ([search.png](screenshots/search.png)) |
| click a node | the Inspector (right) shows its inputs, edit a value there and watch the node card |
| View menu | Minimap, Grid, zoom controls; "Reset panel layout" restores the docking layout |

## 5. Headless runs (what was run) and screenshots

```
build\window\bin\Debug\prismlab_editor.exe --smoke
build\window\bin\Debug\prismlab_editor.exe --scene showcase --screenshot build\screenshots\m_showcase.png --after 5
python -I tools/scene_screenshots.py --compilers window,linux-gcc
```

`--smoke` prints `smoke ok: 3 frames, driver dummy`.
The screenshot command prints `screenshot written: ... (1920x1080)`; open the PNG and compare with [showcase.png](screenshots/showcase.png).
`tools/scene_screenshots.py` renders all four scenes for the listed compilers into `build/screenshots/<compiler>-<scene>.png` and prints a PASS row each.
Interaction demos (no input injection; the app fakes the pointer for one frame), each compared with its committed picture:

```
build\window\bin\Debug\prismlab_editor.exe --demo link  --screenshot build\screenshots\m_link.png  --after 6   # demo_link.png
build\window\bin\Debug\prismlab_editor.exe --demo box   --screenshot build\screenshots\m_box.png   --after 6   # demo_box.png
build\window\bin\Debug\prismlab_editor.exe --demo hover --screenshot build\screenshots\m_hover.png --after 6   # demo_hover.png
build\window\bin\Debug\prismlab_editor.exe --demo menu  --screenshot build\screenshots\m_menu.png  --after 6   # demo_menu.png
```

Built-in self test of the canvas interaction: `build\window\bin\Debug\prismlab_editor.exe --selftest` (prints one line per check, then a summary).

## 6. Material editor and renderer

In the editor (`--scene material`): select the Principled BSDF node and change Base Color / Roughness in the Inspector; the chip at the top right shows the compile result (`Compile: OK ... ms`).
The editor compiles the material graph: a scene `pbr` (the default of `--smoke`) shows 8 nodes (OpenPbrSurface, MixColor, Fresnel, ...) and the compile chip reads `Compile: OK 0.22 ms, 16 instr` with the log line `Compiled material: 16 instructions`; screenshots are in `docs/screenshots/pbr*.png`.
Command: `build\window\bin\Debug\prismlab_editor.exe --scene pbr --screenshot build\screenshots\m_pbr.png --after 8`.
In the committed screenshots of the older scenes the preview is still the stub (the log says "Compiler and renderer are not connected yet"); the compiled-material GPU path is exercised by the renderer tool and tests, whose results you can see here:

```
build\window\bin\Debug\prismlab_render.exe --caps
build\window\bin\Debug\prismlab_render.exe --preview build\screenshots\m_preview.png --shape sphere --size 256 --color 0.8,0.3,0.2 --metallic 0 --roughness 0.4
build\window\bin\Debug\prismlab_render.exe --scene stress --instances 10000 --frames 60 --animate 1 --screenshot build\screenshots\m_render_stress.png
build\window\bin\Debug\prismlab_render.exe --scene stress --bench --instances 100000 --frames 20
```

Expect: `driver direct3d12` (the GPU is used, so a real window-less D3D12 device is created), a lit sphere PNG, a 10000-instance PNG with about 2500 visible ([render_stress_10000.png](screenshots/render_stress_10000.png) is the committed one), and a table of CPU times for 1000, 10000 and 100000 instances.
Material pictures: [render_material_checker_fresnel.png](screenshots/render_material_checker_fresnel.png), [render_material_orange_metal.png](screenshots/render_material_orange_metal.png).

### MaterialX import and export

In the editor (`--scene pbr`): File > Export MaterialX... writes `material.mtlx`; File > New: Empty, then File > Import MaterialX... and choose that file: the copper checker material comes back with the same nodes, values and layout, and the log shows `MaterialX ... imported: 8 nodes, 7 links, 0 warnings`.
File > Import MaterialX... with `source/material/tests/mtlx/unsupported_nodes.mtlx` shows one warning line per node or input PrismLab cannot map (noise, ramp, colour add, ...) and still opens the rest.
Export is greyed out when the open document is not a material graph.
Command line (no window):

```
build\window\bin\Debug\prismlab_cli.exe --export-mtlx build\sample.mtlx
build\window\bin\Debug\prismlab_cli.exe --import-mtlx build\sample.mtlx --export-mtlx build\again.mtlx --hlsl build\sample.hlsl
build\window\bin\Debug\prismlab_cli.exe --import-mtlx source\material\tests\mtlx\standard_surface.mtlx
```

Expect `exported`, then `imported ...: 8 nodes, 7 links, 0 warnings` and `compile: ok`; `again.mtlx` is identical to `sample.mtlx`; the third command prints two warnings (coloured opacity, the ignored `coat` input).
The golden export is [source/material/tests/golden/copper.mtlx](../source/material/tests/golden/copper.mtlx).

## 7. Stress scene numbers

```
build\window\bin\Debug\prismlab_editor.exe --scene stress --report-timing --screenshot build\screenshots\m_stress.png --after 30
```

Expect `timing scene=stress ... visible_nodes=200` and canvas CPU time well under 1 ms (median 0.58 ms here, software renderer, no window).

## 8. Android emulator (about 4 minutes, uses the machine lock)

```
python -I tools/android.py doctor
python -I tools/android.py run --abi x86_64 --args "--scene showcase" --touch
```

It builds the APK, starts the headless emulator `PrismLab_API_36_ATD_x86_64`, installs and launches the editor, takes a screenshot, injects a two-finger pinch and drag, reads the log and stops the emulator.
Expect the lines `emulator ... booted`, `apk installed`, `screenshot ...`, `touch (injected two-finger events): pinch out zoom 0.620 -> 1.550 (OK)`, `two-finger drag: pan ... (OK)`, `rendered 3 frames: video driver android, renderer opengles2`, `emulator stopped`, exit code 0.
Pictures: [android_showcase.png](screenshots/android_showcase.png) (before) and [android_showcase_touch.png](screenshots/android_showcase_touch.png) (after the pinch and drag: 165 percent, zoom comes from SDL's own pinch event); the log is `build/android-logs/logcat-x86_64.txt`.
arm64: `python -I tools/android.py build --abi arm64-v8a` builds the APK (not run, no arm64 emulator image).
Details and what is not covered: [PLATFORM_STATUS.md](PLATFORM_STATUS.md).

## 9. Linux (WSL)

```
python -I tools/check.py --compilers linux-gcc,linux-clang
wsl -d <your distro> -- bash -c "cd <WSL path of the prismlab folder> && ./build/linux-gcc/bin/Debug/prismlab_editor --scene showcase --screenshot build/screenshots/m_wsl.png --after 5"
```

Expect two PASS rows (tests and smoke run in Linux), then `screenshot written: build/screenshots/m_wsl.png (frame 5, 1920x1080)`; the picture matches [linux_showcase.png](screenshots/linux_showcase.png) (same as the Windows one, rendered by the Linux build); the `pbr` scene rendered in WSL is [linux_pbr.png](screenshots/linux_pbr.png). `python -I tools/scene_screenshots.py --compilers window,linux-gcc` renders all six scenes (pbr, pbr_error, material, stress, showcase, empty) for both.
A first build in WSL takes about 2 to 3 minutes.

## 10. Other compilers

`python -I tools/check.py --compilers clang-cl,clang,zig` (zig builds the editor too; it has no resource compiler, so no manifest), and `python -I tools/check.py --compilers android-arm64,android-x86_64` (native library only).

## Outliner (the editor scene)

Headless, no window: `python -I tools/check.py --compilers msvc` runs `prismlab_scene_tests` (hierarchy invariants, propagation against a serial reference, JSON round trip, undo, glTF fill, renderer extraction) and `prismlab_editor --selftest`, whose last eight cases click, ctrl-click, rename (F2), drag-reparent and undo rows of the Outliner and round-trip the scene through reflected JSON.
Expect `[PASS] outliner: ...` lines and `selftest: N passed, 0 failed`.

By hand, with a window: start `prismlab_editor`; the Outliner dock (left, under the Library) shows the built-in model as `Model` with one child per sphere.

1. Click a row: it highlights, the section under the tree shows the node (name, position, rotation, scale, visible).
2. Drag a position value in that section: one Undo step per drag; the Model Viewer picture moves the sphere.
3. Double-click a row (or select it and press F2), type a name, press Enter; Undo restores the old name.
4. Drag a row onto another row: it becomes a child; drag it onto the empty area below the tree: it becomes a root. Dropping a row onto its own subtree shows `reparent: the new parent is inside the node's own subtree` and changes nothing.
5. Untick the checkbox at the right of a row: the node and its children disappear from the Model Viewer.
6. Save, then change something, then Load: the scene file `scene.json` (path box in the panel) restores the saved state; Delete and Add clear the Undo history.
7. Pick a `.gltf`/`.glb` in the Model Viewer panel: the Outliner shows the file's node hierarchy.

## What is not testable yet

- OpenHarmony (last).
- Real touch screen, real Android device (on a device), iOS.
- The editor preview showing the compiled material in the app (the renderer and the material compiler work in their own tools and tests; wiring into the editor is the next editor task).
