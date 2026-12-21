# Platform status

This page is for anyone who wants to know what has actually been built and run on each platform and compiler.
Every entry names the highest level reached, the command that reaches it and where the output lands.
An entry lists only what has been run.
There is no macOS or iOS preset, and neither platform has been built or run.

The levels, lowest first, are numbered level 0 to level 5, and every entry below names the level it reached:

- Level 0: compiles.
- Level 1: unit tests pass.
- Level 2: headless app run, with the dummy video driver.
- Level 3: GPU run with image readback compared to a golden image.
- Level 4: runs in an emulator, with a log or screenshot.
- Level 5: interactive check on a device.

## At a glance

- Windows, MinGW GCC (`window`): level 2, headless run.
- Windows, MSVC: level 2, headless run.
- Windows, clang-cl and clang++: level 2, headless run, without rendered scenes.
- Windows, zig c++: level 2, headless run.
- Linux (WSL Ubuntu), GCC 13 and clang: level 2, headless run.
- Android x86_64 emulator: level 4, emulator.
- Android arm64-v8a, translated by an x86_64 emulator image: level 4, emulator, with golden comparison (level 3).
- Android arm64-v8a, Pixel 6 Pro: a physical device, started from `adb` on 2026-12-19 (an older build, no interaction), the editor on native Vulkan; above level 4, level 5 not reached.
- Android x86_64 emulator, render-only APK: level 4, emulator, golden comparison (level 3).
- OpenHarmony arm64: level 0, compiles.
- OpenHarmony x86_64:
  level 4, runs on an emulator, offscreen; the editor app starts and draws (last run 2026-12-04).

## Release 1.0.0 gate

Version 1.0.0 is gated on Clang on each of three platforms, all on the release commit:

- Windows: `python -I Tools/Check.py --compilers clang` (configure, build, tests, smoke, manifest, format, lint).
- Linux (WSL Ubuntu): `python -I Tools/Check.py --compilers linux-clang`; the GPU tests are skipped there.
- Android (NDK clang): `python -I Tools/Check.py --compilers android-arm64,android-x86_64` (build and smoke), `python -I Tools/Android.py run` and `render` on the x86_64 emulator, and a start of the editor on a Pixel 6 Pro.
  The unit tests do not run on Android.

One section of the gate cannot run on the Windows test machine (GeForce RTX 4070):
the three native Vulkan device-limits tests report Skipped, because their read-back of non-coherent memory needs a host-visible non-coherent memory type, which this GPU does not offer.
Their other checks pass.
That read-back path has not been run on any device.

MSVC, MinGW GCC, Linux GCC, clang-cl, zig and OpenHarmony are not part of this gate.
Their results below come from earlier commits and are not a statement about 1.0.0; they are validated again after the release.

## Desktop

### Windows, MinGW GCC (`window`, default tree)

- Level: 2, headless run.
- Commands: `python -I Tools/Check.py` and `python -I Tools/SceneScreenshots.py --compilers window`.
- Result: unit tests and `--smoke` PASS.
  Four of the scenes (`material`, `stress`, `showcase`, `empty`) rendered headless in an earlier run (2026-11, not repeated at this commit) to `build/screenshots/window-<scene>.png`.
- The script now renders six scenes; no run of `pbr` or `pbr_error` is recorded here.
- GPU golden-image checks (level 3) run on Windows with an NVIDIA GeForce RTX 4070 (native Vulkan and Direct3D 12, see [Benchmarks/Render.md](Benchmarks/Render.md)); the Windows entries on this page name the headless level only.

### Windows, MSVC

- Level: 2, headless run.
- Commands: `python -I Tools/Check.py --compilers msvc` and `python -I Tools/SceneScreenshots.py --compilers msvc`.
- Result: tests, smoke and the `asInvoker` manifest check PASS; pictures in `build/screenshots/msvc-<scene>.png`.

### Windows, clang-cl and clang++

- Level: 2, headless run.
- Command: `python -I Tools/Check.py --compilers clang-cl,clang`.
- Result:
  tests, smoke and manifest PASS (last full run of every compiler except zig, 2026-12-21, `Check.py --compilers all --require gpu,dxc`; not repeated on later commits).
- The scenes were not rendered.

### Windows, zig c++

