# Platform status

One row per platform and compiler: the highest level reached, the command, and where to find the output.
The levels, lowest first:

- Compiles.
- Unit tests pass.
- Headless app run, with the dummy video driver.
- GPU run with image readback compared to a golden image.
- Runs in an emulator, with a log or screenshot.
- Interactive check on a device.

A row lists only what has been run.

There is no macOS or iOS preset, and neither platform has been built or run.

| Platform | Level | Command | Output |
|---|---|---|---|
| Windows, MinGW GCC (`window`, default tree) | headless run | `python -I Tools/check.py` and `python -I Tools/scene_screenshots.py --compilers window` | unit tests and `--smoke` PASS; the 4 scenes of that date (`material`, `stress`, `showcase`, `empty`) rendered headless: `build/screenshots/window-<scene>.png`; the script now renders six, and no run of `pbr` or `pbr_error` is recorded here; GPU golden-image rows are in `Source/Render` |
| Windows, MSVC | headless run | `python -I Tools/check.py --compilers msvc` and `python -I Tools/scene_screenshots.py --compilers msvc` | tests, smoke, `asInvoker` manifest check PASS; `build/screenshots/msvc-<scene>.png` |
| Windows, clang-cl, clang++ | headless run | `python -I Tools/check.py --compilers clang-cl,clang` | tests, smoke, manifest PASS (last full matrix run, 2026-11-02, `check.py --compilers all`); the scenes were not rendered |
| Windows, zig c++ | headless run | `python -I Tools/check.py --compilers zig` | libraries, tests and the SDL/ImGui editor build; `--smoke` and a showcase screenshot ran (2026-11-01, `build/zig-app`); `python -I Tools/check.py --compilers zig` PASS (configure, build, test, smoke) |
| Linux (WSL Ubuntu), GCC 13 | headless run | `python -I Tools/check.py --compilers linux-gcc` and `python -I Tools/scene_screenshots.py --compilers linux-gcc` | tests and `--smoke` PASS; `--scene material\|stress\|showcase\|empty --screenshot` all PASS (1920x1080 PNGs): `build/screenshots/linux-gcc-<scene>.png` |
| Linux (WSL Ubuntu), clang | headless run | `python -I Tools/check.py --compilers linux-clang` and `python -I Tools/scene_screenshots.py --compilers linux-clang` | same as GCC: `build/screenshots/linux-clang-<scene>.png` |
| Android x86_64, API 36 emulator (`PrismLab_API_36_ATD_x86_64`), baseline minSdk 29 | emulator | `python -I Tools/android.py run --abi x86_64 --args "--scene showcase" --touch` | headless emulator: APK installed and launched, process alive, `libSDL3.so` loaded, `engine: rendered 3 frames: video driver android, renderer opengles2`; screen capture of the real display `build/android-logs/screen-x86_64-showcase.png` (1280x720, `adb exec-out screencap`); touch: `build/android-logs/screen-x86_64-showcase-touch.png` and the log lines below; logcat `build/android-logs/logcat-x86_64.txt` |
| Android arm64-v8a, translated by the API 36 x86_64 emulator image with Google APIs (`PrismLab_API_36_APIS_x86_64`) | emulator: the editor runs, and with `-gpu host` the renderer's images are compared with the goldens | `python -I Tools/android.py run --abi arm64-v8a --touch`; `python -I Tools/android.py render --abi arm64-v8a --gpu host` and the same with `--backend sdlgpu-vulkan` | headless emulator: debug APK installed and launched, process alive, `engine: rendered 3 frames: video driver android, renderer opengles2`; injected two-finger gestures: pinch zoom 0.620 -> 1.137 (canvas scale factor) and drag pan; `build/android-logs/logcat-arm64-v8a.txt` and the screen captures beside it. With `-gpu host` (host card NVIDIA GeForce RTX 4070, API 1.3) native Vulkan and SDL GPU on Vulkan each pass the three goldens: mean error 0.000, 0.194 and 0.094 (0 is identical, limit 1.0), off pixels 0.000, 0.000 and 0.040 % (limit 0.5 %). One of two editor runs failed because the emulator stopped answering `adb` after the gestures; the repeat passed. With `-gpu swiftshader_indirect` the software device reports Vulkan 1.2, so native Vulkan skips. The ARM code runs through the image's translation, not on an ARM processor; the physical Pixel 6 Pro is the next row. In that 2026-12-02 capture, the editor drew under the system bars; `ReserveSystemBars` in `Source/Editor/EditorHost.cpp` was added afterwards (`SDL_GetWindowSafeArea`); a Pixel 6 Pro capture of 2026-12-19 (below) shows the editor clear of the system bars |
| Android arm64-v8a, Pixel 6 Pro (Mali GPU, Android 16) | physical device: the editor runs on native Vulkan | `python -I Tools/android.py build --abi arm64-v8a`, `adb install -r` of the debug APK, `adb shell am start -n org.prismlab.editor/.EditorActivity --es args "'--scene stress --perf-hud --no-frame-limit'"`, `adb exec-out screencap -p` | 2026-12-19, debug APK: log `renderer vulkan-native`; the swapchain is pre-rotated (1080x2340 image, UI drawn 2340x1080 upright); home and back to the app releases and makes the presentation surface again and the UI draws; the menu bar and docks stay clear of the system bars. Performance HUD with the frame limit off, about 25 s after start, phone charging at 39 °C: `stress` scene (200 nodes) 259 FPS, 3.70 ms per frame (p95 5.57 ms), CPU 3.12 ms of which canvas 1.94 ms, 42 draws; `pbr` scene 385 FPS, 2.27 ms (p95 3.89 ms), CPU 1.97 ms, canvas 0.96 ms, 39 draws. GPU time is not shown: the HUD reports no GPU timestamps on this host. One capture per scene, not repeated; screen lock and the mirrored landscape side were not tried (both need input or a setting change on the phone) |
| Android x86_64 emulator, Vulkan (`prismlab_render` as a render-only APK) | emulator: images rendered and compared with the goldens, with `-gpu host` on both backends; on SwiftShader one golden only | `python -I Tools/android.py render --abi x86_64 --gpu host` (native Vulkan) and the same with `--backend sdlgpu-vulkan`; SwiftShader: `--gpu swiftshader_indirect --backend sdlgpu-vulkan` | With `-gpu host` (host card NVIDIA GeForce RTX 4070 through the emulator's Vulkan translation, API 1.3) native Vulkan and SDL GPU on Vulkan each render `preview_sphere`, `viewer_material_grid` and `viewer_lit_grid` and pass the golden comparison in the app, exit 0: mean error 0.000, 0.152 and 0.075 (limit 1.0), off pixels 0.000, 0.006 and 0.005 % (limit 0.5 %), the same numbers on both backends; the rendered PNGs are pulled from the device. With `-gpu swiftshader_indirect` SDL GPU passes `preview_sphere` (mean error 0.024, off pixels 0.011 %); the emulator then stops answering during `viewer_material_grid`, with no fatal line in its log, cause not found, so the other SwiftShader goldens and native Vulkan on SwiftShader did not run. This host-GPU path checks API and shader correctness on Android. It is not a mobile GPU; the Pixel 6 Pro row covers a physical arm64 device. Android specifics in the code: shader and golden files are copied with `adb push` and `run-as cp` with a size check, because copying through `adb shell` standard input cut them at their first byte 0x1A; the mimalloc NUMA node count is set explicitly, because its probe made a raw `access` system call that Android's seccomp filter answers with SIGSYS on x86_64; object names are set on Android only with validation, because `vkSetDebugUtilsObjectNameEXT` crashes in the emulator's driver `vulkan.ranchu.so`. Results are written to `build/android-render/` |
| OpenHarmony arm64 (`ohos-arm64`) | compiles | `python -I Tools/check.py --compilers ohos` (core libraries, part of `--compilers all`: PASS); `python -I Tools/toolchains.py run ohos-arm64 -- cmake --preset ohos-arm64 -B build/ohos-apps -DPRISMLAB_BUILD_APPS=ON` then `cmake --build build/ohos-apps --target prismlab_render` | the OpenHarmony NDK (`ohos.toolchain.cmake`, clang for aarch64-linux-ohos) builds the core libraries and, with the apps switched on, SDL's OpenHarmony port, the GPU renderer and the tool `prismlab_render`: 461 build steps, 0 failures, `file` reports `ELF 64-bit LSB pie executable, ARM aarch64 ... interpreter /lib/ld-musl-aarch64.so.1` (25 MB). The preset keeps the apps off, so `check.py --compilers ohos` builds only the libraries. The editor target was not built for OpenHarmony. Never run: there is no OpenHarmony system image, and the DevEco emulator is a windowed application, so it was not used. An image comes through DevEco's SDK manager (a download and a Huawei account) |
| OpenHarmony x86_64 (`ohos-x86_64`) | runs on an emulator, offscreen | `prismlab_render --caps` and its three golden checks (`--golden-check`, `--viewer-golden`, `--viewer-lights-golden`) with `--backend vulkan` | Oniro 7.0 QEMU emulator in software emulation, SwiftShader loaded directly as the Vulkan driver: all three checks pass. No window, no real GPU, editor not built. See BUILDING.md |
| OpenHarmony x86_64 editor app | starts and draws on an emulator | `Tools/ohos.py app`: package, signature, install, start, screen capture | Oniro 7.0 QEMU emulator in software emulation: the editor draws its panels and node canvas in an app window. The model viewer and the material preview render on the packaged SwiftShader Vulkan driver (a CPU driver, no real GPU); the preview uses shaders compiled on the desktop and packaged, so an edited graph keeps the last picture. Starts in landscape 1280x720. Known limits of this emulator setup, accepted for now: no guest GPU driver, the Windows hypervisor does not boot the image, about 1 to 13 frames per second. Touch not exercised, no physical device. See BUILDING.md |

Android details (renderer choice, touch mapping, system bars, `content://` files) are in [Modules/Android.md](Modules/Android.md).

## Two-tier shader model

### Tier 1: fixed shaders, precompiled

The fixed renderer, viewer and preview shaders (`Source/Render/Shaders/*.hlsl`) are compiled to SPIR-V by DXC on the build machine and packaged with the app.
The device does not compile them at startup.

- Android: in `Assets/shaders/` of the APK.
  When `--shaders` is omitted, `Tools/android.py build` runs the native build, then `Tools/compile_shaders.py --spirv-only`.
  Without DXC it warns and builds the APK without them.
  With `--shaders`, it copies that folder.
- OpenHarmony: in `resources/rawfile/shaders/` of the HAP.
  `Tools/ohos.py app` requires `--shaders`, the shader folder of a desktop build of the same commit.

### Tier 2: material graphs, compiled on the device

An edited MaterialX graph lowers to HLSL, which the vendored `glslang` compiles in process to SPIR-V on Android and OpenHarmony (and on desktop when DXC is absent).
A package may also carry shaders precompiled on the desktop (`preview_cache`), which the editor looks up through `ReadPackagedPreviewShader`.
`Tools/ohos.py app` generates that cache; `Tools/android.py` does so only with `--shaders`.

Verified: with no preview cache packaged, the material preview compiled and drew on the Android x86_64 and OpenHarmony x86_64 emulators.
Not verified: editing a graph interactively on a device (the Pixel 6 Pro runs were started from `adb` and not touched).

## Notes

- SDL is pinned to a commit of SDL main (dedb925, 2026-10-25) for every platform, because the OpenHarmony port is on SDL main.
  Unverified: that the latest SDL release lacks that port; it was not rechecked for this page.
- Cross builds (Android, OpenHarmony) generate the reflection code with a `metagen` built for the build machine (`python -I Tools/toolchains.py host-metagen`).
- OpenHarmony ABI packaging: `Tools/ohos.py` resolves `arm64-v8a` (`aarch64-linux-ohos`, `entry/libs/arm64-v8a`) and `x86_64` (`x86_64-linux-ohos`, `entry/libs/x86_64`) from `CMakeCache.txt` or `--abi` (unit-tested in `Tools/test_ohos.py`). The emulator launcher script remains `qemu-system-x86_64`.
- Evidence for the items above:
  - Unit-tested on the desktop: `content://` file access, Android default shader compilation (`Tools/test_android.py`), OpenHarmony ABI packaging (`Tools/test_ohos.py`).
  - Emulator-verified: in-process `glslang` preview compilation ([above](#two-tier-shader-model)).
  - Not yet verified: `content://` files used interactively, touch input on physical hardware.
