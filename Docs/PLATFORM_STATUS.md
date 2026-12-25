# Platform status

This page is for anyone who wants to know where PrismLab runs and how far each platform is verified.
It lists only what has been run.

## Support at a glance

| Platform | What works | How far |
|---|---|---|
| Windows, Clang | editor, renderer, command line, tests | tests and headless run |
| Windows, MSVC | editor, renderer, command line, tests | tests, headless run, GPU images against goldens |
| Windows, clang-cl, MinGW GCC, zig | build, tests, headless start | tests and headless run |
| Linux (WSL Ubuntu), Clang | editor, command line, tests | tests and headless run, no GPU |
| Linux (WSL Ubuntu), GCC 13 | editor, command line, tests | tests and headless run, no GPU |
| Android x86_64 emulator | editor, renderer | emulator run |
| Android arm64, Pixel 6 Pro | editor and renderer on native Vulkan | started from `adb`, every panel, simulated touch only |
| OpenHarmony x86_64 emulator | editor, renderer | emulator run, software graphics |
| OpenHarmony arm64 | libraries and renderer compile | never run |
| macOS, iOS | nothing | no preset, never built |

The GPU image comparisons and the Android and OpenHarmony runs are described below.
On the phone every panel was started, and touch was tried with simulated input only.

## Verified configurations

The release is checked with these compilers and systems:

- Windows:
  `python -I Tools/Check.py --compilers window,msvc,clang-cl,clang,zig` (configure, build, tests, smoke, manifest, format, lint).
- Linux (WSL Ubuntu):
  `python -I Tools/Check.py --compilers linux-gcc,linux-clang`; the GPU tests are skipped there.
- Android (NDK Clang):
  `python -I Tools/Check.py --compilers android-arm64,android-x86_64` (build and smoke), `python -I Tools/Android.py run` and `render` on the x86_64 emulator, and the editor on an Android phone.
  The unit tests do not run on Android.
- OpenHarmony:
  `python -I Tools/Check.py --compilers ohos-arm64,ohos-x86_64` (build only), and the editor on the x86_64 emulator.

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
- The GPU tests are skipped, because WSL offers no GPU.
- The editor has not been run on a native Linux desktop.

## Android

Renderer choice, touch, system bars and `content://` files are described in [Modules/Android.md](Modules/Android.md).
The minimum version is API 29.

### Emulator

- `python -I Tools/Android.py run --abi x86_64` builds the APK, installs it, starts the editor and captures the screen.
- The arm64 build runs on the API 36 x86_64 image with Google APIs, which translates the ARM code; `--touch` adds a two-finger pinch and drag.
- `python -I Tools/Android.py render --abi x86_64 --gpu host` renders three images and compares them with the goldens, on native Vulkan and on SDL GPU (`--backend sdlgpu-vulkan`); all three pass on both (host GPU RTX 4070).
- The arm64 build of the renderer passes the three images on both backends too, on the translating image.
- With the software GPU (`--gpu swiftshader_indirect`) the device offers Vulkan 1.2, so native Vulkan is skipped and SDL GPU passes all three images.

### Pixel 6 Pro (Mali-G78, Android 16)

- The editor and the renderer run on native Vulkan.
  The swapchain is pre-rotated, the menu bar and docks stay clear of the system bars, and going to the home screen and back redraws the interface.
- The editor, in a Debug build, holds about 275 MiB of memory (PSS) without growth over 5 minutes.
- Frame times are on [Performance](PERFORMANCE.md#frame-time).
- Touch was tried only with simulated input. Not tried: screen lock, the mirrored landscape side.
- The only compressed texture format used on mobile GPUs is ASTC 4x4; a device that cannot sample it keeps RGBA8 textures ([Modules/Render.md](Modules/Render.md#texture-compression)).
- No Adreno or HarmonyOS phone has been tried.
  The one Adreno workaround in the code is unit-tested and has never run on a device.

## OpenHarmony

OpenHarmony is built and run locally; continuous integration has no job for it.

### x86_64 emulator

- The editor draws its panels and node canvas in an app window, in landscape at 1280x720, on the Oniro 7.0 QEMU emulator in software emulation.
- The model viewer and material preview render on the packaged SwiftShader Vulkan driver, and an edited graph compiles in the app with glslang.
- `PrismLabRender` passes its three golden image checks there.
- `Tools/OHOS.py app` packages, signs, installs and starts it; it needs the compiled shaders of a desktop build (`--shaders`).
- Touch and the Back key have not been exercised, and the frame rate was not measured.

### arm64

- The core libraries compile in every full check (`python -I Tools/Check.py --compilers ohos`).
- SDL's OpenHarmony port, the renderer and `PrismLabRender` also compiled with the applications switched on.
- The editor was not built for arm64, and nothing has run on an arm64 device or emulator.

## Known issues

- The Android emulator occasionally stops answering `adb` during a run.
- On Android, validation object names are set only when validation is on, because the emulator's Vulkan driver crashes on them.
