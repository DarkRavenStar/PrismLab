# PrismLab

PrismLab is a node-based material and scene editor.
Use it to build physically based (OpenPBR) materials as node graphs, see them live on 3D models, and learn how a data-oriented C++20 engine and a GPU-driven renderer fit together.
This page is for anyone who wants to know what the project is and how to start it.

![Material graph with a live PBR preview](Docs/Screenshots/pbr_live.png)

## What it is

- A visual editor for OpenPBR material graphs.
  Graphs compile live to HLSL (as DXIL and SPIR-V), and MaterialX 1.39 `.mtlx` files import and export.
- A PBR renderer for glTF 2.0 assets.
  It runs on native Vulkan 1.3 or on SDL GPU (Direct3D 12 and Vulkan), behind one device interface.
  It has a frame graph, GPU culling with indirect drawing, image-based lighting and GPU particles.
- A data-oriented C++20 engine under both:
  caller-supplied allocators, generational handles, a lock-free work-stealing job system and compile-time reflection with `Metagen`.
- A set of build, test and formatting tools in `Tools/`, and benchmarks you can repeat.

## How data flows

Two paths meet at one device interface.
Each step reads plain tables and writes plain tables, so a step can be tested on its own.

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

## Quick start

1. Install the prerequisites:
   a C++20 compiler (MSVC 2022, Clang or GCC), CMake, Ninja, Git, Python 3.11 or newer and the Vulkan SDK.
   [Docs/BUILDING.md](Docs/BUILDING.md) lists the versions and what each one is for.
2. Clone the repository with its submodules.
   Use the clone address of this repository in place of `<repository URL>`:

   ```sh
   git clone --recursive <repository URL> prismlab
   cd prismlab
   ```

3. Build and start the editor.
   The easiest way is VS Code, which finds the CMake presets and has build tasks ready: open the repository folder and follow [Docs/BUILDING.md](Docs/BUILDING.md).
   On the command line, this one command fetches missing submodules, configures, builds a Debug editor and starts it (the `msvc` preset on Windows, `linux-gcc` on Linux):

   ```sh
   python -IB Tools/RunEditor.py --run
   ```

   Every other route (plain CMake, each preset, Android, OpenHarmony, clang, MinGW, zig) is in [Docs/BUILDING.md](Docs/BUILDING.md).
4. Check the build.
   This builds every target and runs the tests (`linux-gcc` in place of `msvc` on Linux; [Docs/TESTING.md](Docs/TESTING.md)):

   ```sh
   python -IB Tools/Check.py --compilers msvc
   ```

   The programs are in `build/<preset>/bin/<configuration>/`, for example `build/msvc/bin/Debug/prismlab_editor.exe`.
   The editor opens the small `pbr` demo material; [Docs/RUNNING.md](Docs/RUNNING.md) explains the scenes, the headless and screenshot modes and every flag.

The window draws with native Vulkan 1.3 by default.
If native Vulkan cannot start on the machine, the editor starts again on SDL's default renderer (on Android, on SDL's `gpu` renderer first).
`--renderer vulkan-native` never falls back, and `--renderer software` needs no GPU.

