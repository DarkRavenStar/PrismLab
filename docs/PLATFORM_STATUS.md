# Platform status

One row per platform and compiler: the highest level reached, the date, the command, and where to find the output.
The levels, lowest first:

- Compiles.
- Unit tests pass.
- Headless app run, with the dummy video driver.
- GPU run with image readback compared to a golden image.
- Runs in an emulator, with a log or screenshot.
- Interactive check on a device.

A row lists only what has been run.

There is no macOS or iOS preset, and neither platform has been built or run.

| Platform | Level | Date | Command | Output |
|---|---|---|---|---|
| Windows, MinGW GCC (`window`, default tree) | headless run | 2026-11-01 | `python -I tools/check.py` and `python -I tools/scene_screenshots.py --compilers window` | unit tests and `--smoke` PASS; the 4 scenes of that date (`material`, `stress`, `showcase`, `empty`) rendered headless: `build/screenshots/window-<scene>.png`; the script now renders six, and no run of `pbr` or `pbr_error` is recorded here; GPU golden-image rows are in `Source/Render` |
| Windows, MSVC | headless run | 2026-11-01 | `python -I tools/check.py --compilers msvc` and `python -I tools/scene_screenshots.py --compilers msvc` | tests, smoke, `asInvoker` manifest check PASS; `build/screenshots/msvc-<scene>.png` |
| Windows, clang-cl, clang++ | headless run | 2026-11-01 | `python -I tools/check.py --compilers clang-cl,clang` | tests, smoke, manifest PASS (last full matrix run, 2026-11-02, `check.py --compilers all`); the scenes were not rendered |
| Windows, zig c++ | headless run | 2026-11-01 | `python -I tools/check.py --compilers zig` | libraries, tests and the SDL/ImGui editor build; `--smoke` and a showcase screenshot ran (2026-11-01, `build/zig-app`); `python -I tools/check.py --compilers zig` PASS (configure, build, test, smoke) |
| Linux (WSL Ubuntu), GCC 13 | headless run | 2026-11-01 | `python -I tools/check.py --compilers linux-gcc` and `python -I tools/scene_screenshots.py --compilers linux-gcc` | tests and `--smoke` PASS; `--scene material\|stress\|showcase\|empty --screenshot` all PASS (1920x1080 PNGs): `build/screenshots/linux-gcc-<scene>.png` |
| Linux (WSL Ubuntu), clang | headless run | 2026-11-01 | `python -I tools/check.py --compilers linux-clang` and `python -I tools/scene_screenshots.py --compilers linux-clang` | same as GCC: `build/screenshots/linux-clang-<scene>.png` |
| Android x86_64, API 36 emulator (`PrismLab_API_36_ATD_x86_64`), baseline minSdk 29 | emulator | 2026-11-01 | `python -I tools/android.py run --abi x86_64 --args "--scene showcase" --touch` | headless emulator: APK installed and launched, process alive, `libSDL3.so` loaded, `engine: rendered 3 frames: video driver android, renderer opengles2`; screen capture of the real display `build/android-logs/screen-x86_64-showcase.png` (1280x720, `adb exec-out screencap`); touch: `build/android-logs/screen-x86_64-showcase-touch.png` and the log lines below; logcat `build/android-logs/logcat-x86_64.txt` |
| Android arm64-v8a, translated by the API 36 x86_64 emulator image with Google APIs (`PrismLab_API_36_APIS_x86_64`) | emulator: the editor runs, and with `-gpu host` the renderer's images are compared with the goldens | 2026-12-02 | `python -I tools/android.py run --abi arm64-v8a --touch`; `python -I tools/android.py render --abi arm64-v8a --gpu host` and the same with `--backend sdlgpu-vulkan` | headless emulator: debug APK installed and launched, process alive, `engine: rendered 3 frames: video driver android, renderer opengles2`; injected two-finger gestures: pinch zoom 0.620 -> 1.137 (canvas scale factor) and drag pan; `build/android-logs/logcat-arm64-v8a.txt` and the screen captures beside it. With `-gpu host` (host card NVIDIA GeForce RTX 4070, API 1.3) native Vulkan and SDL GPU on Vulkan each pass the three goldens: mean error 0.000, 0.194 and 0.094 (0 is identical, limit 1.0), off pixels 0.000, 0.000 and 0.040 % (limit 0.5 %). One of two editor runs failed because the emulator stopped answering `adb` after the gestures; the repeat passed. With `-gpu swiftshader_indirect` the software device reports Vulkan 1.2, so native Vulkan skips. The ARM code runs through the image's translation, not on an ARM processor, and no physical device has been tried. In that 2026-12-02 capture, the editor drew under the system bars; `ReserveSystemBars` in `Source/Editor/main.cpp` was added afterwards (`SDL_GetWindowSafeArea`) and awaits a fresh emulator capture to confirm visually |
| Android x86_64 emulator, Vulkan (`prismlab_render` as a render-only APK) | emulator: images rendered and compared with the goldens, with `-gpu host` on both backends; on SwiftShader one golden only | 2026-11-10 | `python -I tools/android.py render --abi x86_64 --gpu host` (native Vulkan) and the same with `--backend sdlgpu-vulkan`; SwiftShader: `--gpu swiftshader_indirect --backend sdlgpu-vulkan` | With `-gpu host` (host card NVIDIA GeForce RTX 4070 through the emulator's Vulkan translation, API 1.3) native Vulkan and SDL GPU on Vulkan each render `preview_sphere`, `viewer_material_grid` and `viewer_lit_grid` and pass the golden comparison in the app, exit 0: mean error 0.000, 0.152 and 0.075 (limit 1.0), off pixels 0.000, 0.006 and 0.005 % (limit 0.5 %), the same numbers on both backends; the rendered PNGs are pulled from the device. With `-gpu swiftshader_indirect` SDL GPU passes `preview_sphere` (mean error 0.024, off pixels 0.011 %); the emulator then stops answering during `viewer_material_grid`, with no fatal line in its log, cause not found, so the other SwiftShader goldens and native Vulkan on SwiftShader did not run. This host-GPU path checks API and shader correctness on Android. It is not a mobile GPU, and no physical arm64 device has been tried. Android specifics in the code: shader and golden files are copied with `adb push` and `run-as cp` with a size check, because copying through `adb shell` standard input cut them at their first byte 0x1A; the mimalloc NUMA node count is set explicitly, because its probe made a raw `access` system call that Android's seccomp filter answers with SIGSYS on x86_64; object names are set on Android only with validation, because `vkSetDebugUtilsObjectNameEXT` crashes in the emulator's driver `vulkan.ranchu.so`. Results are written to `build/android-render/` |
| OpenHarmony arm64 (`ohos-arm64`) | compiles | 2026-11-08 | `python -I tools/check.py --compilers ohos` (core libraries, part of `--compilers all`: PASS); `python -I tools/toolchains.py run ohos-arm64 -- cmake --preset ohos-arm64 -B build/ohos-apps -DPRISMLAB_BUILD_APPS=ON` then `cmake --build build/ohos-apps --target prismlab_render` | the OpenHarmony NDK (`ohos.toolchain.cmake`, clang for aarch64-linux-ohos) builds the core libraries and, with the apps switched on, SDL's OpenHarmony port, the GPU renderer and the tool `prismlab_render`: 461 build steps, 0 failures, `file` reports `ELF 64-bit LSB pie executable, ARM aarch64 ... interpreter /lib/ld-musl-aarch64.so.1` (25 MB). The preset keeps the apps off, so `check.py --compilers ohos` builds only the libraries. The editor target was not built for OpenHarmony. Never run: there is no OpenHarmony system image, and the DevEco emulator is a windowed application, so it was not used. An image comes through DevEco's SDK manager (a download and a Huawei account) |
| OpenHarmony x86_64 (`ohos-x86_64`) | runs on an emulator, offscreen | 2026-12-03 | `prismlab_render --caps` and its three golden checks (`--golden-check`, `--viewer-golden`, `--viewer-lights-golden`) with `--backend vulkan` | Oniro 7.0 QEMU emulator in software emulation, SwiftShader loaded directly as the Vulkan driver: all three checks pass. No window, no real GPU, editor not built. See BUILDING.md |
| OpenHarmony x86_64 editor app | starts and draws on an emulator | 2026-12-03 | `tools/ohos.py app`: package, signature, install, start, screen capture | Oniro 7.0 QEMU emulator in software emulation: the editor draws its panels and node canvas in an app window. The model viewer and the material preview render on the packaged SwiftShader Vulkan driver (a CPU driver, no real GPU); the preview uses shaders compiled on the desktop and packaged, so an edited graph keeps the last picture. Starts in landscape 1280x720. Known limits of this emulator setup, accepted for now: no guest GPU driver, the Windows hypervisor does not boot the image, about 1 to 13 frames per second. Touch not exercised, no physical device. See BUILDING.md |

## Android touch mapping

Source: `Source/Editor/TouchGestures.cpp` (pure maths, tests in `tests/TouchGestureTests.cpp`) and the glue in `Source/Editor/main.cpp`.
One finger keeps SDL's touch-to-mouse mapping. The left button selects, moves nodes and box selects.
Two fingers do two things:

- SDL's own `SDL_EVENT_PINCH_UPDATE` comes from Android's scale gesture detector. It becomes mouse-wheel notches at the finger centre. This is pinch zoom, at 10 percent per notch like the wheel.
- The finger centre drives a held middle button, which pans the canvas. SDL has no two-finger pan event.

SDL's synthesized mouse events are dropped while a two-finger gesture runs.

Emulator test: `platform/android/EditorActivity.java` injects a two-finger pinch out and a two-finger drag into the window as Android `MotionEvent`s (`--touch`).
The events travel Android view system -> SDL -> `SDL_EVENT_FINGER_*` -> gesture code -> ImGui -> canvas. The app logs each canvas view change.
The log shows `pinch out zoom 0.620 -> 1.550 (OK)` (the zoom stops at 2.5), then a `two-finger drag: pan ... (OK)` line.
The committed picture [android_showcase_touch.png](screenshots/android_showcase_touch.png), taken after both gestures, shows 165 percent.
Not covered:

- The kernel input path. `sendevent` into the emulator's virtio touch devices did not reach the app on the headless emulator. Android reports those devices as inoperable until their display exists.
- Any real touch screen on a device.

## Two-tier shader model

### Tier 1: fixed shaders, precompiled

The fixed renderer, viewer and preview shaders (`Source/Render/Shaders/*.hlsl`) are compiled to SPIR-V by DXC on the build machine and packaged with the app.
The device does not compile them at startup.

- Android: in `assets/shaders/` of the APK.
  When `--shaders` is omitted, `tools/android.py build` runs the native build, then `tools/compile_shaders.py --spirv-only`.
  Without DXC it warns and builds the APK without them.
  With `--shaders`, it copies that folder.
- OpenHarmony: in `resources/rawfile/shaders/` of the HAP.
  `tools/ohos.py app` requires `--shaders`, the shader folder of a desktop build of the same commit.

### Tier 2: material graphs, compiled on the device

An edited MaterialX graph lowers to HLSL, which the vendored `glslang` compiles in process to SPIR-V on Android and OpenHarmony.
A package may also carry shaders precompiled on the desktop (`preview_cache`), which the editor looks up through `ReadPackagedPreviewShader`.
`tools/ohos.py app` generates that cache; `tools/android.py` does so only with `--shaders`.

Verified: with no preview cache packaged, the material preview compiled and drew on the Android x86_64 and OpenHarmony x86_64 emulators.
Not verified: editing a graph interactively, and any physical arm64 device.

## Notes

- `run` sets the emulator display to 1280x720 with `wm size`. The AVD default is a 320x640 phone, and the editor layout has no phone mode yet.
- The Android editor path is SDL_Renderer, which is OpenGL ES 2 on the emulator.
- The SDL GPU renderer runs on Android only as the tool `prismlab_render`. `tools/android.py render` packages it as the SDL main library of a render-only APK.
- A plain native executable cannot use SDL on Android, because SDL needs the Java VM. It crashed with a null JNI environment. The tool therefore needs an app process.
- SDL is pinned to a commit of SDL main (dedb925, 2026-10-25) for every platform: release 3.4.10 has no OpenHarmony port.
- Cross builds (Android, OpenHarmony) generate the reflection code with a `metagen` built for the build machine (`python -I tools/toolchains.py host-metagen`).
- Android system-bar insets: `ReserveSystemBars` in `Source/Editor/main.cpp` queries `SDL_GetWindowSafeArea` each frame on Android (ignoring empty safe areas) and applies the insets to the main ImGui viewport work rect (`WorkInsetMin`/`WorkInsetMax` and `BuildWorkInsetMin`/`BuildWorkInsetMax`). Visual confirmation in a fresh emulator capture is still pending.
- Android `content://` URIs: `Engine/Platform/ContentUri.h` plugs an Android `SDL_IOFromFile` handler (registered in `Source/Editor/main.cpp`) into `platform::ReadWholeFile` and `platform::WriteFileAtomically`, and `Source/Editor/DocumentFile.cpp` skips sibling `.bak` files and `std::filesystem::absolute` for `content://` URIs. Covered by desktop unit tests (`FileReadTests.cpp`, `FileWriteTests.cpp`); not yet exercised interactively on a device.
- OpenHarmony ABI packaging: `tools/ohos.py` resolves `arm64-v8a` (`aarch64-linux-ohos`, `entry/libs/arm64-v8a`) and `x86_64` (`x86_64-linux-ohos`, `entry/libs/x86_64`) from `CMakeCache.txt` or `--abi` (unit-tested in `tools/test_ohos.py`). The emulator launcher script remains `qemu-system-x86_64`.
- Evidence for the items above:
  - Unit-tested on the desktop: `content://` file access, Android default shader compilation (`tools/test_android.py`), OpenHarmony ABI packaging (`tools/test_ohos.py`).
  - Emulator-verified: in-process `glslang` preview compilation ([above](#two-tier-shader-model)).
  - Not yet verified: system-bar insets in a fresh emulator capture, `content://` files used interactively, anything on physical hardware.
