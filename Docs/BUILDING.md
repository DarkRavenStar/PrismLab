# Building PrismLab

PrismLab builds on Windows and Linux, and cross-builds for Android and OpenHarmony/HarmonyOS.
The short way is one script: get the source ([section 2](#2-get-the-source), or **Code > Download ZIP** on the GitHub page), then double-click [Setup.bat](../Setup.bat) on Windows, or run [./Setup.sh](../Setup.sh) on Ubuntu 24.04.
It shows which programs are missing, asks before it installs them (with `winget` or `apt-get`), then builds the editor and starts it.
`Setup.bat --check` or `./Setup.sh --check` only looks.
It does not install the Android and OpenHarmony/HarmonyOS SDKs, and on Linux not the Vulkan SDK.
Ubuntu 22.04 needs a newer Python and CMake first; other systems with `apt-get` are untested.

By hand, install the prerequisites, get the source, then build with VS Code or from the command line.
The check script, which builds and tests several presets in one run, is in [TESTING.md](TESTING.md).

## Contents

- [1. Prerequisites](#1-prerequisites)
- [2. Get the source](#2-get-the-source)
- [3. The easiest way: VS Code](#3-the-easiest-way-vs-code)
- [4. The command line way](#4-the-command-line-way)
- [5. Windows](#5-windows)
- [6. Linux](#6-linux)
- [7. Android](#7-android)
- [8. OpenHarmony/HarmonyOS](#8-openharmonyharmonyos)
- [9. Reference](#9-reference)
- [10. Editor setup: VS Code and Zed](#10-editor-setup-vs-code-and-zed)

## 1. Prerequisites

Every platform needs:

- CMake 3.25 or newer, because the presets file is version 6.
  The Android SDK's CMake 3.22 is enough for the Android native build.
- Ninja, on `PATH`.
  Every preset in the root [CMakePresets.json](../CMakePresets.json) uses it; the separate tool projects under [Tools/](../Tools) have their own presets.
- Python 3.11 or newer, for the build, test and Android scripts in `Tools/`.
- Git, for the five submodules: SDL3, Dear ImGui, doctest, mimalloc and glslang.
- A C++20 compiler.
  Which one depends on your platform; see [Presets](#presets).

On Windows, install one of these compilers.
If you only want one, take Visual Studio and use the `msvc` preset.
F5 and Ctrl+Shift+B in VS Code use `msvc`.
[Tools/Check.py](../Tools/Check.py) defaults to `window` (MinGW-w64); `Tools/Check.py --fast --skip-missing` takes a compiler that is installed.

- Visual Studio 2022 with the "Desktop development with C++" workload, or the Build Tools for Visual Studio 2022.
  This is the reference compiler (`msvc`), and `clang-cl` and `clang` use its libraries.
- MinGW-w64 GCC (preset `window`), optionally with ccache.
- zig (preset `zig`), if you want no Visual Studio or MinGW at all.

For the GPU parts:

- The Vulkan SDK.
  It brings DXC, the shader compiler that writes DXIL and SPIR-V, `spirv-val`, and the validation layers.
- A GPU with Vulkan 1.3 (the native Vulkan renderer), or with Direct3D 12 or Vulkan 1.2 (the SDL GPU renderer).
  Without a suitable one, the GPU tests are skipped, not failed (see [TESTING.md](TESTING.md#gpu-tests)).

Without DXC a desktop build still succeeds, but the shaders are skipped: the editor draws a CPU placeholder and the GPU tests report SKIP.
A passing build and `ctest` then say nothing about the GPU.
The Android APK build fails without DXC.
CMake prints a warning at configure time, and `Tools/Check.py` lists the skipped GPU tests with the reason.
`-DPRISMLAB_REQUIRE_DXC=ON` (default `OFF`) turns the skip into a failure of the shader step and of the DXC tests of `PrismLabMaterialTests`; `Tools/Check.py --require dxc` sets it.

Optional:

- VS Code with the recommended extensions (clangd, CMake Tools, C/C++); VS Code offers them when you open the folder.
- LLVM (clang, clang-cl, clang-format), for the presets `clang-cl` and `clang` and the format check.
- ruff (`python -m pip install ruff`), for the Python checks: the task `prismlab: ruff (check and format --check)` and `Tools/Check.py`.
- WSL with a Linux distribution that has `g++` or `clang++`, `cmake` and `ninja`, to build the Linux presets from Windows.
- The Android SDK, NDK and JDK 17 or 21, for Android.
- The OpenHarmony/HarmonyOS SDK (its `native` folder), for OpenHarmony/HarmonyOS.
- Node.js and npm, for the VS Code extension and its unit tests; `Tools/Check.py --compilers all` needs them.
- The Tracy profiler, to look at a `--profile` run (the client is built in by default).

On a new machine, run this first; it prints `found` for each main toolchain, or `MISSING` and the reason:

```powershell
python -I Tools/Toolchains.py list
```

PrismLab writes no install path into the repository:
each tool is found through an environment variable, then `PATH` and the usual install folders.
[Where tools are found](#where-tools-are-found) explains the order and how to point PrismLab at a tool it cannot find.

## 2. Get the source

```powershell
git clone --recursive https://github.com/DarkRavenStar/PrismLab.git prismlab
cd prismlab
python -I Tools/Deps.py status
```

`Deps.py status` prints one line per dependency, ending in `ok`, `ok (dirty)`, `MISSING (run init)` or `DIFFERENT <commit> != pin <commit>`; the last two make it exit 1.
If you cloned without `--recursive`, run `python -I Tools/Deps.py init` (or `git submodule update --init`).
The same `Deps.py init` fills a ZIP download, which holds no submodules; it needs git on `PATH`.

Recommended: also download the tools archive of the release you check out, and unpack its programs (the formatter, the lint program and metagen) into `Tools/Bin`.
Formatting and linting then start without compiling those programs first; [the built tools](TOOLS.md#toolsbin-the-built-tools) has the steps.
A normal build, which includes the tests, still compiles metagen.

## 3. The easiest way: VS Code

1. Install the prerequisites above, including the Visual Studio C++ workload on Windows.
2. Open the `prismlab` folder in VS Code and install the recommended extensions when it asks.
3. Run the task `prismlab: toolchains` (Terminal > Run Task) to see which compilers were found.
4. Press F5.
   On Windows this runs the launch configuration `msvc: editor (Debug)`: it fetches missing submodules, configures and builds the `msvc` preset, then starts the editor in the debugger.
   On Linux, install gdb (`sudo apt-get install gdb`) and pick `linux-gcc: editor (gdb)` once in *Run and Debug*; F5 then starts it.

You do not need a Visual Studio developer prompt.
The `msvc`, `clang-cl` and `window` tasks run their commands through [Tools/Toolchains.py](../Tools/Toolchains.py), directly or through [Tools/RunEditor.py](../Tools/RunEditor.py).
`Toolchains.py` finds Visual Studio with `vswhere` and loads its environment for that one command, so F5 works from a plain VS Code window.

Other useful entries:

- Launch configurations: `msvc: editor (Release)`, `clang-cl: editor (Debug)`, and `window: editor (gdb)` for the MinGW build (needs `gdb` on `PATH`).
- Tasks, for example `msvc: test`, `msvc: build (release)` and `prismlab: lint`.
- Code completion:
  clangd reads `compile_commands.json` at the repository root; the first build through `Tools/RunEditor.py` (every `msvc`, `clang-cl`, `window` and `linux-gcc` build task and F5) writes it, a later build writes it again when a CMake file is newer, and so does the task `prismlab: generate compile_commands.json`.

On Linux, or without VS Code, the same one-step build and start is:

```powershell
python -I Tools/RunEditor.py --run
```

It fetches missing submodules, configures and builds (Windows: `msvc`; Linux: `linux-gcc`), then starts the editor.
Add `--release` for the Release build (Windows), or `--preset clang-cl`, `--preset window` (Windows) or `--preset linux-clang` (Linux) for another compiler.
In Zed, the task `Run Editor` runs `Tools/RunEditor.py --release --run`, so on Windows it builds and starts the Release editor.

The full editor setup (every extension, task and debug configuration, the formatter extension, and Zed) is in [Editor setup](#10-editor-setup-vs-code-and-zed).

## 4. The command line way

Every build goes through a preset in [CMakePresets.json](../CMakePresets.json).
The build folder is `Build/<PresetFolder>` unless you pass `-B`; the folder is the preset's name in PascalCase, so `msvc` builds in `Build/MSVC` and `linux-gcc` in `Build/LinuxGCC`.
For a configure preset (see [Presets](#presets)) the three steps are:

```powershell
cmake --preset <preset>
cmake --build --preset <preset>
ctest --preset <preset>
```

The programs land in `Build/<PresetFolder>/Bin/<config>/`, for example `Build/MSVC/Bin/Debug/PrismLabEditor.exe`.
Multi-config presets (`msvc`, `clang-cl`, `clang`) build `Debug` by default and take `--config Release`; `msvc-release` is a ready Release preset.
Single-config presets always build `Debug`.

Some names are only build and test presets, not configure presets:

- `msvc-release`: configure `msvc`, then `cmake --build --preset msvc-release` and `ctest --preset msvc-release`.
- `msvc-unity-release`:
  configure `msvc-unity`, then build and test with `msvc-unity-release` (`msvc-unity` itself has a build preset but no test preset).

The sanitizer presets (`msvc-asan`, `linux-clang-asan-ubsan`, `linux-clang-tsan`) are ordinary configure, build and test presets, driven by [Tools/Sanitize.py](../Tools/Sanitize.py).
The Android and OpenHarmony/HarmonyOS presets have configure and build presets but no test preset.

### When Windows needs the Visual Studio environment

The presets `msvc`, `msvc-unity`, `msvc-asan`, `clang-cl` and `clang` use the Ninja Multi-Config generator.
Ninja only runs the commands CMake wrote; it does not look for Visual Studio.
So the compiler (`cl.exe`), the linker, the resource compiler and the Windows SDK headers and libraries must already be in the environment (`PATH`, `INCLUDE`, `LIB`).
Visual Studio's `vcvars64.bat` sets those variables; a "developer prompt" is just a shell where it already ran.
`clang-cl` and `clang` need it too, because they compile against the Visual Studio and Windows SDK libraries.

The presets `window` (MinGW), `zig`, and the Linux, Android and OpenHarmony/HarmonyOS presets do not need it.

Any one of these provides it:

- `python -I Tools/Toolchains.py run <preset> -- <command>` loads the environment for that one command.
  `<preset>` is a toolchain name that `Toolchains.py list` shows; for `msvc-unity` use `msvc` (`python -I Tools/Toolchains.py run msvc -- cmake --preset msvc-unity`).
- `Tools\VSDev.cmd <command>` does the same for the Visual Studio presets.
- A developer prompt ("x64 Native Tools Command Prompt for VS 2022"), where you type the plain commands.

The first MSVC-family build records the Visual Studio installation it found in `Build/VSInstall.txt`, so one build folder never mixes two compiler versions.

## 5. Windows

### MSVC, the reference compiler

```powershell
python -I Tools/Toolchains.py run msvc -- cmake --preset msvc
python -I Tools/Toolchains.py run msvc -- cmake --build --preset msvc
python -I Tools/Toolchains.py run msvc -- ctest --preset msvc
Build/MSVC/Bin/Debug/PrismLabEditor.exe
```

For Release, use the presets `msvc-release` for build and test; the programs land in `Build/MSVC/Bin/Release`.
`msvc-unity` is the same compiler with a unity build (`CMAKE_UNITY_BUILD=ON`); its Release build and test preset is `msvc-unity-release`.

### clang-cl and clang

The same commands with `clang-cl` or `clang` in place of `msvc`.
`clang` uses LLVM's `clang++`; set `LLVM_ROOT` when it is neither in the Visual Studio copy, nor in `%ProgramFiles%\LLVM`, nor on `PATH`.

### MinGW GCC (`window`)

```powershell
python -I Tools/Toolchains.py run window -- cmake --preset window
python -I Tools/Toolchains.py run window -- cmake --build --preset window
python -I Tools/Toolchains.py run window -- ctest --preset window
Build/Window/Bin/Debug/PrismLabEditor.exe
```

`window` is the default compiler of [Tools/Check.py](../Tools/Check.py) on Windows.
Set `MINGW_ROOT` to the folder that holds `bin/gcc.exe` when it is not found.
ccache is used when `CCACHE` names it or it is on `PATH`.

### zig

```powershell
python -I Tools/Toolchains.py run zig -- cmake --preset zig
python -I Tools/Toolchains.py run zig -- cmake --build --preset zig
```

The `zig` preset ([Cmake/Toolchain/Zig.cmake](../Cmake/Toolchain/Zig.cmake)) targets `x86_64-windows-gnu`:
a Windows build with zig's clang and no Visual Studio or MinGW install.
Set `ZIG_ROOT` to the folder with `zig.exe` when it is not on `PATH`.
It builds the libraries, the tests and the editor.
Its programs carry no Windows manifest, because zig has no resource compiler.
`python -I Tools/Check.py --compilers all` leaves `zig` out; run it by name with `--compilers zig`.

#### zig stub libraries

`mincore.lib`, `libmincore.a` and `libmincore.dll.a` (in [Cmake/Toolchain/ZigStubLibs](../Cmake/Toolchain/ZigStubLibs)) are empty `ar` archives made for this repository; they contain no code from any other project.
Each is 72 bytes: the archive signature `!<arch>\n` followed by one empty symbol-table member (name `/`, size 4: a symbol count of 0).

##### Why they exist

SDL3 (main) asks the linker for the Windows import library `mincore`.
Zig's bundled MinGW does not ship it, and every function SDL calls from it also resolves from `kernel32`, so an empty library of that name is enough to link.
[Cmake/Toolchain/Zig.cmake](../Cmake/Toolchain/Zig.cmake) puts this folder on the library path (`-L`) for the zig toolchain only; no other toolchain reads it.

##### Regenerate

From [Cmake/Toolchain/ZigStubLibs](../Cmake/Toolchain/ZigStubLibs), this produces the same bytes.
The six header fields are the archive member header: name, date, user, group, mode, size.

```
python -I -c "
f = lambda s, n: s.ljust(n).encode()
d = b'!<arch>\n' + f('/', 16) + f('0', 12) + f('0', 6) + f('0', 6) + f('0', 8) + f('4', 10) + b'\x60\n' + bytes(4)
[open(n, 'wb').write(d) for n in ('mincore.lib', 'libmincore.a', 'libmincore.dll.a')]"
```

Check the result with `zig build-exe` on a program that links SDL3 for `x86_64-windows-gnu`.

## 6. Linux

On Ubuntu or Debian, install a compiler, CMake, Ninja and the libraries SDL3 needs, then build:

```bash
sudo apt-get install build-essential git python3 ninja-build cmake clang libx11-dev libxext-dev libxrandr-dev libxcursor-dev libxi-dev libxss-dev \
    libxfixes-dev libwayland-dev libxkbcommon-dev libegl1-mesa-dev libgl1-mesa-dev libasound2-dev libpulse-dev \
    libdrm-dev libgbm-dev libudev-dev
cmake --preset linux-gcc
cmake --build --preset linux-gcc
ctest --preset linux-gcc
./Build/LinuxGCC/Bin/Debug/PrismLabEditor --scene pbr
```

Use `linux-clang` for clang.

- The presets need CMake 3.25.
  Ubuntu 22.04 packages 3.22, which cannot read this version of the presets file; there, install a newer one, for example from [Kitware's package repository](https://apt.kitware.com/).
- These pages write `python`.
  Where only `python3` exists, type `python3`, or install the package `python-is-python3`.

From Windows, the same presets build inside WSL:

```powershell
python -I Tools/Check.py --compilers linux-gcc
python -I Tools/Toolchains.py run linux-gcc -- <command>
```

The script takes the first WSL distribution that has the compiler, `cmake` and `ninja`; `PRISMLAB_WSL_DISTRO` names the one it tries first.

## 7. Android

1. Install the Android SDK, the NDK and a JDK 17 or 21.
   For step 3 the emulator needs a virtual device: create one in the Device Manager of Android Studio with an x86_64 system image of Android 10 or newer.
   `doctor` lists it under `avds`.
2. Check what was found:

   ```powershell
   python -I Tools/Android.py doctor
   ```

3. Build, install and start on an emulator (started headless):

   ```powershell
   python -I Tools/Android.py run --abi x86_64
   ```

[Tools/Android.py](../Tools/Android.py) finds the tools through `ANDROID_HOME` (or `ANDROID_SDK_ROOT`), `ANDROID_NDK_HOME` (else the newest NDK under the SDK) and `JAVA_HOME`.
Its other commands:

- `build --abi arm64-v8a`: build the APK only.
- `render --abi x86_64`:
  `PrismLabRender` as a render-only APK, running the capability report and the golden checks on the device.
- `show`:
  build once, start the emulator with a window and leave the editor running; `stop` ends that emulator.
- `host`: only generate the Gradle project in `Build/AndroidHost/<abi>`.

The main options are in [the Android options table](#android-tool-options).

Good to know:

- The baseline is minSdk 29 (Android 10).
  Native Vulkan needs a Vulkan 1.3 device; a phone below that draws with SDL's GPU renderer.
- `--abi arm64-v8a` runs on the emulator when the image translates arm64, such as the API 36 x86_64 image with Google APIs.
- The first Gradle build on a machine needs the network; once the cache in `GRADLE_USER_HOME` holds the Android plugin, Gradle runs offline.
- The presets `android-arm64` and `android-x86_64` build the native targets, including the editor's shared library, but no APK; `python -I Tools/Check.py --compilers android-arm64` runs the arm64 one.
- [The Android module page](Modules/Android.md) describes the project template, and [PLATFORM_STATUS.md](PLATFORM_STATUS.md) what has run where.

### Why a cross build needs a host metagen

Reflection code is generated at build time by `Metagen`, which must run on the build machine.
A cross build therefore builds a host `Metagen` first (`python -I Tools/Toolchains.py host-metagen`, built in `Build/HostTools` and copied to `Tools/Bin`) and passes it to CMake through `PRISMLAB_HOST_METAGEN`.
`Toolchains.py run` and `Check.py` do this for you.
A plain `cmake --preset android-arm64` without that variable stops at configure with a message that says so, unless `Tools/Bin` holds a host `Metagen` built from the sources of this checkout.

## 8. OpenHarmony/HarmonyOS

Set `OHOS_SDK_NATIVE` to the `native` folder of the OpenHarmony/HarmonyOS SDK (the folder that holds `build/cmake/ohos.toolchain.cmake`), then:

```powershell
python -I Tools/Check.py --compilers ohos
```

That builds the core libraries and checks that the generated node catalogue is in the material library.
The preset keeps the apps off.
To build the renderer tool as well:

```powershell
python -I Tools/Toolchains.py run ohos-arm64 -- cmake --preset ohos-arm64 -B Build/OHOSApps -DPRISMLAB_BUILD_APPS=ON
python -I Tools/Toolchains.py run ohos-arm64 -- cmake --build Build/OHOSApps --target PrismLabRender
```

[Tools/OHOS.py](../Tools/OHOS.py) picks the ABI from `CMakeCache.txt` or `--abi`: `arm64-v8a` (`aarch64-linux-ohos`, `entry/libs/arm64-v8a`) or `x86_64` (`x86_64-linux-ohos`, `entry/libs/x86_64`).

### Running on the x86_64 emulator

The `ohos-x86_64` preset builds `PrismLabRender` for an x86_64 OpenHarmony/HarmonyOS system (configure with `-DPRISMLAB_BUILD_APPS=ON`).
It has run on the Oniro 7.0 QEMU emulator, which ships no Vulkan driver, so SwiftShader built with the OpenHarmony/HarmonyOS NDK is loaded directly.
One command starts the emulator without a window (or uses a running one), copies the files, runs the capability report and three golden checks, and pulls the rendered images into `<build folder>/ohos-images`:

```powershell
python -I Tools/OHOS.py run --build <build folder> --shaders <shaders folder of a desktop build>
```

The settings it needs (the emulator launcher, the SwiftShader library) are listed at the top of [Tools/OHOS.py](../Tools/OHOS.py).
The command:

- copies the program, `libc++_shared.so` from the NDK, the compiled shaders and the golden images to the guest;
- sets `SDL_VULKAN_LIBRARY` to `libvk_swiftshader.so` and `SDL_VIDEO_DRIVER=offscreen`, and adds the program's folder, `/system/lib64/ndk` and `/system/lib64/platformsdk` to `LD_LIBRARY_PATH`;
- passes absolute paths, because SDL opens a relative path as an application resource, which a plain program does not have.

### The editor as an app

Build the editor as the app's native library, then pack, sign, install and start it with one command:

```powershell
python -I Tools/Toolchains.py run ohos-x86_64 -- cmake --preset ohos-x86_64 -B Build/OHOSX86_64App -DPRISMLAB_BUILD_APPS=ON -DPRISMLAB_OHOS_APP=ON
python -I Tools/Toolchains.py run ohos-x86_64 -- cmake --build Build/OHOSX86_64App --target PrismLabEditor
python -I Tools/OHOS.py app --build Build/OHOSX86_64App --shaders <shaders folder of a desktop build> --instance 1 --keep-running
```

- It uses SDL's OpenHarmony/HarmonyOS project template with DevEco Studio's `hvigor` (`PRISMLAB_DEVECO` names the DevEco Studio folder), and saves the guest's screen beside the package.
- `--size WIDTHxHEIGHT` sets the resolution of a newly started emulator (default `1280x720`); `--fullscreen` keeps the emulator's own size.
  The two cannot be combined, and an emulator that is already running keeps its display.
- The packages must be signed; the signer is a script you provide (`PRISMLAB_OHOS_SIGNER`, see the header of [Tools/OHOS.py](../Tools/OHOS.py)).
- When the system offers no Vulkan device, the app uses the SwiftShader driver named by `PRISMLAB_OHOS_SWIFTSHADER`, which `app` packages beside the editor; the model viewer renders with it (`--panel model-viewer` opens that panel at start).
- Known limits:
  the interface draws through `SDL_Renderer`, the bundled tours are not listed from inside a package, and software emulation draws slowly ([PLATFORM_STATUS.md](PLATFORM_STATUS.md#openharmonyharmonyos)).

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
| `android-arm64`, `android-x86_64` | Android NDK clang, native targets only ([Tools/Android.py](../Tools/Android.py) builds the APK) | Ninja | any | no |
| `ohos-arm64`, `ohos-x86_64` | OpenHarmony/HarmonyOS NDK clang, cross builds | Ninja | any | no |
| `msvc-asan` | MSVC with AddressSanitizer, driven by [Tools/Sanitize.py](../Tools/Sanitize.py) | Ninja Multi-Config | Windows | yes |
| `linux-clang-asan-ubsan`, `linux-clang-tsan` | clang with ASan and UBSan, or TSan, driven by `Tools/Sanitize.py` | Ninja | Linux or WSL | no |

Every preset sets `ENGINE_WARNINGS_AS_ERRORS=ON` and writes `compile_commands.json` for clangd.
Committed presets name compilers only (such as `cl`, `gcc`, `clang++`, `zig`); [Tools/Toolchains.py](../Tools/Toolchains.py) finds where each one lives.

### Where tools are found

PrismLab does not ship a compiler, the Vulkan SDK or a platform SDK.
Every program is found in this order:

1. the environment variable named in [Environment variables](#environment-variables) (the Vulkan SDK installer sets `VULKAN_SDK` for you);
2. your per-user file `CMakeUserPresets.json`, CMake's own untracked file for settings of one machine (it is in [.gitignore](../.gitignore));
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

- [Tools/CompileShaders.py](../Tools/CompileShaders.py) looks for DXC in this order: `--dxc`, `PRISMLAB_DXC`, `$VULKAN_SDK/Bin`, then `PATH`.
- The editor compiles material shaders at run time and looks for DXC through `PRISMLAB_DXC`, `$VULKAN_SDK/Bin`, then `PATH`.
  For SPIR-V without DXC, or with one built without SPIR-V such as the Windows SDK's, it uses the bundled glslang HLSL compiler after checking its caches.
  DXIL always needs DXC.

### Environment variables

#### Platform SDK and tool variables

These names belong to the platform SDKs and tools and are shared with other projects.

| Variable | What it names | Used by | If it is missing |
|---|---|---|---|
| `VULKAN_SDK` | the Vulkan SDK folder (`Bin/dxc`, `Bin/spirv-val`, `Include/dxc`) | shader compile, `spirv-val` step, editor | DXC is looked for in `PRISMLAB_DXC` and on `PATH`; without it shaders are skipped, GPU tests report SKIP and the editor uses glslang for SPIR-V when enabled |
| `MINGW_ROOT` | the MinGW-w64 folder holding `bin/gcc.exe` | preset `window` | `gcc` on `PATH` |
| `LLVM_ROOT` | the LLVM folder holding `bin/clang++.exe` | preset `clang` | the Visual Studio copy, `%ProgramFiles%\LLVM`, `PATH` |
| `ZIG_ROOT` | the folder with `zig.exe` | preset `zig` | `zig` on `PATH` |
| `CCACHE` | `ccache.exe` | preset `window` | `PATH`, `%ChocolateyInstall%\bin`, else no ccache |
| `ANDROID_HOME` (or `ANDROID_SDK_ROOT`), `ANDROID_NDK_HOME` | the Android SDK and NDK | `android-*` presets, `Android.py` | the SDK in a `.tooling/android-sdk` folder next to the checkout, if there is one, else `%LOCALAPPDATA%\Android\Sdk`; the newest NDK under the SDK; else the preset is reported missing |
| `JAVA_HOME` | a JDK 17 or 21 | `Android.py` | `%ProgramFiles%\Eclipse Adoptium`, `%ProgramFiles%\Java`, `/usr/lib/jvm` |
| `ANDROID_AVD_HOME`, `GRADLE_USER_HOME` | emulator images, the Gradle cache | `Android.py` | `.tooling/android-avd` and `.tooling/gradle-home` next to the checkout, if there are any, else `~/.android/avd` and `~/.gradle` |
| `OHOS_SDK_NATIVE` | the `native` folder of the OpenHarmony/HarmonyOS SDK | `ohos-*` presets | the newest `ohos*` folder under a `.tooling` folder next to the checkout, if there is one; else the preset is reported missing |

#### `PRISMLAB_*` project variables

| Variable | What it names | Used by | If it is missing |
|---|---|---|---|
| `PRISMLAB_DXC` | the `dxc` executable, when it is not under `VULKAN_SDK` | `CompileShaders.py`, editor | as above |
| `PRISMLAB_DXIL_DIR` | the folder with `dxil.dll` (Windows SDK `Redist/D3D/x64`) | editor | `%WindowsSdkDir%`, the Windows Kits root in the registry, then `%ProgramFiles(x86)%\Windows Kits\10`; without it Direct3D 12 may reject unsigned DXIL |
| `PRISMLAB_WSL_DISTRO` | a WSL distribution name | `linux-gcc`, `linux-clang` from Windows | the first distribution that has the compiler |
| `PRISMLAB_HOST_METAGEN` | a host `Metagen` for cross builds | Android and OpenHarmony/HarmonyOS presets | without engine tests a `Tools/Bin/Metagen` that fits the checkout is used; else configure stops with a message; `Toolchains.py run` and `Check.py` set it |
| `PRISMLAB_VULKAN_VALIDATION` | `1` turns on the Vulkan validation layers | editor, renderer | off |
| `PRISMLAB_REF_<NAME>` | a local reference clone of a submodule, for example `PRISMLAB_REF_SDL` | `Deps.py init` | the network (or the untracked file `Deps.local.tsv`, lines `name<TAB>folder`) |
| `PRISMLAB_OHOS_EMULATOR` | the OpenHarmony/HarmonyOS emulator's launcher script (Oniro's `run.sh`) | [Tools/OHOS.py](../Tools/OHOS.py) | the command stops and names the variable |
| `PRISMLAB_QEMU_DIR` | the folder with `qemu-system-x86_64` | `Tools/OHOS.py` | `PATH` |
| `PRISMLAB_BASH` | the `bash` that runs the launcher | `Tools/OHOS.py` | the `bash` the tool finds |
| `PRISMLAB_DEVECO` | the DevEco Studio folder (`hvigor`, node, Java) | `Tools/OHOS.py app` | the command stops and names the variable |
| `PRISMLAB_OHOS_SIGNER` | a Python script that signs the OpenHarmony/HarmonyOS package, run as `<script> sign --hap <unsigned> --bundle <name> --out <signed>` | `Tools/OHOS.py app` | the command stops and names the variable |
| `PRISMLAB_OHOS_SWIFTSHADER` | a SwiftShader Vulkan library built with the OpenHarmony/HarmonyOS NDK, packaged or copied as `libvk_swiftshader.so` | `Tools/OHOS.py` | `run` stops and names the variable; `app` leaves the library out |

#### Values for `CMakeUserPresets.json`

[CMakeUserPresets.example.json](../CMakeUserPresets.example.json) offers the variables below; [Where tools are found](#where-tools-are-found) describes the file.

- the SDK and tool variables: `VULKAN_SDK`, `MINGW_ROOT`, `LLVM_ROOT`, `ZIG_ROOT`, `CCACHE`, `ANDROID_HOME`, `ANDROID_NDK_HOME`, `JAVA_HOME`, `OHOS_SDK_NATIVE`;
- the project variables: `PRISMLAB_DXC`, `PRISMLAB_DXIL_DIR`, `PRISMLAB_WSL_DISTRO`.

### Build options

| Option | Default | Effect |
|---|---|---|
| `PRISMLAB_BUILD_APPS` | `ON` (`OFF` in `ohos-arm64` and `ohos-x86_64`) | build the editor, the CLI and the renderer tool |
| `PRISMLAB_BUILD_TESTS` | `ON` (`OFF` in the Android and OpenHarmony/HarmonyOS presets) | build the tests, engine tests included; with `OFF`, a [metagen in `Tools/Bin`](TOOLS.md#toolsbin-the-built-tools) that fits the checkout is used instead of building one |
| `PRISMLAB_ENABLE_GLSLANG` | `ON` | build the in-process SPIR-V fallback (Android and OpenHarmony/HarmonyOS too); needs the glslang submodule |
| `PRISMLAB_REQUIRE_DXC` | `OFF` | a missing DXC fails the shader step and the DXC tests of `PrismLabMaterialTests` instead of skipping them |
| `PRISMLAB_SANITIZE` | empty | `address`, `undefined`, `thread`, or a list; set by the sanitizer presets |
| `ENGINE_PROFILER` | `tracy` | `tracy`, `native` (system trace markers and zone statistics only) or `off`; OpenHarmony/HarmonyOS builds use `native` when `tracy` is asked for |
| `ENGINE_WARNINGS_AS_ERRORS` | `ON` | warnings fail the engine targets |

### Android tool options

| Option | Meaning |
|---|---|
| `--abi x86_64\|arm64-v8a` | the ABI (default `x86_64`) |
| `--avd NAME` | the emulator image (default: among those in `ANDROID_AVD_HOME` that run the ABI, the one with the fewest other ABIs) |
| `--args "..."` | `run`, `show`: the editor's command line |
| `--touch` | `run`: inject a pinch and a two-finger drag and check the app log |
| `--gpu swiftshader_indirect\|host` | `run`, `render`: the emulator's GPU mode (default `swiftshader_indirect`, but `host` on an API 29 image, which freezes with the software GPU; `show` defaults to `host`) |
| `--backend vulkan\|sdlgpu-vulkan` | `render`: native Vulkan or SDL GPU on Vulkan |
| `--skip-build` | `render`: reuse the previous APK |
| `--size WIDTHxHEIGHT` | `run`, `show`: display size (default `1280x720`) |
| `--fullscreen` | `run`, `show`: use the native display size |
| `--rebuild` | `show`: build the APK again instead of reusing it |
| `--offline`, `--online` | Gradle uses its cache only, or fetches what it lacks (default: offline when the cache holds the Android plugin) |

### What a build produces

All programs go to `Build/<PresetFolder>/Bin/<config>/` (`Debug` for single-config presets).

| Program | What |
|---|---|
| `PrismLabEditor` | the editor ([RUNNING.md](RUNNING.md)) |
| `PrismLabRender` | the renderer on the command line: previews, model viewer, stress scene, golden checks, benchmarks ([RUNNING.md](RUNNING.md)) |
| `PrismLabCLI` | MaterialX import and export, HLSL output ([RUNNING.md](RUNNING.md)) |
| `*Tests`, `*Test` | test programs run by CTest ([TESTING.md](TESTING.md)) |
| `*Bench` | benchmarks ([TESTING.md](TESTING.md)) |
| `Shaders/` | DXIL and SPIR-V blobs written by [Tools/CompileShaders.py](../Tools/CompileShaders.py) next to the programs |

Windows programs carry an embedded `asInvoker` manifest, so they never ask for administrator rights; the check script verifies it.
Only the programs of the `zig` preset carry none; there the `manifest` step reads `n/a`.

### Dependencies and engine modules

- The pins of the five submodules are in [Deps.tsv](../Deps.tsv):
  [ThirdParty/sdl](../ThirdParty/sdl), [ThirdParty/imgui](../ThirdParty/imgui), [ThirdParty/doctest](../ThirdParty/doctest), [ThirdParty/mimalloc](../ThirdParty/mimalloc) and [ThirdParty/glslang](../ThirdParty/glslang).
  SDL is pinned to a commit of SDL main (dedb925) on every platform, because the OpenHarmony/HarmonyOS port is on SDL main.
- The project's C++ formatter lives in [Tools/CodeFormat](../Tools/CodeFormat); it is not a submodule.
- The engine modules ([Source/Core](../Source/Core), [Source/Platform](../Source/Platform), [Source/Profile](../Source/Profile), [Source/Jobs](../Source/Jobs), [Source/Reflect](../Source/Reflect), [Source/Undo](../Source/Undo), [Source/Compression](../Source/Compression), [Source/Graph](../Source/Graph), [Source/UI](../Source/UI), [Source/Test](../Source/Test)) share the [Source/](../Source) include root with the application modules and are built by the same presets.
  They never include an application header; `Tools/CheckSource.py --rule layers` and [Tools/Layers.toml](../Tools/Layers.toml) enforce that.

## 10. Editor setup: VS Code and Zed

The repository carries project settings for VS Code and Zed, with tasks to build, run, test, format and debug PrismLab.
They hold no machine-specific paths, because the Python tools find compilers, SDKs and Visual Studio at run time.

### What both editors share

- Completion, hover, go to definition and diagnostics come from clangd, which reads `compile_commands.json` at the repository root through [.clangd](../.clangd).
  Run the task `prismlab: generate compile_commands.json` once after cloning; it needs no build, and fetches the submodules first when they are missing.
  After a pull or a change that adds source files the list is too old: a build, or opening the folder in VS Code, writes it again when a CMake file is newer.
- Every build task calls [Tools/RunEditor.py](../Tools/RunEditor.py) or [Tools/Toolchains.py](../Tools/Toolchains.py), the same commands as in the sections above.
  You do not need a Visual Studio developer prompt.
- The repository style is [.clang-format](../.clang-format) followed by [.codeformat](../.codeformat); [Tools/Format.py](../Tools/Format.py) runs both, the same way [Tools/Check.py](../Tools/Check.py) checks them.
  See [TOOLS.md](TOOLS.md) for the formatter itself.

### VS Code

#### First open

1. Open the repository folder (*File > Open Folder*) and trust it when VS Code asks.
   If VS Code asks whether to allow automatic tasks in this folder, click **Allow**.
   This allows them in every folder you trust.
   It lets the task `prismlab: ensure compile_commands.json` write the file clangd needs as soon as the folder opens.
   If you dismiss or disallow it, nothing breaks, because the first build writes the same file.
   To change the choice later, run **Tasks: Manage Automatic Tasks** from the Command Palette.
2. Install the recommended extensions.
   VS Code shows a prompt to install the list in [.vscode/extensions.json](../.vscode/extensions.json) the first time the folder opens; it never installs them by itself.
   If you dismissed the prompt, run the task `prismlab: install recommended extensions` (*Terminal > Run Task*), or open the Extensions view and search `@recommended`.
   - **clangd** (`llvm-vs-code-extensions.vscode-clangd`): completion, hover and diagnostics.
   - **C/C++** (`ms-vscode.cpptools`):
     the debuggers (`cppvsdbg` for Visual Studio builds, `cppdbg` with gdb for MinGW and Linux builds).
     Its own IntelliSense is turned off in [.vscode/settings.json](../.vscode/settings.json) so it does not fight clangd.
   - **CMake Tools** (`ms-vscode.cmake-tools`):
     the CMake presets in the status bar.
     Configure on open is off; the tasks configure when they need to.
   - **HLSL Tools** (`TimGJones.hlsltools`): highlighting and navigation in the `.hlsl` shaders.
3. Install the formatter extension.
   It is not on the Marketplace: it is built from [Tools/CodeFormat/VSCode](../Tools/CodeFormat/VSCode).
   Run the task `prismlab: build and install the formatter extension` (needs Node.js and npm).
   It runs `npm ci`, packages `Tools/CodeFormat/VSCode/Dist/codeformat-cpp.vsix` and installs it with `code --install-extension`.
   Until it is installed, saving a C++ file does not format it; use the task `prismlab: format active file` instead.
4. If you did not click **Allow** in step 1, run the task `prismlab: generate compile_commands.json`, or just build: the first build writes it too.

#### Build, run and debug

- **F5** starts `msvc: editor (Debug)`:
  it builds the `msvc` preset through [Tools/RunEditor.py](../Tools/RunEditor.py) and starts the editor in the Visual Studio debugger.
- The other launch configurations, in the *Run and Debug* list:
  - `msvc: editor (Release)`, `msvc: tests (cppvsdbg)`, `msvc: cli --version (cppvsdbg)`;
  - `clang-cl: editor (Debug)`;
  - `window: editor (gdb)`, `window: editor --smoke (gdb)`, `window: tests (gdb)` for the MinGW build (needs `gdb` on `PATH`, or `miDebuggerPath` in your user settings);
  - `linux-gcc: editor (gdb)`, `linux-gcc: tests (gdb)` on Linux (needs `gdb`: `sudo apt-get install gdb`).
- **Ctrl+Shift+B** runs the default build task, `msvc: build`, which builds what F5 starts on Windows; *Tasks: Run Test Task* runs `msvc: test`.
- Every build task and every launch configuration fetches missing submodules and configures first, so each works on a fresh clone.
- On Linux, `msvc: build` builds the `linux-gcc` preset (`Tools/RunEditor.py` picks it).
  The other `msvc`, `clang-cl` and `window` tasks and launch configurations are Windows only; the `linux-gcc` ones are Linux only.
  The build tasks and the two `compile_commands.json` tasks call `python3` on Linux; the other tasks call `python`, which Ubuntu has after `sudo apt-get install python-is-python3`.
- On Windows the tasks run in the default terminal of VS Code: Command Prompt, PowerShell and Git Bash all work.
- The tasks, by group (*Terminal > Run Task*):
  - Setup: `prismlab: deps init`, `prismlab: toolchains`, `prismlab: generate compile_commands.json`, `prismlab: install recommended extensions`, `prismlab: build and install the formatter extension`.
  - Windows, Visual Studio: `msvc: configure`, `msvc: build`, `msvc: build (release)`, `msvc: test`, `msvc: test (release)`, `clang-cl: build`.
  - Windows, MinGW-w64: `window: configure`, `window: build`, `window: test`, `window: run editor`.
  - Linux: `linux-gcc: build`, `linux-gcc: test`.
  - Checks: `prismlab: check (window)`, `prismlab: check (all compilers)`, `prismlab: lint`.
  - Formatting: `prismlab: format active file`, `prismlab: format all (check)`, `prismlab: format all`.
  - Android: `android: doctor`, `android: build (x86_64)`, `android: build (arm64-v8a)`, `android: run headless`, `android: render checks`, `android: show emulator`, `android: stop emulator`.

#### The files

- [.vscode/settings.json](../.vscode/settings.json):
  clangd on, C/C++ IntelliSense off, the formatter, tabs, and the folders search and file watching skip.
- [.vscode/tasks.json](../.vscode/tasks.json): the tasks above.
- [.vscode/launch.json](../.vscode/launch.json): the debug configurations above.
- [.vscode/extensions.json](../.vscode/extensions.json): the recommended extensions.
- [.vscode/c_cpp_properties.json](../.vscode/c_cpp_properties.json): language standards for the C/C++ extension's navigation.

Put machine-specific values (a gdb path, a different clangd) in your user settings, not in these files.

### Zed

#### First open

1. Open the repository folder.
   Zed reads [.zed/settings.json](../.zed/settings.json), [.zed/tasks.json](../.zed/tasks.json) and [.zed/debug.json](../.zed/debug.json).
2. C and C++ support, with clangd, is built into Zed.
   The settings ask Zed to install the `hlsl` extension (`auto_install_extensions`); if it does not appear, install **HLSL** from the extensions page (`zed: extensions`).
3. Run the task `prismlab: generate compile_commands.json` (`task: spawn`).

#### Build, run and debug

- `task: spawn`, then `Run Editor`:
  builds and starts the editor through `Tools/RunEditor.py --release --run` (Release with the Windows `msvc` preset, Debug on Linux).
- The other tasks:
  - Setup: `prismlab: deps init`, `prismlab: toolchains`, `prismlab: generate compile_commands.json`.
  - Windows, Visual Studio: `prismlab: configure (msvc)`, `prismlab: build (msvc-release)`, `prismlab: run tests (msvc-release)`.
  - Windows, MinGW-w64: `window: configure`, `window: build`, `window: test`.
  - Checks: `prismlab: check (fast)`, `prismlab: check (all compilers)`, `prismlab: lint`.
  - Formatting: `prismlab: format current file`, `prismlab: format all (check)`.
  - Android: `android: doctor`, `android: build (arm64-v8a)`, `android: run headless`.
- Debugging (`debugger: start`):
  [.zed/debug.json](../.zed/debug.json) has `window: editor (gdb)` and `window: tests (gdb)`, which build the MinGW tree first and debug it with Zed's GDB adapter.
  Zed documents no adapter for the Visual Studio debugger, so debug `msvc` and `clang-cl` builds in VS Code or Visual Studio.

#### Formatting in Zed

Saving a C++ file formats it with `Tools/Bin/CodeFormat` in its stdin mode, which runs clang-format first and then codeformat, the pipeline of [Tools/Format.py](../Tools/Format.py).
The program comes from the [tools archive](TOOLS.md#toolsbin-the-built-tools) of a release, or it is built the first time `Tools/Format.py` or [Tools/Check.py](../Tools/Check.py) formats or checks files; until then Zed reports that it cannot start the formatter, and the task `prismlab: format current file` does the same job.
Run `prismlab: format all (check)` before you commit.

### Visual Studio

Visual Studio can open the folder as a CMake project (*File > Open > Folder*) and reads [CMakePresets.json](../CMakePresets.json).
The repository keeps no Visual Studio-specific settings; VS Code and Zed are the supported editors.

### Check your setup

For each editor:

- [ ] Open the repository folder; clangd shows it indexing, with no "compile_commands.json not found".
- [ ] Open [Source/UI/Theme.cpp](../Source/UI/Theme.cpp):
      hover shows a type, go to definition on a `core::` name opens its header, a deliberate typo shows a diagnostic.
- [ ] Run configure, build, test, lint and the format check from the task list; each ends with exit code 0.
- [ ] Format the current file on a messy copy of a `.cpp` file: it changes the file; on a clean file it changes nothing.
- [ ] `.hlsl` files are highlighted.

### Editor troubleshooting

- **Every `#include` is an error in clangd:**
  `compile_commands.json` is missing or stale.
  Run `prismlab: generate compile_commands.json`.
- **Two sets of squiggles or two completion lists:**
  the C/C++ extension's IntelliSense is on.
  The workspace turns it off (`"C_Cpp.intelliSenseEngine": "disabled"`); check that your user settings do not turn it back on.
- **Saving does not format C++ in VS Code:** the formatter extension is not installed; run `prismlab: build and install the formatter extension`.
- **F5 or a build task fails before compiling:**
  run `python -IB Tools/Toolchains.py list` in a terminal to see which compilers were found, then see [TROUBLESHOOTING.md](TROUBLESHOOTING.md).