- Level: 2, headless run.
- Command: `python -I Tools/Check.py --compilers zig`.
- Result:
  libraries, tests and the SDL/ImGui editor build; `--smoke` and a showcase screenshot ran (2026-11-01, `build/zig-app`).
  `Check.py --compilers zig` passed configure, build, test and smoke on 2026-12-19 (218 of 218 tests); it is not part of `--compilers all` and has not been run on later commits.

### Linux (WSL Ubuntu), GCC 13

- Level: 2, headless run.
- Commands: `python -I Tools/Check.py --compilers linux-gcc` and `python -I Tools/SceneScreenshots.py --compilers linux-gcc`.
- Result: tests and `--smoke` PASS (WSL Ubuntu, GCC 13.3; the GPU tests are skipped there).
  The scene pictures (`--scene material|stress|showcase|empty --screenshot`, `build/screenshots/linux-gcc-<scene>.png`) were rendered headless in an earlier run and only checked to be non-uniform PNGs; they were not re-rendered for this release.

### Linux (WSL Ubuntu), clang

- Level: 2, headless run.
- Commands: `python -I Tools/Check.py --compilers linux-clang` and `python -I Tools/SceneScreenshots.py --compilers linux-clang`.
- Result: the same as GCC; pictures in `build/screenshots/linux-clang-<scene>.png`.

## Android

Android details (renderer choice, touch mapping, system bars, `content://` files) are in [Modules/Android.md](Modules/Android.md).

### x86_64, API 36 emulator (`PrismLab_API_36_ATD_x86_64`), baseline minSdk 29

- Level: 4, emulator.
- Command: `python -I Tools/Android.py run --abi x86_64 --args "--scene showcase" --touch`.
- Result, headless emulator:
  - the APK installed and launched, the process stayed alive and `libSDL3.so` loaded;
  - the log line was `engine: rendered 3 frames: video driver android, renderer opengles2` (run of 2026-12-02); an Android window now asks for SDL's `gpu` renderer first, which logs `renderer gpu` (see the next entry), and this ATD image was not re-run after that change.
- Output:
  - screen capture of the real display: `build/android-logs/screen-x86_64-showcase.png` (1280x720, `adb exec-out screencap`);
  - touch: `build/android-logs/screen-x86_64-showcase-touch.png`;
  - logcat: `build/android-logs/logcat-x86_64.txt`.

### arm64-v8a, translated by the API 36 x86_64 emulator image with Google APIs (`PrismLab_API_36_APIS_x86_64`)

- Level: 4, emulator.
  The editor runs, and with `-gpu host` the renderer's images are compared with the goldens (level 3).
- Commands:
  - `python -I Tools/Android.py run --abi arm64-v8a --touch`;
  - `python -I Tools/Android.py render --abi arm64-v8a --gpu host`, and the same with `--backend sdlgpu-vulkan`.