The fixed renderer shaders are compiled at build time with DXC, from the Vulkan SDK or from the path in `PRISMLAB_DXC`.
Live material graphs compile with DXC when it is present and with the built-in `glslang` otherwise.
The native Vulkan renderer needs a Vulkan 1.3 GPU; the SDL GPU renderer also runs on Direct3D 12 and on Vulkan 1.2 devices (checked on an Android emulator).
Without a supported GPU the GPU tests are skipped.
Without DXC (the Vulkan SDK) at build time the shaders are not compiled, the editor draws a CPU placeholder and the GPU tests are skipped, so a plain configure, build and `ctest` that passes proves nothing about the GPU.
CMake warns about a missing DXC at configure time, `Tools/Check.py` reports the skipped GPU tests as SKIP with the reason, and `-DPRISMLAB_REQUIRE_DXC=ON` turns the skipped shader step into a build failure.
[Docs/TROUBLESHOOTING.md](Docs/TROUBLESHOOTING.md#shaders-and-the-gpu) covers this.

## Current limits

- The CPU waits for the GPU at the end of every frame; two or more frames in flight are not done.
- There is no frame task graph, and the frame graph creates no transient buffers.
- The model viewer draws without bindless textures or multi-draw-indirect.
- Binary files and field-level undo through reflection work and are tested, but the editor does not use them yet.
- macOS and iOS have never been built; no run on an OpenHarmony or HarmonyOS device.

[Docs/ARCHITECTURE.md](Docs/ARCHITECTURE.md#status) has the full list, and [Docs/PLATFORM_STATUS.md](Docs/PLATFORM_STATUS.md) what has run where.

## Documentation

Start at [Docs/README.md](Docs/README.md), which sorts every page by what you want to do.
The pages most people need:

- [Building](Docs/BUILDING.md):
  prerequisites, the VS Code route, the command line, each platform, build options.
- [Running](Docs/RUNNING.md): editor scenes, headless and screenshot modes, `prismlab_render`, `prismlab_cli`, profiling.
- [Shortcuts](Docs/EDITOR_FEATURES.md#keyboard-shortcuts-and-mouse-gestures):
  the keyboard shortcuts, gestures and command-palette actions of the editor.
- [Testing](Docs/TESTING.md): `Tools/Check.py`, CTest, GPU tests, golden images, sanitizers, benchmarks.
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
Made with the render tool; this command renders the same model and lighting (the environment angle of this picture was not recorded): `prismlab_render --viewer Assets/FlightHelmet_1k.glb --env Assets/courtyard.exr --exposure 2 --env-yaw 1 --background-peak 1 --size 1280x1280 --screenshot out.png`.

![FlightHelmet outdoor PBR and glass transmission](Docs/Screenshots/render_hero_flighthelmet_studio.png)

SciFiHelmet: metallic PBR in a sunlit courtyard.
Made with the render tool; this command renders the same model and lighting (the environment angle of this picture was not recorded): `prismlab_render --viewer Assets/SciFiHelmet_1k.glb --env Assets/courtyard.exr --exposure 2 --env-yaw 1 --background-peak 1 --size 1280x1280 --screenshot out.png`.

![SciFiHelmet metallic PBR](Docs/Screenshots/render_hero_scifihelmet_studio.png)

ToyCar: clearcoat paint, chrome and refractive glass.
Made with the render tool; this command renders the same model and lighting (the environment angle of this picture was not recorded): `prismlab_render --viewer Assets/ToyCar.glb --env Assets/courtyard.exr --exposure 2 --env-yaw 1 --background-peak 1 --size 1280x1280 --screenshot out.png`.

![ToyCar clearcoat and refractive glass](Docs/Screenshots/render_hero_toycar_studio.png)

20,000 instances with GPU culling.
Made with the render tool; this command renders the same scene (the environment angle of this picture was not recorded): `prismlab_render --scene stress --models Assets/FlightHelmet_1k.glb,Assets/SciFiHelmet_1k.glb --instances 20000 --cull gpu --env Assets/courtyard.exr --size 1600x900 --screenshot out.png`.
In the editor: Renderer Stress, Instances 20 000, Culling GPU, 3D (with its own primitive meshes).

![Model showcase](Docs/Screenshots/render_showcase_models_20000.png)

The frame graph plan.
Made with the editor: the Frame Graph tab beside the Log, here with its built-in demo frame.

![Frame graph](Docs/Screenshots/frame_graph.png)

GPU particles.
Made with the render tool: `prismlab_render --scene stress --models Assets/FlightHelmet_1k.glb,Assets/SciFiHelmet_1k.glb --instances 3000 --cull gpu --particles 20000 --env Assets/courtyard.exr --env-yaw 3 --frames 120 --size 1280x720 --screenshot out.png`.
In the editor: Renderer Stress, 3D, Particles.

![GPU particles](Docs/Screenshots/render_showcase_particles.png)

Bundled CC0 1.0 showcase assets are in `Assets/` (`courtyard.exr`, `studio.exr`, `ClearCoatCarPaint.glb`, `ToyCar.glb`, `FlightHelmet_1k.glb`, `SciFiHelmet_1k.glb`), so a fresh clone can load real PBR models and outdoor and studio lighting at once.
The Model Viewer's folders start there when `PRISMLAB_MODELS` and `PRISMLAB_ENVIRONMENTS` are not set: in an empty project (File > New: Empty), pick a model and a `.exr` environment from its two lists.
Five example material graphs are in `Examples/` ([Docs/Examples/README.md](Docs/Examples/README.md)).
Six saved documents to open in the editor are in `Samples/` ([Docs/GettingStarted.md](Docs/GettingStarted.md)).

## What is in the repository

- **Node editor** (`Source/Editor`):
  - A pan-and-zoom canvas, a searchable node library, a reflection-driven inspector, a branching undo tree with a History panel, a minimap and a headless `--screenshot` capture.
- **Material compiler and MaterialX** (`Source/Material`):
  - Compiles OpenPBR node graphs to HLSL with constant folding, common-subexpression elimination, dead-code elimination and a CPU reference interpreter.
  - Imports and exports MaterialX 1.39 `.mtlx` files (`open_pbr_surface`, `standard_surface`, `gltf_pbr`) through the official MaterialX library, in the editor and with `prismlab_cli --import-mtlx` and `--export-mtlx`.
- **Renderer** (`Source/Render`):
  - Native Vulkan 1.3 and SDL GPU backends behind one device API.
  - glTF 2.0 import with alpha mask, sorted alpha blending, `KHR_texture_transform`, samplers, emissive strength, IOR, specular, clearcoat, `KHR_materials_transmission` and `KHR_materials_volume`.
  - An HDR `RGBA16F` forward pipeline with optional bloom, filmic tone mapping and parallel image-based lighting.
  - A frame graph with render, compute and transfer passes, automatic barrier planning and transient texture aliasing.
  - CPU and GPU frustum culling, two-phase Hi-Z occlusion culling, indirect drawing, GPU particles and offscreen golden-image checks.
- **Engine modules** (`Source/Core`, `Source/Platform`, `Source/Profile`, `Source/Jobs`, `Source/Reflect`, `Source/Undo`, `Source/Compression`, `Source/Graph`, `Source/UI`, `Source/Scene`):
  - Core types, allocators, generational handles, SIMD math, the job system, reflection tables, the undo tree, the typed node graph, an MSDF immediate-mode UI canvas, and Tracy and native profiling.
- **Tools** (`Tools/`):
  - `Metagen` (the reflection code generator), `CodeFormat` (the C++ formatter), the linter, and cross-platform build, test and packaging scripts.

PrismLab follows data-oriented design:
flat tables keep hot loops dense in cache lines (`prismlab_cli --cache-lines` audits struct layout and padding), generational handles replace raw pointers, `Metagen` generates flat reflection tables at build time, and explicit error values replace exceptions in the core modules.
Modules sit in strict layers, and `Tools/CheckLayers.py` rejects a link to a higher layer.
[Docs/ARCHITECTURE.md](Docs/ARCHITECTURE.md) has the layer diagram, and [Docs/Style/README.md](Docs/Style/README.md) has the coding standard.

## Reference

Versions:

- CMake 3.22 or newer to build; 3.25 or newer to use `CMakePresets.json` (`CMakeLists.txt`, `CMakePresets.json`).
- Compilers:
  MSVC 2022, clang-cl, Clang, GCC, MinGW GCC and `zig c++` on Windows; GCC and Clang on Linux; the Android NDK; the OpenHarmony SDK.

Presets in `CMakePresets.json`:

- Desktop: `window`, `msvc`, `msvc-unity`, `clang-cl`, `clang`, `zig`, `linux-gcc`, `linux-clang`.
- Sanitizers: `msvc-asan`, `linux-clang-asan-ubsan`, `linux-clang-tsan`.
- Mobile: `android-arm64`, `android-x86_64`, `ohos-arm64`, `ohos-x86_64`.
- macOS and iOS: no preset, not built.
  OpenHarmony: built locally, no CI job ([Docs/PLATFORM_STATUS.md](Docs/PLATFORM_STATUS.md)).

Mobile platforms, in short (commands and limits are in [Docs/PLATFORM_STATUS.md](Docs/PLATFORM_STATUS.md)):

- Android: the editor runs on emulators.
  It was started once on a Pixel 6 Pro (from `adb`, without touch input); the interactive check on a device is not done.
- OpenHarmony:
  `prismlab_render` and the editor ran on an emulator; nothing has run on a device, and HarmonyOS has never been tried.
- macOS and iOS: never built or run.

Measured facts live on their own pages:

- Build time, memory, frame time, draw calls and the hardware used: [Docs/PERFORMANCE.md](Docs/PERFORMANCE.md).
- What has been built and run on each platform: [Docs/PLATFORM_STATUS.md](Docs/PLATFORM_STATUS.md).
- Sanitizer runs of the stress and fuzz tests: `Tools/Sanitize.py`, described in [Docs/TESTING.md](Docs/TESTING.md).

## Licence

MIT, see [LICENSE](LICENSE).
Third-party licences and asset credits are listed in [Docs/THIRD_PARTY_NOTICES.md](Docs/THIRD_PARTY_NOTICES.md).
