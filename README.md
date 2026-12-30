# PrismLab

PrismLab is a node-based material and scene editor, with its own C++20 engine and GPU-driven renderer.
You build physically based (OpenPBR) materials as node graphs and see them live on 3D models.

![Material graph with a live PBR preview](Docs/Screenshots/PBRLive.png)

## Start here

- **Try it on Windows:** download `PrismLabEditor-Win-x64.zip` from the [Releases page](https://github.com/DarkRavenStar/PrismLab/releases), unzip it and double-click `PrismLabEditor.exe`.
- **First steps:** [Getting started](Docs/GettingStarted.md) shows how to open a sample, load your own model and export a material.
- **Build it from source:** run [Setup.bat](Setup.bat) on Windows or [./Setup.sh](Setup.sh) on Ubuntu 24.04; [Building](Docs/BUILDING.md) has every step and platform.

## What it is

- A visual editor for OpenPBR material graphs.
  Graphs compile live to HLSL (as DXIL and SPIR-V), and MaterialX 1.39 `.mtlx` files import and export.
- A PBR renderer for glTF 2.0 assets.
  It runs on native Vulkan 1.3 or on SDL GPU (Direct3D 12 and Vulkan), behind one device interface.
  It has a frame graph, GPU culling with indirect drawing, image-based lighting and GPU particles.
- A data-oriented C++20 engine under both:
  caller-supplied allocators, generational handles, a work-stealing job system with lock-free queues and compile-time reflection with `Metagen`.
- A set of build, test and formatting tools in [Tools/](Tools), and the benchmarks.

## Watch it

[![PrismLab in a minute and a half](https://img.youtube.com/vi/BqUfY28Vo1M/maxresdefault.jpg)](https://www.youtube.com/watch?v=BqUfY28Vo1M)

[Docs/Videos.md](Docs/Videos.md) has all the videos: tutorials, materials built step by step and full walkthroughs.

## Download

The finished programs are on the [Releases page](https://github.com/DarkRavenStar/PrismLab/releases):

- `PrismLabEditor-Win-x64.zip`: the editor for Windows, with samples and the developer tools.
  Unzip it and double-click `PrismLabEditor.exe`; it needs nothing else installed.
- `PrismLabEditor-Linux-x64.tar.gz`: the editor for Ubuntu 24.04, with samples and the developer tools.
  Unpack it and run `./PrismLabEditor`; it needs a graphics driver with Vulkan 1.3.
- `PrismLabTools-Win-x64.zip` and `PrismLabTools-Linux-x64.tar.gz`: only the code generator, the formatter and the lint program.
- `PrismLabEditor-Android-arm64.zip`, `PrismLabEditor-Android-x64.zip` and `PrismLabEditor-OpenHarmony-x64.zip`: the editor for phones and emulators ([what has run where](Docs/PLATFORM_STATUS.md)).
  The `README.txt` in each one says how to install it.

[Docs/GettingStarted.md](Docs/GettingStarted.md) shows the first steps, and what to do when Windows warns about the unsigned program.

## Build from source

The short way:

- Get the source: choose **Code > Download ZIP** on the GitHub page and unzip it, or clone it as in step 2 below.
- Double-click [Setup.bat](Setup.bat) on Windows, or run [./Setup.sh](Setup.sh) on Ubuntu 24.04.
  It shows what is missing, asks before it installs anything, then builds the editor and starts it.

The same by hand:

1. Install the prerequisites:
   a C++20 compiler (MSVC 2022, Clang or GCC), CMake, Ninja, Git, Python 3.11 or newer and the Vulkan SDK.
   [Docs/BUILDING.md](Docs/BUILDING.md) lists the versions and what each one is for.
2. Clone the repository with its submodules.

   ```sh
   git clone --recursive https://github.com/DarkRavenStar/PrismLab.git prismlab
   cd prismlab
   ```

3. Build and start the editor.
   The easiest way is VS Code, which finds the CMake presets and has build tasks ready: open the repository folder and follow [Docs/BUILDING.md](Docs/BUILDING.md).
   On the command line, this one command fetches missing submodules, configures, builds a Debug editor and starts it (the `msvc` preset on Windows, `linux-gcc` on Linux):

   ```sh
   python -IB Tools/RunEditor.py --run
   ```

   Every other route (plain CMake, each preset, Android, OpenHarmony/HarmonyOS, clang, MinGW, zig) is in [Docs/BUILDING.md](Docs/BUILDING.md).
4. Check the build.
   This builds every target with one installed compiler, runs the tests and lists what it could not test on your machine:

   ```sh
   python -IB Tools/Check.py --fast --skip-missing
   ```

   In VS Code it is the task `prismlab: test my PC`.
   `Tools/Check.py --everything` (task `prismlab: test everything`) uses every installed compiler, the sanitizers, the Android emulator and three benchmarks, and can take hours ([Docs/TESTING.md](Docs/TESTING.md#test-everything)).

   The programs are in `Build/<PresetFolder>/Bin/<configuration>/`, for example `Build/MSVC/Bin/Debug/PrismLabEditor.exe`.
   The editor opens the small `pbr` demo material; [Docs/RUNNING.md](Docs/RUNNING.md) explains the scenes, the headless and screenshot modes and every flag.

The window draws with native Vulkan 1.3 by default.
If native Vulkan cannot start on the machine, the editor starts again on SDL's default renderer (on Android, on SDL's `gpu` renderer first).
`--renderer vulkan-native` never falls back, and `--renderer software` needs no GPU.

The fixed renderer shaders are compiled at build time with DXC, from the Vulkan SDK or from the path in `PRISMLAB_DXC`.
Live material graphs compile with DXC when it is present and with the built-in `glslang` otherwise.
The native Vulkan renderer needs a Vulkan 1.3 GPU; the SDL GPU renderer also runs on Direct3D 12 and on Vulkan 1.2 devices (run on an Android emulator).
Without DXC at build time the project still builds, but the editor draws a CPU placeholder and the GPU tests are skipped, as they are on a machine without a supported GPU.
`-DPRISMLAB_REQUIRE_DXC=ON` makes a missing DXC a build error ([Troubleshooting](Docs/TROUBLESHOOTING.md#shaders-and-the-gpu)).

## Current limits

- The renderer waits for the GPU at the end of each of its frames; only the editor's interface on the native Vulkan window keeps two frames in flight.
- There is no frame task graph, and the frame graph creates no transient buffers.
- The model viewer draws without bindless textures or multi-draw-indirect.
- The editor does not yet use the binary files or the field-level undo of the reflection module.
- Nothing has run on an OpenHarmony/HarmonyOS device, and macOS and iOS have never been built.

[Docs/ARCHITECTURE.md](Docs/ARCHITECTURE.md#status) has the full list, and [Docs/PLATFORM_STATUS.md](Docs/PLATFORM_STATUS.md) what has run where.

## Documentation

[Docs/README.md](Docs/README.md) is the index of all pages.
The main ones:

- [Getting started](Docs/GettingStarted.md): the short guide that comes with the download.
- [Videos](Docs/Videos.md): tutorials, materials built step by step and full walkthroughs.
- [Building](Docs/BUILDING.md):
  prerequisites, the VS Code route, the command line, each platform, build options.
- [Running](Docs/RUNNING.md): editor scenes, headless and screenshot modes, `PrismLabRender`, `PrismLabCLI`, profiling.
- [Shortcuts](Docs/EDITOR_FEATURES.md#keyboard-shortcuts-and-mouse-gestures):
  the keyboard shortcuts, gestures and command-palette actions of the editor.
- [Testing](Docs/TESTING.md): [Tools/Check.py](Tools/Check.py), CTest, GPU tests, golden images, sanitizers, benchmarks.
- [Troubleshooting](Docs/TROUBLESHOOTING.md): common GPU, shader and toolchain problems.
- [Architecture](Docs/ARCHITECTURE.md):
  layers, ownership, jobs, reflection, profiling and the frame graph.
- [Engine layers](Docs/ARCHITECTURE.md#a-tour-of-the-layers):
  each layer with a small example and links to its module page.
- [Tools](Docs/TOOLS.md): `Metagen`, `CodeFormat`, the cache-line audit and the check scripts.
- [Platform status](Docs/PLATFORM_STATUS.md): what has been run on which platform, and how far.
- [Learn](Docs/Learn/README.md): step-by-step guides, one part of the code each.
- [Performance](Docs/PERFORMANCE.md):
  build time, memory, frame time, draw calls and jobs on one page.
- [Benchmarks](Docs/Benchmarks/README.md): how each part was measured and which variants were compared.
- [Contributing](Docs/CONTRIBUTING.md): checks, formatting and commit guidelines.

## Showcase

FlightHelmet: outdoor image-based lighting, refractive glass and bloom.
Command: `PrismLabRender --viewer Assets/FlightHelmet_1k.glb --env Assets/Courtyard.exr --exposure 2 --env-yaw 1 --background-peak 1 --size 1280x1280 --screenshot out.png`.

![FlightHelmet outdoor PBR and glass transmission](Docs/Screenshots/RenderHeroFlightHelmetCourtyard.png)

SciFiHelmet: metallic PBR in a sunlit courtyard.
Command: `PrismLabRender --viewer Assets/SciFiHelmet_1k.glb --env Assets/Courtyard.exr --exposure 2 --env-yaw 1 --background-peak 1 --size 1280x1280 --screenshot out.png`.

![SciFiHelmet metallic PBR](Docs/Screenshots/RenderHeroSciFiHelmetCourtyard.png)

ToyCar: clearcoat paint, chrome and refractive glass.
Command: `PrismLabRender --viewer Assets/ToyCar.glb --env Assets/Courtyard.exr --exposure 2 --env-yaw 1 --background-peak 1 --size 1280x1280 --screenshot out.png`.

![ToyCar clearcoat and refractive glass](Docs/Screenshots/RenderHeroToyCarCourtyard.png)

20,000 instances with GPU culling.
Command: `PrismLabRender --scene stress --models Assets/FlightHelmet_1k.glb,Assets/SciFiHelmet_1k.glb --instances 20000 --cull gpu --env Assets/Courtyard.exr --env-yaw 5 --size 1600x900 --screenshot out.png`.
In the editor: Renderer Stress, Instances 20 000, Culling GPU, 3D (with its own primitive meshes).

![Model showcase](Docs/Screenshots/RenderShowcaseModels20000.png)

The frame graph plan.
Made with the editor: the Frame Graph tab beside the Log, here with its built-in demo frame.

![Frame graph](Docs/Screenshots/FrameGraph.png)

GPU particles.
Command: `PrismLabRender --scene stress --models Assets/FlightHelmet_1k.glb,Assets/SciFiHelmet_1k.glb --instances 3000 --cull gpu --particles 20000 --env Assets/Courtyard.exr --env-yaw 3 --frames 120 --size 1280x720 --screenshot out.png`.
In the editor: Renderer Stress, 3D, Particles.

![GPU particles](Docs/Screenshots/RenderShowcaseParticles.png)

Bundled CC0 1.0 showcase assets are in [Assets/](Assets) (`Courtyard.exr`, `Studio.exr`, `ClearCoatCarPaint.glb`, `ToyCar.glb`, `FlightHelmet_1k.glb`, `SciFiHelmet_1k.glb`).
The Model Viewer's folders start there when `PRISMLAB_MODELS` and `PRISMLAB_ENVIRONMENTS` are not set: in an empty project (File > New: Empty), pick a model and a `.exr` environment from its two lists.
Five example material graphs are in [Examples/](Examples) ([Docs/Examples/README.md](Docs/Examples/README.md)).
Six saved documents to open in the editor are in [Samples/](Samples) ([Docs/GettingStarted.md](Docs/GettingStarted.md)).

## How data flows

Materials and models take separate paths to the same GPU device.
Each step takes plain data and returns plain data, so it can be tested alone.

```mermaid
flowchart LR
    graph_edit["node graph<br/>(node, socket, link tables)"] --> ir["material IR<br/>lower, optimise"]
    ir --> hlsl["HLSL text"]
    hlsl --> blob["shader compiler<br/>DXIL or SPIR-V"]
    file["glTF file"] --> asset["model tables<br/>meshes, materials, instances"]
    asset --> draw["cull, sort,<br/>draw lists"]
    draw --> frame["frame graph<br/>passes, barriers"]
    frame --> device["Device<br/>native Vulkan or SDL GPU"]
    blob --> device
    device --> panel["offscreen texture<br/>shown in an editor panel"]
```

[Docs/RenderingWalkthrough.md](Docs/RenderingWalkthrough.md) follows one model from the file to the pixel, and [Docs/Modules/Material.md](Docs/Modules/Material.md) follows one graph edit to the new shader.

## What is in the repository

- **Node editor** ([Source/Editor](Source/Editor)):
  - A pan-and-zoom canvas, a searchable node library, a reflection-driven inspector, a branching undo tree with a History panel, a minimap and a headless `--screenshot` capture.
- **Material compiler and MaterialX** ([Source/Material](Source/Material)):
  - Compiles OpenPBR node graphs to HLSL with constant folding, common-subexpression elimination, dead-code elimination and a CPU reference interpreter.
  - Imports and exports MaterialX 1.39 `.mtlx` files (`open_pbr_surface`, `standard_surface`, `gltf_pbr`) through the official MaterialX library, in the editor and with `PrismLabCLI --import-mtlx` and `--export-mtlx`.
- **Renderer** ([Source/Render](Source/Render)):
  - Native Vulkan 1.3 and SDL GPU backends behind one device API.
  - glTF 2.0 import with alpha mask, sorted alpha blending, `KHR_texture_transform`, samplers, emissive strength, IOR, specular, clearcoat, `KHR_materials_transmission` and `KHR_materials_volume`.
  - An HDR `RGBA16F` forward pipeline with optional bloom, filmic tone mapping and parallel image-based lighting.
  - A frame graph with render, compute and transfer passes, automatic barrier planning and transient texture aliasing.
  - CPU and GPU frustum culling, two-phase Hi-Z occlusion culling, indirect drawing, GPU particles and offscreen golden-image checks.
- **Engine modules** ([Source/Core](Source/Core), [Source/Platform](Source/Platform), [Source/Profile](Source/Profile), [Source/Jobs](Source/Jobs), [Source/Reflect](Source/Reflect), [Source/Undo](Source/Undo), [Source/Compression](Source/Compression), [Source/Graph](Source/Graph), [Source/UI](Source/UI), [Source/Scene](Source/Scene)):
  - Core types, allocators, generational handles, SIMD math, the job system, reflection tables, the undo tree, the typed node graph, an MSDF immediate-mode UI canvas, and Tracy and native profiling.
- **Tools** ([Tools/](Tools)):
  - `Metagen` (the reflection code generator), `CodeFormat` (the C++ formatter), the linter, and cross-platform build, test and packaging scripts.

PrismLab follows data-oriented design.
Flat tables keep hot loops dense in cache lines, and `PrismLabCLI --cache-lines` reports struct layout and padding.
The code uses generational handles instead of raw pointers and explicit error values instead of exceptions in the core modules.
`Metagen` generates flat reflection tables at build time.
Modules sit in strict layers, and `Tools/CheckSource.py --rule layers` rejects a link to a higher layer.
[Docs/ARCHITECTURE.md](Docs/ARCHITECTURE.md) has the layer diagram, and [Docs/Style/README.md](Docs/Style/README.md) has the coding standard.

## Reference

Versions:

- CMake 3.22 or newer to build; 3.25 or newer to use [CMakePresets.json](CMakePresets.json) (`CMakeLists.txt`, `CMakePresets.json`).
- Compilers:
  MSVC 2022, clang-cl, Clang, GCC, MinGW GCC and `zig c++` on Windows; GCC and Clang on Linux; the Android NDK; the OpenHarmony/HarmonyOS SDK.

Presets in `CMakePresets.json`:

- Desktop: `window`, `msvc`, `msvc-unity`, `clang-cl`, `clang`, `zig`, `linux-gcc`, `linux-clang`.
- Sanitizers: `msvc-asan`, `linux-clang-asan-ubsan`, `linux-clang-tsan`.
- Mobile: `android-arm64`, `android-x86_64`, `ohos-arm64`, `ohos-x86_64`.
- OpenHarmony/HarmonyOS: built locally, no CI job ([Docs/PLATFORM_STATUS.md](Docs/PLATFORM_STATUS.md)).

Mobile platforms, in short (commands and limits are in [Docs/PLATFORM_STATUS.md](Docs/PLATFORM_STATUS.md)):

- Android: the editor runs on emulators.
  It also runs on a Pixel 6 Pro, where touch is tested only with simulated input.
- OpenHarmony/HarmonyOS:
  `PrismLabRender` and the editor ran on an emulator; nothing has run on a device.
- macOS and iOS: never built or run.

Build time, memory and frame times, with the hardware used, are in [Docs/PERFORMANCE.md](Docs/PERFORMANCE.md).

## Licence

MIT, see [LICENSE](LICENSE).
Third-party licences and asset credits are listed in [Docs/THIRD_PARTY_NOTICES.md](Docs/THIRD_PARTY_NOTICES.md).
