# Building PrismLab

This page lists what to install, which CMake preset builds what, and the commands for each platform.
Every build goes through a preset in [CMakePresets.json](../CMakePresets.json); the build folder is always `build/<preset>`.
[TESTING.md](TESTING.md) covers the check script that builds and tests every preset at once.

## Contents

- [Prerequisites](#prerequisites)
- [Tools you install yourself](#tools-you-install-yourself)
- [Getting the source](#getting-the-source)
- [Presets](#presets)
- [Windows](#windows)
- [Linux](#linux)
- [Android](#android)
- [OpenHarmony](#openharmony)
- [The engine modules](#the-engine-modules)
- [Build options](#build-options)
- [Environment variables](#environment-variables)
- [What a build produces](#what-a-build-produces)

## Prerequisites

Required on every platform:

| Tool | Version | Why |
|---|---|---|
| CMake | 3.25 or newer (the presets file is version 6) | configure and build; the Android SDK's CMake 3.22 is enough for the Android native build |
| Ninja | any recent | the generator of every preset; it must be on `PATH` |
| Python | 3 | the build, test and Android scripts in `Tools/` |
| A C++20 compiler | see [Presets](#presets) | |
| Git | any | the five submodules (SDL3, Dear ImGui, doctest, mimalloc, glslang; the CodeFormat formatter is vendored in `Tools/CodeFormat`) |

Needed for the GPU parts:

| Tool | Why |
|---|---|
| Vulkan SDK | DXC, the HLSL compiler that writes DXIL and SPIR-V; `spirv-val`, which the check script runs on every SPIR-V blob; the validation layers |
| A GPU with Vulkan 1.3 or Direct3D 12 | the GPU tests and the renderer; without one the GPU tests are skipped, not failed (see [TESTING.md](TESTING.md#gpu-tests)) |

Without DXC the build still succeeds: the shader step is skipped and the GPU tests report SKIP.
`Tools/compile_shaders.py` looks for DXC in this order: `--dxc`, the `PRISMLAB_DXC` environment variable, `$VULKAN_SDK/Bin`, then `PATH`.
The editor compiles material shaders at run time and looks for DXC through `PRISMLAB_DXC`, `$VULKAN_SDK/Bin`, then `PATH`; no install folder is searched. For SPIR-V, when DXC is absent, it uses the bundled glslang HLSL compiler after checking the packaged, memory and disk caches. DXIL still needs DXC.
When DXC is needed but missing, the editor reports the variable to set; [Tools you install yourself](#tools-you-install-yourself) lists them all.

Optional:

| Tool | Used by |
|---|---|
| Visual Studio 2022 with the "Desktop development with C++" workload, or the Build Tools for Visual Studio 2022 | presets `msvc`, `clang-cl`, `clang` |
| LLVM (clang, clang-cl, clang-format) | presets `clang-cl` and `clang`; the format check |
| MinGW-w64 GCC and ccache | preset `window` |
| zig | preset `zig` |
| WSL with a Linux distribution that has `g++` or `clang++`, `cmake` and `ninja` | presets `linux-gcc` and `linux-clang` when building from Windows |
| Android SDK, NDK and JDK 17 or 21 | presets `android-arm64`, `android-x86_64` and `Tools/android.py` |
| OpenHarmony SDK (its `native` folder) | preset `ohos-arm64` |
| Node.js and npm | the VS Code extension and its unit tests |
| Tracy profiler | looking at a `--profile` run (the client is built in by default) |

`python -I Tools/toolchains.py list` prints the eleven compiler presets with `found`, or `MISSING` and the reason.
Run it first on a new machine.

## Tools you install yourself

PrismLab does not ship a compiler, the Vulkan SDK or a platform SDK, and no path to one is written in the repository.
Your folders differ from ours, so every program is found the same way, in this order:

1. the environment variable named below (the Vulkan SDK installer sets `VULKAN_SDK` for you);
2. your per-user file `CMakeUserPresets.json`, CMake's own untracked file for settings that belong to one PC (it is in `.gitignore`);
3. `PATH`;
4. for ccache, the folder its installer uses below `%ChocolateyInstall%`; LLVM is looked for in the Visual Studio copy and `%ProgramFiles%\LLVM` before `PATH`.

To use the file, copy [CMakeUserPresets.example.json](../CMakeUserPresets.example.json) to `CMakeUserPresets.json` in the repository root and keep the lines you need.
The values sit in the `environment` of the hidden preset `prismlab-local`.
The Python tools (`check.py`, `toolchains.py`, `compile_shaders.py`, `android.py`) read it and hand the values to every program they start, including the tests; an environment variable you set yourself always wins.
When you call `cmake` directly, export the variables or inherit `prismlab-local` in a preset of your own (the example file has one: `ohos-arm64-local`).
The running editor reads only the environment, never the file and never a drive path.

The example file holds `<path to ...>` placeholders; replace each one you keep with your own path (the Python tools ignore a value that still starts with `<`, CMake does not).
The `environment` block looks like this, with each placeholder replaced by a path on your machine:

```json
"environment": {
    "VULKAN_SDK": "<path to Vulkan SDK>",
    "MINGW_ROOT": "<path to MinGW-w64>",
    "ANDROID_HOME": "<path to Android SDK>",
    "ANDROID_NDK_HOME": "<path to Android SDK>/ndk/<version>"
}
```

| Variable | Program | Used by | If it is missing |
|---|---|---|---|
| `VULKAN_SDK` | Vulkan SDK folder (holds `Bin/dxc`, `Bin/spirv-val`, `Include/dxc`) | shader compile, `spirv-val` step, editor | shaders are skipped, GPU tests report SKIP; the editor uses glslang for SPIR-V when enabled; DXIL needs DXC |
| `PRISMLAB_DXC` | the `dxc` executable itself, when it is not under `VULKAN_SDK` | `compile_shaders.py`, editor | as above |
| `PRISMLAB_DXIL_DIR` | folder with `dxil.dll` (Windows SDK `Redist/D3D/x64`) | editor | `%WindowsSdkDir%`, then the Windows Kits root in the registry, then `%ProgramFiles(x86)%\Windows Kits\10`; without it Direct3D 12 may reject unsigned DXIL |
| `MINGW_ROOT` | MinGW-w64 folder holding `bin/gcc.exe` | preset `window` | `gcc` on `PATH`; `toolchains.py list` says "MinGW-w64 gcc not found (set MINGW_ROOT ...)" |
| `LLVM_ROOT` | LLVM folder holding `bin/clang++.exe` | preset `clang` | the Visual Studio copy, `%ProgramFiles%\LLVM`, `PATH` |
| `ZIG_ROOT` | folder with `zig.exe` | preset `zig` | `zig` on `PATH` |
| `CCACHE` | `ccache.exe` | preset `window` | `PATH`, `%ChocolateyInstall%\bin`, else no ccache |
| `ANDROID_HOME` (or `ANDROID_SDK_ROOT`), `ANDROID_NDK_HOME` | Android SDK and NDK | `android-*` presets, `android.py` | the SDK in `%LOCALAPPDATA%\Android\Sdk`; the newest NDK under the SDK; else the preset is reported missing |
| `JAVA_HOME` | JDK 17 or 21 | `android.py` | `%ProgramFiles%\Eclipse Adoptium`, `%ProgramFiles%\Java`, `/usr/lib/jvm` |
| `OHOS_SDK_NATIVE` | the `native` folder of the OpenHarmony SDK | preset `ohos-arm64` | the preset is reported missing |
| `PRISMLAB_WSL_DISTRO` | name of a WSL distribution | `linux-gcc`, `linux-clang` | the first distribution that has the compiler |

`python -I Tools/toolchains.py list` shows which presets found their tools and where, or the variable to set.

### Building with zig (Windows target)

We do not usually compile with zig.
The `zig` preset (`Cmake/Toolchain/zig.cmake`) targets `x86_64-windows-gnu`, a Windows build with the zig clang compiler and no Visual Studio or MinGW install. For Linux use the `linux-gcc` or `linux-clang` presets (in WSL, a container or a Linux machine). To use it: install zig, set `ZIG_ROOT` (or put `zig` on `PATH`), then follow the commands under [zig](#zig) in the Windows section.

## Getting the source

Replace `<repository URL>` with the repository address before running these commands.

```powershell
git clone --recursive <repository URL> prismlab
cd prismlab
python -I Tools/deps.py status
```

`deps.py status` prints one line per dependency, ending in `ok`, `ok (dirty)`, `MISSING (run init)` or `DIFFERENT <commit> != pin <commit>`; the last two make it exit 1.
In a clone made without `--recursive`, run `git submodule update --init` or `python -I Tools/deps.py init`.
The pins of all five external submodules are listed in [deps.tsv](../deps.tsv): `ThirdParty/sdl`, `ThirdParty/imgui`, `ThirdParty/doctest`, `ThirdParty/mimalloc`, and `ThirdParty/glslang`.
SDL is pinned to a commit of SDL main (dedb925, 2026-10-25) for every platform, because the OpenHarmony port is on SDL main.
Unverified: that the latest SDL release lacks that port.

The project's C++ formatter lives directly in `Tools/CodeFormat` (no separate submodule required).

`deps.py init` can copy the objects from local reference clones instead of the network.
Name them in the untracked file `deps.local.tsv` (lines `name<TAB>folder`) or in the environment variable `PRISMLAB_REF_<NAME>`, for example `PRISMLAB_REF_SDL`.

To build and start the editor in one step, press F5 in VS Code, run the Zed task `Run Editor`, or run:

```powershell
python -I Tools/run_editor.py --release --run
```

It fetches missing submodules and configures the preset first (Windows: `msvc`; Linux: `linux-gcc`).

## Presets

| Preset | Compiler | Generator | Host | Runs here |
|---|---|---|---|---|
| `window` | MinGW-w64 GCC, ccache when found | Ninja | Windows | yes |
| `msvc` | MSVC `cl` | Ninja Multi-Config | Windows, inside the Visual Studio environment | yes |
| `msvc-release` | build and test preset: `msvc` in Release | | Windows | yes |
| `msvc-unity` | `msvc` with `CMAKE_UNITY_BUILD=ON` (unity build); its Release build and test preset is `msvc-unity-release` | Ninja Multi-Config | Windows, inside the Visual Studio environment | yes |
| `clang-cl` | `clang-cl` with the MSVC libraries | Ninja Multi-Config | Windows, inside the Visual Studio environment | yes |
| `clang` | `clang++` (GNU driver) with the MSVC libraries | Ninja Multi-Config | Windows, inside the Visual Studio environment | yes |
| `zig` | `zig c++` | Ninja | Windows | yes |
| `linux-gcc` | GCC | Ninja | Linux, or WSL from Windows | yes |
| `linux-clang` | clang | Ninja | Linux, or WSL from Windows | yes |
| `android-arm64`, `android-x86_64` | Android NDK clang | Ninja | any | no: native libraries only; `Tools/android.py` builds the APK |
| `ohos-arm64`, `ohos-x86_64` | OpenHarmony NDK clang | Ninja | any | no: cross builds |
| `msvc-asan` | MSVC with AddressSanitizer | Ninja Multi-Config | Windows | driven by `Tools/sanitize.py` |
| `linux-clang-asan-ubsan`, `linux-clang-tsan` | clang with ASan and UBSan, or TSan | Ninja | Linux or WSL | driven by `Tools/sanitize.py` |

Every preset sets `ENGINE_WARNINGS_AS_ERRORS=ON` and writes `compile_commands.json` for clangd.
Single-config presets build `Debug`; the multi-config presets take `--config` and default to `Debug` in their build and test presets.

Committed presets name compilers only (`cl`, `gcc`, `clang++`, `zig`).
Where each compiler lives is found by [Tools/toolchains.py](../Tools/toolchains.py): an environment variable first, then `PATH` and the usual install folders (for LLVM the install folders come before `PATH`).
`python -I Tools/toolchains.py run <preset> -- <command>` runs any command inside a preset's environment (the Visual Studio environment, the MinGW `PATH`, or WSL).

## Windows

### MSVC (the reference compiler)

From a Visual Studio developer prompt:

```powershell
cmake --preset msvc
cmake --build --preset msvc
ctest --preset msvc
build/msvc/bin/Debug/prismlab_editor.exe
```

From any other shell, put `Tools\vsdev.cmd` in front of each command: it loads the Visual Studio environment and then runs the command (`Tools\vsdev.cmd cmake --preset msvc`).
Run on its own, `Tools\vsdev.cmd` only checks that `cl.exe` is reachable; it cannot change the environment of a PowerShell or bash session.

Release: `cmake --build --preset msvc-release` and `ctest --preset msvc-release`; the programs land in `build/msvc/bin/Release`.

Without a developer prompt, let the toolchain script set up the environment:

```powershell
python -I Tools/toolchains.py run msvc -- cmake --preset msvc
python -I Tools/toolchains.py run msvc -- cmake --build --preset msvc
python -I Tools/toolchains.py run msvc -- ctest --preset msvc
```

`toolchains.py run` prints the command's output only when it ends; for live output of a long build use `Tools\vsdev.cmd <command>`.
The first MSVC-family build pins the Visual Studio installation it found in `build/vs-install.txt`, so one build folder never mixes two compiler versions.

### clang-cl and clang

The same commands with `clang-cl` or `clang` in place of `msvc`.
Both need the Visual Studio environment for the Windows libraries.
`clang` also needs LLVM's `clang++`; set `LLVM_ROOT` when it is not on `PATH` or in `%ProgramFiles%\LLVM`.

### MinGW GCC (`window`)

```powershell
python -I Tools/toolchains.py run window -- cmake --preset window
python -I Tools/toolchains.py run window -- cmake --build --preset window
python -I Tools/toolchains.py run window -- ctest --preset window
build/window/bin/Debug/prismlab_editor.exe
```

`window` is the default compiler of `Tools/check.py` on Windows.
Set `MINGW_ROOT` to the folder that holds `bin/gcc.exe` when it is not found; ccache is used when `CCACHE` names it or it is on `PATH`.

### zig

```powershell
python -I Tools/toolchains.py run zig -- cmake --preset zig
python -I Tools/toolchains.py run zig -- cmake --build --preset zig
```

Set `ZIG_ROOT` to the folder with `zig.exe` when it is not on `PATH`.
We do not usually compile with zig, but anyone can use this preset (target `x86_64-windows-gnu`) to build on Windows without Visual Studio or MinGW.
zig builds the libraries, the tests and the editor; its programs carry no Windows manifest, because zig has no resource compiler.

## Linux

Install a compiler, CMake, Ninja and the libraries SDL3 needs.
On Ubuntu or Debian:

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
From Windows, the same presets build inside WSL: `python -I Tools/check.py --compilers linux-gcc` or `python -I Tools/toolchains.py run linux-gcc -- <command>`.
The script takes the first WSL distribution that has the compiler, `cmake` and `ninja`; `PRISMLAB_WSL_DISTRO` picks one.

## Android

Install the Android SDK, the NDK and a JDK 17 or 21.
`Tools/android.py` finds them through `ANDROID_HOME` (or `ANDROID_SDK_ROOT`), `ANDROID_NDK_HOME` (else the newest NDK under the SDK) and `JAVA_HOME`.

```powershell
python -I Tools/android.py doctor                      # what was found and what is missing
python -I Tools/android.py build --abi arm64-v8a       # the APK
python -I Tools/android.py run --abi x86_64            # build, start the emulator headless, install, launch, read logcat
python -I Tools/android.py render --abi x86_64         # prismlab_render as a render-only APK: caps and the golden checks on the device
python -I Tools/android.py show                        # build once, start the emulator with a window and leave the editor running
python -I Tools/android.py stop                        # end that emulator
```

| Option | Meaning |
|---|---|
| `--abi x86_64\|arm64-v8a` | the ABI (default `x86_64`) |
| `--avd NAME` | the emulator image (default: among those in `ANDROID_AVD_HOME` that run the ABI, the one with the fewest other ABIs; create one with the SDK's `avdmanager` or Android Studio) |
| `--args "..."` | `run`, `show`: the editor's command line |
| `--touch` | `run`: inject a pinch and a two-finger drag and check the app log |
| `--gpu swiftshader_indirect\|host` | `render`: the emulator's GPU mode |
| `--backend vulkan\|sdlgpu-vulkan` | `render`: native Vulkan or SDL GPU on Vulkan |
| `--skip-build` | `render`: reuse the previous APK |
| `--size WIDTHxHEIGHT` | `run`, `show`: display size (default `1280x720`) |
| `--fullscreen` | `run`, `show`: reset the display size override and use the native display size |
| `--rebuild` | `show`: build the APK again instead of reusing the built one |

The `host` command only generates the Gradle project in `build/android-host/<abi>`.
The baseline is minSdk 29 (Android 10) and Vulkan 1.1.
`--abi arm64-v8a` runs on the emulator when an image translates arm64, such as the API 36 x86_64 image with Google APIs.
The Gradle build runs offline from the cache in `GRADLE_USER_HOME`.
The presets `android-arm64` and `android-x86_64` build only the native libraries; `python -I Tools/check.py --compilers android-arm64` runs them.
[The Android module page](Modules/Android.md) describes the project template, and [PLATFORM_STATUS.md](PLATFORM_STATUS.md) what has run where.

Reflection code is generated at build time by `metagen`, which must run on the build machine.
A cross build therefore builds a host `metagen` first (`python -I Tools/toolchains.py host-metagen`, output in `build/host-tools`) and passes it to CMake through `PRISMLAB_HOST_METAGEN`.
`toolchains.py run` and `check.py` do this for you; a plain `cmake --preset android-arm64` without that variable stops at configure with a message that says so.

## OpenHarmony

Set `OHOS_SDK_NATIVE` to the `native` folder of the OpenHarmony SDK (the folder that holds `build/cmake/ohos.toolchain.cmake`).
ABI packaging: `Tools/ohos.py` resolves `arm64-v8a` (`aarch64-linux-ohos`, `entry/libs/arm64-v8a`) and `x86_64` (`x86_64-linux-ohos`, `entry/libs/x86_64`) from `CMakeCache.txt` or `--abi` (unit-tested in `Tools/test_ohos.py`).
The emulator launcher script remains `qemu-system-x86_64`.

```powershell
python -I Tools/check.py --compilers ohos
```

That builds the core libraries and checks that the generated node catalogue is in the material library.
The preset keeps the apps off.
To build the renderer tool as well:

```powershell
python -I Tools/toolchains.py run ohos-arm64 -- cmake --preset ohos-arm64 -B build/ohos-apps -DPRISMLAB_BUILD_APPS=ON
python -I Tools/toolchains.py run ohos-arm64 -- cmake --build build/ohos-apps --target prismlab_render
```

## The engine modules

The engine modules (`Source/Core`, `Source/Platform`, `Source/Profile`, `Source/Jobs`, `Source/Reflect`, `Source/Undo`, `Source/Compression`, `Source/Graph`, `Source/UI`, `Source/Test`) share the `Source/` include root with the application modules and are built by the same presets as everything else.
They never include a header from the application modules; `Tools/check_layers.py` and `Tools/layers.toml` enforce the layering.

## Build options

| Option | Default | Effect |
|---|---|---|
| `PRISMLAB_BUILD_APPS` | `ON` (`OFF` in `ohos-arm64` and `ohos-x86_64`) | build the editor, the CLI and the renderer tool |
| `PRISMLAB_BUILD_TESTS` | `ON` (`OFF` in the Android and OpenHarmony presets) | build the tests (engine tests included) |
| `PRISMLAB_ENABLE_GLSLANG` | `ON` | build the in-process SPIR-V fallback (including Android and OpenHarmony); requires the glslang submodule |
| `PRISMLAB_REQUIRE_DXC` | `OFF` | a missing DXC fails the shader step instead of skipping it, and fails the DXC tests of `prismlab_material_tests` |
| `PRISMLAB_SANITIZE` | empty | `address`, `undefined`, `thread`, or a list; set by the sanitizer presets |
| `ENGINE_PROFILER` | `tracy` | `tracy`, `native` (system trace markers and zone statistics only) or `off` |
| `ENGINE_WARNINGS_AS_ERRORS` | `ON` | warnings fail the engine targets |


## Environment variables

Variables follow two conventions so PrismLab never pollutes global OS settings:

- **Global SDK variables** (standard industry variables set by SDK installers, shared across projects):
  - `VULKAN_SDK`: Vulkan SDK root (DXC and `spirv-val`)
  - `ANDROID_HOME`, `ANDROID_SDK_ROOT`, `ANDROID_NDK_HOME`, `JAVA_HOME`, `ANDROID_AVD_HOME`, `GRADLE_USER_HOME`: Android SDK, NDK, JDK, emulator images, and Gradle cache
  - `OHOS_SDK_NATIVE`: OpenHarmony SDK `native` folder
- **PrismLab-scoped variables** (prefixed `PRISMLAB_*`, optional per-repo overrides):
  - `PRISMLAB_DXC`: explicit path to `dxc`
  - `PRISMLAB_DXIL_DIR`: folder containing `dxil.dll` (otherwise discovered from Windows Kits)
  - `PRISMLAB_WSL_DISTRO`: WSL distribution for Linux presets
  - `PRISMLAB_HOST_METAGEN`: host `metagen` binary for cross-compilation presets
  - `PRISMLAB_VULKAN_VALIDATION`: `1` enables Vulkan validation layers
  - `PRISMLAB_REF_<NAME>`: local reference clone of a submodule dependency
- **Optional toolchain roots** (read by `Tools/toolchains.py` when not on `PATH`):
  - `MINGW_ROOT`, `LLVM_ROOT`, `ZIG_ROOT`, `CCACHE`

All of these can be set locally per checkout in a gitignored `CMakeUserPresets.json` without modifying global system environment variables.

> **Headless Windows Ninja note:** If you invoke Ninja presets (`msvc`, `clang-cl`, `clang`) from a non-Developer PowerShell, `Tools\vsdev.cmd <command>` loads `vcvars64.bat` for that single command. Standard `cmake -B build` (Visual Studio generator) and IDE presets do not need it.

## What a build produces

All programs go to `build/<preset>/bin/<config>/` (`Debug` for single-config presets).

| Program | What |
|---|---|
| `prismlab_editor` | the editor ([RUNNING.md](RUNNING.md#the-editor)) |
| `prismlab_render` | the renderer on the command line: previews, model viewer, stress scene, golden checks, benchmarks ([RUNNING.md](RUNNING.md#prismlab_render)) |
| `prismlab_cli` | MaterialX import and export, HLSL output ([RUNNING.md](RUNNING.md#prismlab_cli)) |
| `*_tests`, `*_test` | test programs run by CTest ([TESTING.md](TESTING.md)) |
| `*_bench` | benchmarks ([TESTING.md](TESTING.md#benchmarks)) |
| `shaders/` | DXIL and SPIR-V blobs written by `Tools/compile_shaders.py` next to the programs |

Windows programs carry an embedded `asInvoker` manifest, so they never ask for administrator rights; the check script verifies it.
The `zig` preset is the exception: it has no resource compiler, so its programs carry no manifest and the check script's `manifest` step reads `n/a`.

## OpenHarmony x86_64 on an emulator

The `ohos-x86_64` preset builds `prismlab_render` for an x86_64 OpenHarmony system
(configure with `-DPRISMLAB_BUILD_APPS=ON`).
It has run on the Oniro 7.0 QEMU emulator, which ships no Vulkan driver, so SwiftShader was built with the OpenHarmony NDK
and loaded directly:

- copy the program, `libc++_shared.so` from the NDK, the compiled shaders and the golden images to the guest, folders as whole folders;
- set `SDL_VULKAN_LIBRARY` to `libvk_swiftshader.so`, `SDL_VIDEO_DRIVER=offscreen`,
  and add the program's folder, `/system/lib64/ndk` and `/system/lib64/platformsdk` to `LD_LIBRARY_PATH`;
- pass absolute paths: SDL opens a relative path as an application resource, which a plain program does not have,
  and stops at an assertion prompt (`SDL_ASSERT=abort` and a closed standard input keep it from waiting).

One command does this: it starts the emulator without a window (or uses a running one), copies the files, runs the capability
report and three golden checks, and pulls the rendered images into `<build folder>/ohos-images`:

```
python -I Tools/ohos.py run --build <build folder> --shaders <shaders folder of a desktop build>
```

The settings it needs (emulator launcher, SwiftShader library) are listed at the top of `Tools/ohos.py`.

### The editor as an app

Build the editor as the app's native library (the preset also needs `-DPRISMLAB_BUILD_APPS=ON`), then pack, sign, install and
start it with one command:

```
cmake --preset ohos-x86_64 -B build/ohos-x86_64-app -DPRISMLAB_BUILD_APPS=ON -DPRISMLAB_OHOS_APP=ON
cmake --build build/ohos-x86_64-app --target prismlab_editor
python -I Tools/ohos.py app --build build/ohos-x86_64-app --shaders <shaders folder of a desktop build> --instance 1 --keep-running
```

It uses SDL's OpenHarmony project template with DevEco Studio's `hvigor`, and saves the guest's screen beside the package.
The desktop editor starts at 1280x720; pass `--size WIDTHxHEIGHT` to choose another size or `--fullscreen` for a borderless display-sized window. These options cannot be combined. Screenshot runs retain their own default size.

For `ohos.py app`, `--size WIDTHxHEIGHT` sets the resolution of a newly started emulator (default `1280x720`); `--fullscreen` omits the resolution override and uses the emulator default. An already running emulator retains its existing display configuration. The two options cannot be combined.

The packages have to be signed; the signer is a script you provide (`PRISMLAB_OHOS_SIGNER`, see the header of `Tools/ohos.py`).
Touch reaches the editor as SDL delivers it.
When the system offers no Vulkan device, the app uses the SwiftShader driver named by `PRISMLAB_OHOS_SWIFTSHADER`, which `app`
packages beside the editor; the model viewer renders with it (`--panel model-viewer` opens that panel at start).

Known limits: the interface draws through `SDL_Renderer`, the bundled tours are not listed from inside a package, and software emulation draws about 1 to 2 frames per second.