- Editor result, headless emulator:
  - the debug APK installed and launched, the process stayed alive, and the log line is `engine: rendered 3 frames: video driver android, renderer gpu` (SDL GPU on the emulator's SwiftShader Vulkan 1.2 device; an older build logged `renderer opengles2`);
  - injected two-finger gestures:
    pinch zoom 0.620 -> 1.137 (canvas scale factor) and drag pan;
  - logs and screen captures are in `build/android-logs/logcat-arm64-v8a.txt` and beside it;
  - one of two editor runs failed because the emulator stopped answering `adb` after the gestures; the repeat passed.
- Golden result with `-gpu host` (host card NVIDIA GeForce RTX 4070, API 1.3), run of 2026-12-19, not repeated on the current build:
  - native Vulkan and SDL GPU on Vulkan each pass the three goldens;
  - mean error 0.000, 0.002 and 0.001 (0 is identical, limit 1.0);
  - off pixels 0.000 % on both backends (limit 0.5 %).
- With `-gpu swiftshader_indirect` the software device reports Vulkan 1.2, so native Vulkan skips.
- The ARM code runs through the image's translation, not on an ARM processor; the physical Pixel 6 Pro is the next entry.
- System bars:
  in that 2026-12-02 capture the editor drew under the system bars.
  `ReserveSystemBars` in `Source/Editor/EditorHost.cpp` was added afterwards (`SDL_GetWindowSafeArea`).
  A Pixel 6 Pro capture of 2026-12-19 (below) shows the editor clear of the system bars.

### arm64-v8a, Pixel 6 Pro (Mali GPU, Android 16)

- Level: above level 4 and below level 5: the editor ran on native Vulkan on a physical device, started from `adb` with no touch input; the interactive check (level 5) is not done, and the current build has not been run on the phone.
- Commands:
  - `python -I Tools/Android.py build --abi arm64-v8a`;
  - `adb install -r` of the debug APK;
  - `adb shell am start -n org.prismlab.editor/.EditorActivity --es args "'--scene stress --perf-hud --no-frame-limit'"`;
  - `adb exec-out screencap -p`.
- Result (2026-12-19, debug APK):
  - the log says `renderer vulkan-native`;
  - the swapchain is pre-rotated (1080x2340 image, UI drawn 2340x1080 upright);
  - going home and back to the app releases and makes the presentation surface again, and the UI draws;
  - the menu bar and docks stay clear of the system bars.
- Performance HUD with the frame limit off, about 25 s after start, phone charging at 39 °C:
  - `stress` scene (200 nodes):
    259 FPS, 3.70 ms per frame (p95 5.57 ms), CPU 3.12 ms of which canvas 1.94 ms, 42 draws;
  - `pbr` scene:
    385 FPS, 2.27 ms (p95 3.89 ms), CPU 1.97 ms, canvas 0.96 ms, 39 draws.
- GPU time is not shown: the HUD reports no GPU timestamps on this host.
- One manual capture per scene (2026-12-19, debug APK, no log kept), not repeated; an older build, not re-measured.
- This phone is the only measured mobile floor: Mali-G78, Android 16, Vulkan 1.3.
  ASTC 4x4 is the only compressed texture format the engine can use on a mobile GPU: there is no ETC2 path, and a device that does not sample ASTC 4x4 keeps RGBA8 textures (`m_SupportsAstc4x4`, [Modules/Render.md](Modules/Render.md#texture-compression)).
  No Adreno or HarmonyOS phone has been tried.
  The code has one Adreno workaround (`Source/Render/Vulkan/VulkanDriverWorkarounds.h`: Qualcomm Adreno 730, driver 512.597.0 up to 512.670.x, where descriptor pools are replaced instead of reset); its detection is unit-tested and it has never run on a device.
- Not tried:
  screen lock and the mirrored landscape side (both need input or a setting change on the phone).

### x86_64 emulator, Vulkan (`prismlab_render` as a render-only APK)

- Level:
  level 4, emulator; images rendered and compared with the goldens (level 3), with `-gpu host` on both backends and, on SwiftShader, SDL GPU only.
- Commands:
  - `python -I Tools/Android.py render --abi x86_64 --gpu host` (native Vulkan) and the same with `--backend sdlgpu-vulkan`;
  - SwiftShader: `--gpu swiftshader_indirect --backend sdlgpu-vulkan`.
- Result with `-gpu host` (host card NVIDIA GeForce RTX 4070 through the emulator's Vulkan translation, API 1.3):
  - native Vulkan and SDL GPU on Vulkan each render `preview_sphere`, `viewer_material_grid` and `viewer_lit_grid` and pass the golden comparison in the app, exit 0;
  - the mean error and off-pixel numbers were last recorded on 2026-12-19 (see the arm64-v8a entry), not repeated on the current build;
  - the rendered PNGs are pulled from the device.
- Result with `-gpu swiftshader_indirect` (run of 2026-12-19):
  - SDL GPU passes all three goldens (mean error 0.024, 0.084 and 0.073; off pixels 0.011, 0.066 and 0.066 %);
  - native Vulkan skips, because the device reports Vulkan 1.2;
  - earlier (2026-11-10) the emulator stopped answering after the first golden, and once on 2026-12-19 during an editor run (all threads suspended, cause not found).
- This host-GPU path checks API and shader correctness on Android.
  It is not a mobile GPU; the Pixel 6 Pro entry covers a physical arm64 device.
- Android specifics in the code:
  - shader and golden files are copied with `adb push` and `run-as cp` with a size check, because copying through `adb shell` standard input cut them at their first byte 0x1A;
  - the mimalloc NUMA node count is set explicitly, because its probe made a raw `access` system call that Android's seccomp filter answers with SIGSYS on x86_64;
  - object names are set on Android only with validation, because `vkSetDebugUtilsObjectNameEXT` crashes in the emulator's driver `vulkan.ranchu.so`.
- Results are written to `build/android-render/`.

## OpenHarmony

- OpenHarmony is built locally only: `.github/workflows/ci.yml` has no OpenHarmony job, so every entry below comes from a run on one machine.

### arm64 (`ohos-arm64`)

- Level: 0, compiles.
- Commands:
  - `python -I Tools/Check.py --compilers ohos` (core libraries, part of `--compilers all`: PASS);
  - `python -I Tools/Toolchains.py run ohos-arm64 -- cmake --preset ohos-arm64 -B build/ohos-apps -DPRISMLAB_BUILD_APPS=ON`, then `cmake --build build/ohos-apps --target prismlab_render`.
- Result:
  - the OpenHarmony NDK (`ohos.toolchain.cmake`, clang for aarch64-linux-ohos) builds the core libraries and, with the apps switched on, SDL's OpenHarmony port, the GPU renderer and the tool `prismlab_render`;
  - 461 build steps, 0 failures (2026-11-08, with the apps switched on, not repeated since; the libraries alone are built in every full check);
  - `file` reports `ELF 64-bit LSB pie executable, ARM aarch64 ... interpreter /lib/ld-musl-aarch64.so.1` (25 MB).
- The preset keeps the apps off, so `Check.py --compilers ohos` builds only the libraries.
- The editor target was not built for OpenHarmony.
- Never run:
  there is no OpenHarmony system image, and the DevEco emulator is a windowed application, so it was not used.
  An image comes through DevEco's SDK manager (a download and a Huawei account).

### x86_64 (`ohos-x86_64`)

- Level: 4, runs on an emulator, offscreen.
- Commands: `prismlab_render --caps` and its three golden checks (`--golden-check`, `--viewer-golden`, `--viewer-lights-golden`) with `--backend vulkan`.
- Result:
  on the Oniro 7.0 QEMU emulator in software emulation, with SwiftShader loaded directly as the Vulkan driver, all three checks pass.
- No window and no real GPU in this entry (it runs only `prismlab_render`); the editor is covered in the next entry.
- See [BUILDING.md](BUILDING.md).

### x86_64 editor app

- Level: 4, starts and draws on an emulator (last run 2026-12-04, not repeated on the current build).
- Command:
  `Tools/OHOS.py app` (package, signature, install, start, screen capture); it requires `--shaders`, the shader folder of a desktop build of the same commit.
- Result:
  on the Oniro 7.0 QEMU emulator in software emulation, the editor draws its panels and node canvas in an app window.
  - The model viewer and the material preview render on the packaged SwiftShader Vulkan driver (a CPU driver, no real GPU).
  - The preview starts from shaders compiled on the desktop and packaged.
  - An edited graph compiles in process with `glslang` (on by default, `PRISMLAB_ENABLE_GLSLANG`).
    The two shader tiers are described in [Modules/Render.md](Modules/Render.md).
  - It starts in landscape 1280x720.
- Known limits of this emulator setup, accepted for now:
  no guest GPU driver, the Windows hypervisor does not boot the image, software emulation draws slowly (the frame rate was not measured).
- Touch not exercised, no physical device.
- The Back key is handled in the editor (SDL maps the OpenHarmony Back key to AC_BACK) but was not exercised on a device.
- See [BUILDING.md](BUILDING.md).

## Evidence

What the entries above rest on, and what is still open:

- Unit-tested on the desktop:
  `content://` file access, Android default shader compilation (`Tools/TestAndroid.py`), OpenHarmony ABI packaging (`Tools/TestOHOS.py`).
- Emulator-verified:
  in-process `glslang` preview compilation, with no preview cache packaged, on the Android x86_64 and OpenHarmony x86_64 emulators on 2026-12-04 (the two shader tiers are described in [Modules/Render.md](Modules/Render.md)).
- Not yet verified:
  `content://` files used interactively, touch input on physical hardware, editing a graph interactively on a device (the Pixel 6 Pro runs were started from `adb` and not touched).

## Notes

- SDL is pinned to one commit of SDL's main branch for every platform (`deps.tsv`, row `sdl`).
- Cross builds (Android, OpenHarmony) generate the reflection code with a `metagen` built for the build machine (`python -I Tools/Toolchains.py host-metagen`).
- OpenHarmony ABI packaging:
  `Tools/OHOS.py` resolves `arm64-v8a` (`aarch64-linux-ohos`) and `x86_64` (`x86_64-linux-ohos`) from the build folder's `OHOS_ARCH` or from `--abi`.
  The emulator it starts is always `qemu-system-x86_64`.
