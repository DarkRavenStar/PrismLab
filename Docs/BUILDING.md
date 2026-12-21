# Building PrismLab

This page takes you from a fresh machine to a running editor.
Read it top to bottom the first time: install the prerequisites, get the source, then pick the easiest way (VS Code) or the command line.
The per-platform sections and the reference tables at the end are for when you need them.
[TESTING.md](TESTING.md) covers the check script that builds and tests every preset at once.

## Contents

- [1. Prerequisites](#1-prerequisites)
- [2. Get the source](#2-get-the-source)
- [3. The easiest way: VS Code](#3-the-easiest-way-vs-code)
- [4. The command line way](#4-the-command-line-way)
- [5. Windows](#5-windows)
- [6. Linux](#6-linux)
- [7. Android](#7-android)
- [8. OpenHarmony](#8-openharmony)
- [9. Reference](#9-reference)

## 1. Prerequisites

Every platform needs:

- CMake 3.25 or newer, because the presets file is version 6.
  The Android SDK's CMake 3.22 is enough for the Android native build.
- Ninja, on `PATH`.
  Every preset in the root `CMakePresets.json` uses it; the separate tool projects under `Tools/` have their own presets.
- Python 3, for the build, test and Android scripts in `Tools/`.
- Git, for the five submodules: SDL3, Dear ImGui, doctest, mimalloc and glslang.
- A C++20 compiler.
  Which one depends on your platform; see [Presets](#presets).

On Windows, install one of these compilers:

- Visual Studio 2022 with the "Desktop development with C++" workload, or the Build Tools for Visual Studio 2022.
  This is the reference compiler (`msvc`), and `clang-cl` and `clang` use its libraries.
- MinGW-w64 GCC (preset `window`), optionally with ccache.
- zig (preset `zig`), if you want no Visual Studio or MinGW at all.

For the GPU parts:

- The Vulkan SDK.
  It brings DXC, the shader compiler that writes DXIL and SPIR-V, `spirv-val`, and the validation layers.
- A GPU with Vulkan 1.3 or Direct3D 12.
  Without one, the GPU tests are skipped, not failed (see [TESTING.md](TESTING.md#gpu-tests)).

Without DXC the build still succeeds: the shader step is skipped and the GPU tests report SKIP.
CMake prints a warning at configure time, and `Tools/Check.py` lists the skipped GPU tests with the reason; a passing `ctest` without DXC proves nothing about the GPU (`-DPRISMLAB_REQUIRE_DXC=ON` turns the skip into a failure).

Optional:

- VS Code with the recommended extensions (clangd, CMake Tools, C/C++); VS Code offers them when you open the folder.
- LLVM (clang, clang-cl, clang-format), for the presets `clang-cl` and `clang` and the format check.
- WSL with a Linux distribution that has `g++` or `clang++`, `cmake` and `ninja`, to build the Linux presets from Windows.
- The Android SDK, NDK and JDK 17 or 21, for Android.
- The OpenHarmony SDK (its `native` folder), for OpenHarmony.
- Node.js and npm, for the VS Code extension and its unit tests.
- The Tracy profiler, to look at a `--profile` run (the client is built in by default).

On a new machine, run this first; it prints each main toolchain (`window`, `msvc`, `clang-cl`, `clang`, `zig`, the Android, OpenHarmony and Linux presets) with `found`, or `MISSING` and the reason:

```powershell
python -I Tools/Toolchains.py list
```

PrismLab writes no install path into the repository:
each tool is found through an environment variable, then `PATH` and the usual install folders.
[Where tools are found](#where-tools-are-found) explains the order and how to point PrismLab at a tool it cannot find.

## 2. Get the source

Replace `<repository URL>` with the repository address:

```powershell
git clone --recursive <repository URL> prismlab
cd prismlab
python -I Tools/Deps.py status
```

`Deps.py status` prints one line per dependency, ending in `ok`, `ok (dirty)`, `MISSING (run init)` or `DIFFERENT <commit> != pin <commit>`; the last two make it exit 1.
If you cloned without `--recursive`, run `python -I Tools/Deps.py init` (or `git submodule update --init`).

## 3. The easiest way: VS Code

1. Install the prerequisites above, including the Visual Studio C++ workload on Windows.
2. Open the `prismlab` folder in VS Code and install the recommended extensions when it asks.
3. Run the task `prismlab: toolchains` (Terminal > Run Task) to see which compilers were found.
4. Press F5.
   On Windows this runs the launch configuration `msvc: editor (Debug)`: it fetches missing submodules, configures and builds the `msvc` preset, then starts the editor in the debugger.

You do not need a Visual Studio developer prompt.
The `msvc`, `clang-cl` and `window` tasks run their commands through `Tools/Toolchains.py` (the `msvc` and `clang-cl` build tasks through `Tools/RunEditor.py`, which calls it).
It finds Visual Studio with `vswhere` and loads its environment for that one command, so F5 works from a plain VS Code window.

Other useful entries:

- Launch configurations: `msvc: editor (Release)`, `clang-cl: editor (Debug)`, and `window: editor (gdb)` for the MinGW build (needs `gdb` on `PATH`).
- Tasks: `msvc: build`, `msvc: test`, `msvc: build (release)`, `msvc: test (release)`, `window: configure`, `window: build`, `window: test`, `window: run editor`, `prismlab: check (window)`, `prismlab: lint`, `prismlab: format all`, and the `android:` tasks.
- Code completion:
  clangd reads `compile_commands.json` at the repository root; the task `prismlab: generate compile_commands.json` writes it, and opening the folder writes it once if it is missing.

On Linux, or without VS Code, the same one-step build and start is:

```powershell
python -I Tools/RunEditor.py --run
```

It fetches missing submodules, configures and builds (Windows: `msvc`; Linux: `linux-gcc`), then starts the editor.
Add `--release` for the Release build (Windows), or `--preset clang-cl`, `--preset window` (Windows) or `--preset linux-clang` (Linux) for another compiler.
In Zed, the task `Run Editor` runs `Tools/RunEditor.py --release --run`, so on Windows it builds and starts the Release editor.

The full editor setup (every extension, task and debug configuration, the formatter extension, and Zed) is in [IDE_SETUP.md](IDE_SETUP.md).

## 4. The command line way

Every build goes through a preset in [CMakePresets.json](../CMakePresets.json), and the build folder is `build/<preset>` unless you pass `-B`.
For a configure preset (for example `msvc`, `clang-cl`, `clang`, `window`, `zig`, `linux-gcc`, `linux-clang`; the full list is in [CMakePresets.json](../CMakePresets.json)) the three steps are:

```powershell
cmake --preset <preset>
cmake --build --preset <preset>
ctest --preset <preset>
```

The programs land in `build/<preset>/bin/<config>/`, for example `build/msvc/bin/Debug/prismlab_editor.exe`.
Multi-config presets (`msvc`, `clang-cl`, `clang`) build `Debug` by default and take `--config Release`; `msvc-release` is a ready Release preset.
Single-config presets always build `Debug`.

Some names are only build and test presets, not configure presets:

- `msvc-release`: configure `msvc`, then `cmake --build --preset msvc-release` and `ctest --preset msvc-release`.
- `msvc-unity-release`: configure `msvc-unity`, then build and test with `msvc-unity-release` (`msvc-unity` itself has a build preset but no test preset).

The sanitizer presets (`msvc-asan`, `linux-clang-asan-ubsan`, `linux-clang-tsan`) are ordinary configure, build and test presets, driven by `Tools/Sanitize.py`.
The Android and OpenHarmony presets have configure and build presets but no test preset.

### When Windows needs the Visual Studio environment

The presets `msvc`, `msvc-unity`, `msvc-asan`, `clang-cl` and `clang` use the Ninja generator.
Ninja only runs the commands CMake wrote; it does not look for Visual Studio.
So the compiler (`cl.exe`), the linker, the resource compiler and the Windows SDK headers and libraries must already be in the environment (`PATH`, `INCLUDE`, `LIB`).
Visual Studio's `vcvars64.bat` sets those variables; a "developer prompt" is just a shell where it already ran.
`clang-cl` and `clang` need it too, because they compile against the Visual Studio and Windows SDK libraries.

The presets `window` (MinGW), `zig`, and the Linux, Android and OpenHarmony presets do not need it.

You have three ways to provide it; pick one:

- `python -I Tools/Toolchains.py run <preset> -- <command>` loads the environment for that one command.
  It prints the output only when the command ends.
  `<preset>` is a toolchain name that `Toolchains.py list` shows; for `msvc-unity` use `msvc` (`python -I Tools/Toolchains.py run msvc -- cmake --preset msvc-unity`).
- `Tools\vsdev.cmd <command>` does the same and shows the output live, which is better for a long build.
- A developer prompt ("x64 Native Tools Command Prompt for VS 2022"), where you type the plain commands.

The first MSVC-family build records the Visual Studio installation it found in `build/vs-install.txt`, so one build folder never mixes two compiler versions.

## 5. Windows

### MSVC, the reference compiler

```powershell
python -I Tools/Toolchains.py run msvc -- cmake --preset msvc
python -I Tools/Toolchains.py run msvc -- cmake --build --preset msvc
python -I Tools/Toolchains.py run msvc -- ctest --preset msvc
build/msvc/bin/Debug/prismlab_editor.exe
```

For Release, use the presets `msvc-release` for build and test; the programs land in `build/msvc/bin/Release`.
`msvc-unity` is the same compiler with a unity build (`CMAKE_UNITY_BUILD=ON`); its Release build and test preset is `msvc-unity-release`.

### clang-cl and clang

The same commands with `clang-cl` or `clang` in place of `msvc`.
`clang` uses LLVM's `clang++`; set `LLVM_ROOT` when it is neither in the Visual Studio copy, nor in `%ProgramFiles%\LLVM`, nor on `PATH`.

### MinGW GCC (`window`)

```powershell
python -I Tools/Toolchains.py run window -- cmake --preset window
python -I Tools/Toolchains.py run window -- cmake --build --preset window
python -I Tools/Toolchains.py run window -- ctest --preset window
build/window/bin/Debug/prismlab_editor.exe
```

`window` is the default compiler of `Tools/Check.py` on Windows.
Set `MINGW_ROOT` to the folder that holds `bin/gcc.exe` when it is not found.
ccache is used when `CCACHE` names it or it is on `PATH`.

### zig

```powershell
python -I Tools/Toolchains.py run zig -- cmake --preset zig
python -I Tools/Toolchains.py run zig -- cmake --build --preset zig
```

The `zig` preset (`Cmake/Toolchain/zig.cmake`) targets `x86_64-windows-gnu`:
a Windows build with zig's clang and no Visual Studio or MinGW install.
Set `ZIG_ROOT` to the folder with `zig.exe` when it is not on `PATH`.
It builds the libraries, the tests and the editor.
Its programs carry no Windows manifest, because zig has no resource compiler.
`python -I Tools/Check.py --compilers all` leaves `zig` out; run it by name with `--compilers zig`.

## 6. Linux

On Ubuntu or Debian, install a compiler, CMake, Ninja and the libraries SDL3 needs, then build:

```bash
sudo apt-get install build-essential git python3 ninja-build cmake clang libx11-dev libxext-dev libxrandr-dev libxcursor-dev libxi-dev libxss-dev \
    libxfixes-dev libwayland-dev libxkbcommon-dev libegl1-mesa-dev libgl1-mesa-dev libasound2-dev libpulse-dev \
    libdrm-dev libgbm-dev libudev-dev
cmake --preset linux-gcc
cmake --build --preset linux-gcc
ctest --preset linux-gcc
./build/linux-gcc/bin/Debug/prismlab_editor --scene pbr
```

Use `linux-clang` for clang.

From Windows, the same presets build inside WSL:

```powershell
python -I Tools/Check.py --compilers linux-gcc
python -I Tools/Toolchains.py run linux-gcc -- <command>
```

The script takes the first WSL distribution that has the compiler, `cmake` and `ninja`; `PRISMLAB_WSL_DISTRO` names the one it tries first.

## 7. Android

1. Install the Android SDK, the NDK and a JDK 17 or 21.
2. Check what was found:

   ```powershell
   python -I Tools/Android.py doctor
   ```

3. Build, install and start on an emulator (started headless):

   ```powershell
   python -I Tools/Android.py run --abi x86_64
   ```

`Tools/Android.py` finds the tools through `ANDROID_HOME` (or `ANDROID_SDK_ROOT`), `ANDROID_NDK_HOME` (else the newest NDK under the SDK) and `JAVA_HOME`.
Its other commands:

- `build --abi arm64-v8a`: build the APK only.
- `render --abi x86_64`:
  `prismlab_render` as a render-only APK, running the capability report and the golden checks on the device.
- `show`:
  build once, start the emulator with a window and leave the editor running; `stop` ends that emulator.
- `host`: only generate the Gradle project in `build/android-host/<abi>`.

All options are in [the Android options table](#android-tool-options).

Good to know:

- The baseline is minSdk 29 (Android 10). Native Vulkan needs a Vulkan 1.3 device; a phone below that draws with SDL's GPU renderer.
- `--abi arm64-v8a` runs on the emulator when the image translates arm64, such as the API 36 x86_64 image with Google APIs.
- The Gradle build runs offline from the cache in `GRADLE_USER_HOME`.
- The presets `android-arm64` and `android-x86_64` build only the native libraries; `python -I Tools/Check.py --compilers android-arm64` runs them.
- [The Android module page](Modules/Android.md) describes the project template, and [PLATFORM_STATUS.md](PLATFORM_STATUS.md) what has run where.

### Why a cross build needs a host metagen

Reflection code is generated at build time by `metagen`, which must run on the build machine.
A cross build therefore builds a host `metagen` first (`python -I Tools/Toolchains.py host-metagen`, built in `build/host-tools` and copied to `Tools/bin`) and passes it to CMake through `PRISMLAB_HOST_METAGEN`.
`Toolchains.py run` and `Check.py` do this for you.
A plain `cmake --preset android-arm64` without that variable stops at configure with a message that says so, unless `Tools/bin` holds a host `metagen` newer than its sources.

## 8. OpenHarmony

Set `OHOS_SDK_NATIVE` to the `native` folder of the OpenHarmony SDK (the folder that holds `build/cmake/ohos.toolchain.cmake`), then:

```powershell
python -I Tools/Check.py --compilers ohos
```

That builds the core libraries and checks that the generated node catalogue is in the material library.
The preset keeps the apps off.
To build the renderer tool as well:

```powershell
python -I Tools/Toolchains.py run ohos-arm64 -- cmake --preset ohos-arm64 -B build/ohos-apps -DPRISMLAB_BUILD_APPS=ON
python -I Tools/Toolchains.py run ohos-arm64 -- cmake --build build/ohos-apps --target prismlab_render
```

`Tools/OHOS.py` picks the ABI from `CMakeCache.txt` or `--abi`: `arm64-v8a` (`aarch64-linux-ohos`, `entry/libs/arm64-v8a`) or `x86_64` (`x86_64-linux-ohos`, `entry/libs/x86_64`).

### Running on the x86_64 emulator

The `ohos-x86_64` preset builds `prismlab_render` for an x86_64 OpenHarmony system (configure with `-DPRISMLAB_BUILD_APPS=ON`).
It has run on the Oniro 7.0 QEMU emulator, which ships no Vulkan driver, so SwiftShader built with the OpenHarmony NDK is loaded directly.
One command starts the emulator without a window (or uses a running one), copies the files, runs the capability report and three golden checks, and pulls the rendered images into `<build folder>/ohos-images`:

```powershell
python -I Tools/OHOS.py run --build <build folder> --shaders <shaders folder of a desktop build>
```

The settings it needs (the emulator launcher, the SwiftShader library) are listed at the top of `Tools/OHOS.py`.
What it does for you:

- copies the program, `libc++_shared.so` from the NDK, the compiled shaders and the golden images to the guest;
- sets `SDL_VULKAN_LIBRARY` to `libvk_swiftshader.so` and `SDL_VIDEO_DRIVER=offscreen`, and adds the program's folder, `/system/lib64/ndk` and `/system/lib64/platformsdk` to `LD_LIBRARY_PATH`;
- passes absolute paths, because SDL opens a relative path as an application resource, which a plain program does not have.

### The editor as an app

Build the editor as the app's native library, then pack, sign, install and start it with one command:

```powershell
python -I Tools/Toolchains.py run ohos-x86_64 -- cmake --preset ohos-x86_64 -B build/ohos-x86_64-app -DPRISMLAB_BUILD_APPS=ON -DPRISMLAB_OHOS_APP=ON
python -I Tools/Toolchains.py run ohos-x86_64 -- cmake --build build/ohos-x86_64-app --target prismlab_editor
python -I Tools/OHOS.py app --build build/ohos-x86_64-app --shaders <shaders folder of a desktop build> --instance 1 --keep-running
```

- It uses SDL's OpenHarmony project template with DevEco Studio's `hvigor` (`PRISMLAB_DEVECO` names the DevEco Studio folder), and saves the guest's screen beside the package.
- `--size WIDTHxHEIGHT` sets the resolution of a newly started emulator (default `1280x720`); `--fullscreen` keeps the emulator's own size.
  The two cannot be combined, and an emulator that is already running keeps its display.
- The packages must be signed; the signer is a script you provide (`PRISMLAB_OHOS_SIGNER`, see the header of `Tools/OHOS.py`).
- When the system offers no Vulkan device, the app uses the SwiftShader driver named by `PRISMLAB_OHOS_SWIFTSHADER`, which `app` packages beside the editor; the model viewer renders with it (`--panel model-viewer` opens that panel at start).
- Known limits:
  the interface draws through `SDL_Renderer`, the bundled tours are not listed from inside a package, and software emulation draws about 1 to 13 frames per second (all **Unverified** at this commit: recorded in [PLATFORM_STATUS.md](PLATFORM_STATUS.md#x86_64-editor-app), no benchmark file).

## 9. Reference

### Presets

| Preset | Compiler | Generator | Host | Needs the Visual Studio environment |
|---|---|---|---|---|
| `msvc` | MSVC `cl` | Ninja Multi-Config | Windows | yes |
| `msvc-release` | build and test preset: `msvc` in Release | | Windows | yes |
| `msvc-unity`, `msvc-unity-release` | `msvc` with a unity build | Ninja Multi-Config | Windows | yes |
| `clang-cl` | `clang-cl` with the MSVC libraries | Ninja Multi-Config | Windows | yes |
| `clang` | `clang++` (GNU driver) with the MSVC libraries | Ninja Multi-Config | Windows | yes |
| `window` | MinGW-w64 GCC, ccache when found | Ninja | Windows | no |
| `zig` | `zig c++`, target `x86_64-windows-gnu` | Ninja | Windows | no |
| `linux-gcc` | GCC | Ninja | Linux, or WSL from Windows | no |
| `linux-clang` | clang | Ninja | Linux, or WSL from Windows | no |
| `android-arm64`, `android-x86_64` | Android NDK clang, native libraries only (`Tools/Android.py` builds the APK) | Ninja | any | no |
| `ohos-arm64`, `ohos-x86_64` | OpenHarmony NDK clang, cross builds | Ninja | any | no |
| `msvc-asan` | MSVC with AddressSanitizer, driven by `Tools/Sanitize.py` | Ninja Multi-Config | Windows | yes |
| `linux-clang-asan-ubsan`, `linux-clang-tsan` | clang with ASan and UBSan, or TSan, driven by `Tools/Sanitize.py` | Ninja | Linux or WSL | no |

Every preset sets `ENGINE_WARNINGS_AS_ERRORS=ON` and writes `compile_commands.json` for clangd.
Committed presets name compilers only (such as `cl`, `gcc`, `clang++`, `zig`); [Tools/Toolchains.py](../Tools/Toolchains.py) finds where each one lives.

### Where tools are found

PrismLab does not ship a compiler, the Vulkan SDK or a platform SDK.
Every program is found in this order:

1. the environment variable named in [Environment variables](#environment-variables) (the Vulkan SDK installer sets `VULKAN_SDK` for you);
2. your per-user file `CMakeUserPresets.json`, CMake's own untracked file for settings of one machine (it is in `.gitignore`);
3. `PATH`;
4. for ccache, the folder its installer uses below `%ChocolateyInstall%`; LLVM is looked for in the Visual Studio copy and `%ProgramFiles%\LLVM` before `PATH`.

To use the file, copy [CMakeUserPresets.example.json](../CMakeUserPresets.example.json) to `CMakeUserPresets.json` in the repository root, keep the lines you need, and replace each `<path to ...>` placeholder with your path.
The values sit in the `environment` of the hidden preset `prismlab-local`:

```json
"environment": {
    "VULKAN_SDK": "<path to Vulkan SDK>",
    "MINGW_ROOT": "<path to MinGW-w64>",
    "ANDROID_HOME": "<path to Android SDK>",
    "ANDROID_NDK_HOME": "<path to Android SDK>/ndk/<version>"
}
```

- The Python tools (`Check.py`, `Toolchains.py`, `CompileShaders.py`, `Android.py`) read it and hand the values to every program they start, including the tests.
  An environment variable you set yourself always wins, and a value that still starts with `<` is ignored.
- When you call `cmake` directly, export the variables or inherit `prismlab-local` in a preset of your own (the example file has one: `ohos-arm64-local`).
  CMake does not skip a `<...>` placeholder.
- The running editor reads only the environment, never the file.

Shader compilers:

- `Tools/CompileShaders.py` looks for DXC in this order: `--dxc`, `PRISMLAB_DXC`, `$VULKAN_SDK/Bin`, then `PATH`.
- The editor compiles material shaders at run time and looks for DXC through `PRISMLAB_DXC`, `$VULKAN_SDK/Bin`, then `PATH`.
  For SPIR-V without DXC, it uses the bundled glslang HLSL compiler after checking its caches.
  DXIL always needs DXC.

### Environment variables

Variables without the `PRISMLAB_` prefix belong to the platform SDKs and are shared with other projects; the `PRISMLAB_*` variables belong to this repository.
Either kind can also be set in `CMakeUserPresets.json` (see above).

| Variable | What it names | Used by | If it is missing |
|---|---|---|---|
| `VULKAN_SDK` | the Vulkan SDK folder (`Bin/dxc`, `Bin/spirv-val`, `Include/dxc`) | shader compile, `spirv-val` step, editor | shaders are skipped and GPU tests report SKIP; the editor uses glslang for SPIR-V when enabled |
| `PRISMLAB_DXC` | the `dxc` executable, when it is not under `VULKAN_SDK` | `CompileShaders.py`, editor | as above |
| `PRISMLAB_DXIL_DIR` | the folder with `dxil.dll` (Windows SDK `Redist/D3D/x64`) | editor | `%WindowsSdkDir%`, the Windows Kits root in the registry, then `%ProgramFiles(x86)%\Windows Kits\10`; without it Direct3D 12 may reject unsigned DXIL |
| `MINGW_ROOT` | the MinGW-w64 folder holding `bin/gcc.exe` | preset `window` | `gcc` on `PATH` |
| `LLVM_ROOT` | the LLVM folder holding `bin/clang++.exe` | preset `clang` | the Visual Studio copy, `%ProgramFiles%\LLVM`, `PATH` |
| `ZIG_ROOT` | the folder with `zig.exe` | preset `zig` | `zig` on `PATH` |
| `CCACHE` | `ccache.exe` | preset `window` | `PATH`, `%ChocolateyInstall%\bin`, else no ccache |
| `ANDROID_HOME` (or `ANDROID_SDK_ROOT`), `ANDROID_NDK_HOME` | the Android SDK and NDK | `android-*` presets, `Android.py` | the SDK in `.tooling/android-sdk` in the folder that holds the repository, else `%LOCALAPPDATA%\Android\Sdk`; the newest NDK under the SDK; else the preset is reported missing |
| `JAVA_HOME` | a JDK 17 or 21 | `Android.py` | `%ProgramFiles%\Eclipse Adoptium`, `%ProgramFiles%\Java`, `/usr/lib/jvm` |
| `ANDROID_AVD_HOME`, `GRADLE_USER_HOME` | emulator images, the Gradle cache | `Android.py` | `.tooling/android-avd` and `.tooling/gradle-home` in the folder that holds the repository |
| `OHOS_SDK_NATIVE` | the `native` folder of the OpenHarmony SDK | `ohos-*` presets | the newest `ohos*` folder under `.tooling` in the folder that holds the repository; else the preset is reported missing |
| `PRISMLAB_WSL_DISTRO` | a WSL distribution name | `linux-gcc`, `linux-clang` from Windows | the first distribution that has the compiler |
| `PRISMLAB_HOST_METAGEN` | a host `metagen` for cross builds | Android and OpenHarmony presets | configure stops with a message; `Toolchains.py run` and `Check.py` set it |
| `PRISMLAB_VULKAN_VALIDATION` | `1` turns on the Vulkan validation layers | editor, renderer | off |
| `PRISMLAB_REF_<NAME>` | a local reference clone of a submodule, for example `PRISMLAB_REF_SDL` | `Deps.py init` | the network (or the untracked file `deps.local.tsv`, lines `name<TAB>folder`) |

### Build options

| Option | Default | Effect |
|---|---|---|
| `PRISMLAB_BUILD_APPS` | `ON` (`OFF` in `ohos-arm64` and `ohos-x86_64`) | build the editor, the CLI and the renderer tool |
| `PRISMLAB_BUILD_TESTS` | `ON` (`OFF` in the Android and OpenHarmony presets) | build the tests, engine tests included |
| `PRISMLAB_ENABLE_GLSLANG` | `ON` | build the in-process SPIR-V fallback (Android and OpenHarmony too); needs the glslang submodule |
| `PRISMLAB_REQUIRE_DXC` | `OFF` | a missing DXC fails the shader step and the DXC tests of `prismlab_material_tests` instead of skipping them |
| `PRISMLAB_SANITIZE` | empty | `address`, `undefined`, `thread`, or a list; set by the sanitizer presets |
| `ENGINE_PROFILER` | `tracy` | `tracy`, `native` (system trace markers and zone statistics only) or `off`; OpenHarmony builds use `native` when `tracy` is asked for |
| `ENGINE_WARNINGS_AS_ERRORS` | `ON` | warnings fail the engine targets |

### Android tool options

| Option | Meaning |
|---|---|
| `--abi x86_64\|arm64-v8a` | the ABI (default `x86_64`) |
| `--avd NAME` | the emulator image (default: among those in `ANDROID_AVD_HOME` that run the ABI, the one with the fewest other ABIs) |
| `--args "..."` | `run`, `show`: the editor's command line |
| `--touch` | `run`: inject a pinch and a two-finger drag and check the app log |
| `--gpu swiftshader_indirect\|host` | `run`, `render`: the emulator's GPU mode (default `swiftshader_indirect`; `show` defaults to `host`) |
| `--backend vulkan\|sdlgpu-vulkan` | `render`: native Vulkan or SDL GPU on Vulkan |
| `--skip-build` | `render`: reuse the previous APK |
| `--size WIDTHxHEIGHT` | `run`, `show`: display size (default `1280x720`) |
| `--fullscreen` | `run`, `show`: use the native display size |
| `--rebuild` | `show`: build the APK again instead of reusing it |

### What a build produces

All programs go to `build/<preset>/bin/<config>/` (`Debug` for single-config presets).

| Program | What |
|---|---|
| `prismlab_editor` | the editor ([RUNNING.md](RUNNING.md)) |
| `prismlab_render` | the renderer on the command line: previews, model viewer, stress scene, golden checks, benchmarks ([RUNNING.md](RUNNING.md)) |
| `prismlab_cli` | MaterialX import and export, HLSL output ([RUNNING.md](RUNNING.md)) |
| `*_tests`, `*_test` | test programs run by CTest ([TESTING.md](TESTING.md)) |
| `*_bench` | benchmarks ([TESTING.md](TESTING.md)) |
| `shaders/` | DXIL and SPIR-V blobs written by `Tools/CompileShaders.py` next to the programs |

Windows programs carry an embedded `asInvoker` manifest, so they never ask for administrator rights; the check script verifies it.
The `zig` preset is the exception: it has no resource compiler, so its programs carry no manifest and the check script's `manifest` step reads `n/a`.

### Dependencies and engine modules

- The pins of the five submodules are in [deps.tsv](../deps.tsv):
  `ThirdParty/sdl`, `ThirdParty/imgui`, `ThirdParty/doctest`, `ThirdParty/mimalloc` and `ThirdParty/glslang`.
  SDL is pinned to a commit of SDL main (dedb925, 2026-10-25) on every platform, because the OpenHarmony port is on SDL main.
- The project's C++ formatter lives in `Tools/CodeFormat`; it is not a submodule.
- The engine modules (`Source/Core`, `Source/Platform`, `Source/Profile`, `Source/Jobs`, `Source/Reflect`, `Source/Undo`, `Source/Compression`, `Source/Graph`, `Source/UI`, `Source/Test`) share the `Source/` include root with the application modules and are built by the same presets.
  They never include an application header; `Tools/CheckLayers.py` and `Tools/layers.toml` enforce that.
