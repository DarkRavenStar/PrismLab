# Platform status

This page is for anyone who wants to know where PrismLab runs and how far each platform is verified.
It lists only what has been run.

## Support at a glance

| Platform | What works | Verified on | How far |
|---|---|---|---|
| Windows, Clang | editor, renderer, command line, tests | release gate | tests and headless run |
| Windows, MSVC | editor, renderer, command line, tests | earlier commits | tests, headless run, GPU images against goldens |
| Windows, clang-cl, MinGW GCC, zig | build, tests, headless start | earlier commits | tests and headless run |
| Linux (WSL Ubuntu), Clang | editor, command line, tests | release gate | tests and headless run, no GPU |
| Linux (WSL Ubuntu), GCC 13 | editor, command line, tests | earlier commits | tests and headless run, no GPU |
| Android x86_64 emulator | editor, renderer | release gate | emulator run |
| Android arm64, Pixel 6 Pro | editor and renderer on native Vulkan | started by the release gate; details from 2026-12-19 | started from `adb`, no touch input |
| OpenHarmony x86_64 emulator | editor, renderer | earlier commits (2026-12-04) | emulator run, software graphics |
| OpenHarmony arm64 | libraries and renderer compile | earlier commits | never run |
| macOS, iOS | nothing | | no preset, never built |

The GPU image comparisons and the Android and OpenHarmony runs are described below.
No interactive check has been made on a phone or a tablet.

## What gates release 1.0.0

Version 1.0.0 is gated on Clang on each of three platforms, all on the release commit:

- Windows:
  `python -I Tools/Check.py --compilers clang` (configure, build, tests, smoke, manifest, format, lint).
- Linux (WSL Ubuntu):
  `python -I Tools/Check.py --compilers linux-clang`; the GPU tests are skipped there.
- Android (NDK Clang):
  `python -I Tools/Check.py --compilers android-arm64,android-x86_64` (build and smoke), `python -I Tools/Android.py run` and `render` on the x86_64 emulator, and a start of the editor on a Pixel 6 Pro.
  The unit tests do not run on Android.

MSVC, MinGW GCC, Linux GCC, clang-cl, zig and OpenHarmony are not part of this gate.
What this page says about them comes from earlier commits.

## Desktop

### Windows

- Build and test with `python -I Tools/Check.py --compilers <preset>`; `msvc`, `clang`, `clang-cl`, `window` (MinGW GCC) and `zig` are the presets.
- The scenes render headless to PNG files with `python -I Tools/SceneScreenshots.py --compilers <preset>`.
- The GPU tests compare rendered images with goldens on native Vulkan and Direct3D 12 (NVIDIA GeForce RTX 4070, [Benchmarks/Render.md](Benchmarks/Render.md)).
- Three native Vulkan device-limit tests report Skipped on that card: they need a kind of host memory it does not offer.
  Their other checks pass, and the skipped read-back has not been run on any device.
- `zig` is not part of `--compilers all`.

### Linux (WSL Ubuntu)

- Build and test with `python -I Tools/Check.py --compilers linux-clang` or `linux-gcc` (GCC 13.3).
- The GPU tests are skipped, because WSL offers no GPU here.
- The editor has not been run on a native Linux desktop.

## Android

Renderer choice, touch, system bars and `content://` files are described in [Modules/Android.md](Modules/Android.md).
The minimum version is API 29.

### Emulator

- `python -I Tools/Android.py run --abi x86_64` builds the APK, installs it, starts the editor and captures the screen.
- The arm64 build runs on the API 36 x86_64 image with Google APIs, which translates the ARM code; `--touch` adds a two-finger pinch and drag.
- `python -I Tools/Android.py render --abi x86_64 --gpu host` renders three images and compares them with the goldens, on native Vulkan and on SDL GPU (`--backend sdlgpu-vulkan`); all three pass on both (2026-12-19, host GPU RTX 4070).
- The arm64 build of the renderer passes the three images on both backends too, on the translating image (2026-12-19).
- With the software GPU (`--gpu swiftshader_indirect`) the device offers Vulkan 1.2, so native Vulkan is skipped and SDL GPU passes all three images.

### Pixel 6 Pro (Mali-G78, Android 16)

- The editor and the renderer run on native Vulkan.
  On a build of 2026-12-19 the swapchain was pre-rotated, the menu bar and docks stayed clear of the system bars, and going to the home screen and back redrew the interface.
- The editor, in a Debug build, holds about 275 MiB of memory (PSS) without growth over 5 minutes.
- Frame times are on [Performance](PERFORMANCE.md#frame-time).
- Not tried: touch use, screen lock, the mirrored landscape side.
- The only compressed texture format used on mobile GPUs is ASTC 4x4; a device that cannot sample it keeps RGBA8 textures ([Modules/Render.md](Modules/Render.md#texture-compression)).
- No Adreno or HarmonyOS phone has been tried.
  The one Adreno workaround in the code is unit-tested and has never run on a device.

## OpenHarmony

OpenHarmony is built and run locally; continuous integration has no job for it.

### x86_64 emulator

- The editor draws its panels and node canvas in an app window, in landscape at 1280x720, on the Oniro 7.0 QEMU emulator in software emulation (last run 2026-12-04).
- The model viewer and material preview render on the packaged SwiftShader Vulkan driver, and an edited graph compiles in the app with glslang.
- `prismlab_render` passes its three golden image checks there.
- `Tools/OHOS.py app` packages, signs, installs and starts it; it needs the compiled shaders of a desktop build (`--shaders`).
- Touch and the Back key have not been exercised, and the frame rate was not measured.

### arm64

- The core libraries compile in every full check (`python -I Tools/Check.py --compilers ohos`).
- SDL's OpenHarmony port, the renderer and `prismlab_render` also compiled with the applications switched on (2026-11-08).
- The editor was not built for arm64, and nothing has run on an arm64 device or emulator.

## Known issues

- The Android emulator has twice stopped answering `adb` during a run (once on 2026-12-19 with every thread suspended); the cause is unknown.
- On Android, validation object names are set only when validation is on, because the emulator's Vulkan driver crashes on them.
