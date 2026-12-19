# PrismLab

PrismLab is a node-based material and scene editor built on a data-oriented C++20 engine and a PBR renderer with GPU culling and indirect drawing.
Author OpenPBR node graphs, compile them live to HLSL (DXIL and SPIR-V), inspect the frame graph, and preview glTF 2.0 assets over native Vulkan 1.3 or SDL GPU (Direct3D 12 and Vulkan).

![Material graph with a live PBR preview](Docs/Screenshots/pbr_live.png)

## Highlights

- **Live OpenPBR & MaterialX 1.39 pipeline**: visual node editor with constant folding, CSE, dead-code elimination, CPU reference interpreter, and `.mtlx` import/export.
- **Two-tier shader compilation (`DXC` + in-process `glslang`)**: fixed renderer shaders compile with DXC to DXIL/SPIR-V at build time, while live MaterialX/OpenPBR graphs use DXC when available, with in-process `glslang` as the SPIR-V fallback on desktop, Android, and OpenHarmony.
- **Dual-backend PBR renderer**: native Vulkan 1.3 (bindless + `DrawIndexedIndirectCount` with automatic fallback tiers) and SDL GPU (D3D12 / Vulkan) behind one device abstraction, featuring a transient-aliasing frame graph, optional two-phase Hi-Z occlusion culling, IBL, and GPU particles.
- **Data-oriented C++20 core**: caller-supplied allocators, generational handles, lock-free work-stealing job system, compile-time reflection via `Metagen`, multi-compiler builds, and ASan / UBSan / TSan runs of the stress and fuzz tests (`Tools/sanitize.py`).
- **Reproducible benchmarks**: see [the benchmark page](Docs/Benchmarks/README.md) for Release timings, draw-call reduction measurements, and hardware methodology.

## Quick start

Prerequisites: C++20 compiler (MSVC 2022, Clang, or GCC), CMake 3.22+ (3.25+ for CMake Presets), Ninja (the Linux and single-config presets use it), Git, Python 3, and the Vulkan SDK (for DXC shader compilation and GPU validation). See [Docs/BUILDING.md](Docs/BUILDING.md#prerequisites) for details.

Replace `<repository URL>` with the repository address before running these commands.

```sh
git clone --recursive <repository URL> prismlab
cd prismlab
```

### Option 1: IDE (Visual Studio, VS Code, CLion)

Open the repository folder directly. `CMakePresets.json` is auto-detected.

### Option 2: Command line (Windows and Linux)

The same three standard CMake commands work across platforms:

```sh
cmake -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --config Release --parallel
ctest --test-dir build -C Release --output-on-failure
```

### Option 3: CMake Presets CLI

On Windows, use a Visual Studio developer command prompt with Ninja on `PATH` for the `msvc` preset.

```sh
cmake --list-presets

# Windows, MSVC (Ninja Multi-Config)
cmake --preset msvc
cmake --build --preset msvc-release
ctest --preset msvc-release

# Linux
cmake --preset linux-gcc
cmake --build --preset linux-gcc
ctest --preset linux-gcc
```

The configure, build and test preset names are not always the same (`msvc` is the configure preset of the build and test preset `msvc-release`); `cmake --list-presets=build` and `=test` list the exact names.

Start the editor once built.
Programs land in `<build folder>/bin/<configuration>/`: `build/bin/Release/` for Option 2, and `build/<preset>/bin/<configuration>/` for a preset (for example `build/msvc/bin/Release/prismlab_editor.exe`, or `build/linux-gcc/bin/Debug/prismlab_editor`: the single-config presets build Debug).

```sh
./build/bin/Release/prismlab_editor --scene pbr
```

The window draws with native Vulkan 1.3 by default.
If native Vulkan cannot start on the machine, the editor starts again on SDL's default renderer (on Android, on SDL's `gpu` renderer first); `--renderer vulkan-native` never falls back, and `--renderer software` needs no GPU.

> **Note on shaders & GPUs:** The fixed renderer shaders are compiled at build time with DXC (from the Vulkan SDK or `PRISMLAB_DXC`); live material graphs compile with DXC when present and with the built-in glslang otherwise. GPU rendering needs a Vulkan 1.3 or Direct3D 12 GPU. On machines without a shader compiler at build time or without a supported GPU, shader compilation and GPU tests are skipped cleanly and the editor falls back to a CPU preview (see [Docs/TROUBLESHOOTING.md](Docs/TROUBLESHOOTING.md#shaders-and-the-gpu)).

For Linux, Android, OpenHarmony, Clang, MinGW, Zig, and contributor test commands, see [Docs/BUILDING.md](Docs/BUILDING.md) and [Docs/CONTRIBUTING.md](Docs/CONTRIBUTING.md).

## Showcase

| | | |
|---|---|---|
| ![FlightHelmet outdoor PBR & glass transmission](Docs/Screenshots/render_hero_flighthelmet_studio.png) | ![SciFiHelmet metallic PBR](Docs/Screenshots/render_hero_scifihelmet_studio.png) | ![ToyCar clearcoat & refractive glass](Docs/Screenshots/render_hero_toycar_studio.png) |
| FlightHelmet (outdoor IBL, refractive glass & bloom) | SciFiHelmet (metallic PBR & sunlit courtyard IBL) | ToyCar (clearcoat paint, chrome & refractive glass) |
| ![Model showcase](Docs/Screenshots/render_showcase_models_20000.png) | ![Frame graph](Docs/Screenshots/frame_graph.png) | ![GPU particles](Docs/Screenshots/render_showcase_particles.png) |
| 20,000 instances, GPU culling | Frame graph plan | GPU particles |

Bundled CC0 1.0 showcase assets live in `Assets/` (`courtyard.exr`, `studio.exr`, `ClearCoatCarPaint.glb`, `ToyCar.glb`, `FlightHelmet_1k.glb`, `SciFiHelmet_1k.glb`) so fresh clones can load real PBR models and outdoor/studio IBL immediately.

## What is in it

- **Node editor (`Source/Editor`)**:
  - Pan-and-zoom canvas, searchable node library, reflection-driven inspector, branching undo tree with History panel, minimap, and headless `--screenshot` capture.
- **Material compiler & MaterialX (`Source/Material`)**:
  - Compiles OpenPBR node graphs to HLSL with constant folding, CSE, dead-code elimination, and a CPU reference interpreter.
  - Imports and exports MaterialX 1.39 `.mtlx` files (`open_pbr_surface`, `standard_surface`, `gltf_pbr`) via the official MaterialX library, both in the editor and via `prismlab_cli --import-mtlx` / `--export-mtlx`.
- **Renderer (`Source/Render`)**:
  - Native Vulkan 1.3 and SDL GPU (D3D12 / Vulkan) backends behind one device API.
  - glTF 2.0 import: alpha mask, sorted alpha blending, `KHR_texture_transform`, samplers, emissive strength, IOR, specular, clearcoat, `KHR_materials_transmission`, and `KHR_materials_volume` (screen-space refraction with roughness-blurred scene atlas and Beer-Lambert attenuation).
  - HDR `RGBA16F` forward pipeline with toggleable bloom post-processing, filmic tone mapping, and parallelized image-based lighting (SH9 diffuse irradiance, filtered GGX prefiltered specular cubemap, split-sum BRDF LUT).
  - Frame graph with render, compute, and transfer passes, automatic barrier planning, and transient texture aliasing.
  - CPU/GPU frustum culling, two-phase Hi-Z occlusion culling, indirect drawing, GPU particles, and offscreen golden-image verification.
- **Engine modules (`Source/Core`, `Source/Jobs`, `Source/Reflect`, `Source/UI`, ...)**:
  - Core types, caller-supplied allocators, generational handles, SIMD math, lock-free work-stealing job system, build-time reflection (`Metagen`), undo tree, typed node graph, MSDF immediate-mode UI canvas, and Tracy/native profiling.
- **Tools (`Tools/`)**:
  - `Metagen` reflection code generator, `CodeFormat` C++ formatter, and cross-platform build/test/packaging scripts.

## Architecture at a glance

Modules are organized in strict bottom-to-top horizontal engine layers; `Tools/check_layers.py` enforces the acyclic dependency graph on every check run.

```mermaid
flowchart BT
    subgraph L0["Layer 0 · Foundation & Profiling"]
        core["Core: types, allocators, handles, SIMD math"]
        platform["Platform: threads, assets, file watch, crash logs"]
        profile["Profile: Tracy & native trace zones"]
    end
    subgraph L2["Layer 2–3 · Concurrency & Data Services"]
        jobs["Jobs: lock-free work stealing, help while waiting"]
        reflect["Reflect: compile-time type tables, JSON/binary"]
        undo["Undo: branching history tree"]
        compress["Compress: zstd / xxHash"]
    end
    subgraph L4["Layer 4 · Graph & UI"]
        graph["Graph: typed node graph tables"]
        ui["UI: immediate-mode canvas & MSDF text"]
    end
    subgraph L5["Layer 5–6 · Domain Subsystems (Source/)"]
        render["Render: Vulkan 1.3 & SDL GPU, frame graph, Hi-Z, IBL, glTF"]
        material["Material: OpenPBR graph compiler, glslang, MaterialX"]
        scene["Scene: data-oriented scene tables"]
    end
    subgraph L7["Layer 7 · Applications"]
        editor["Editor: panels, canvas, inspector, live viewport"]
        cli["CLI: MaterialX, HLSL & cache-line audit"]
    end
    metagen["Tools/Metagen (build-time codegen)"]

    L0 --> L2
    L2 --> L4
    L4 --> L5
    L5 --> L7
    metagen -.generates.-> reflect
```

PrismLab is engineered around **data-oriented design**: contiguous SoA tables keep hot loops cache-line dense (`prismlab_cli --cache-lines all` audits struct layout and padding), generational handles eliminate dangling pointers without ref-counting overhead, `Metagen` generates flat reflection tables at build time with zero RTTI or template bloat, and explicit error values replace C++ exceptions across core modules.
See [Docs/ARCHITECTURE.md](Docs/ARCHITECTURE.md) for the complete layer matrix and [Docs/Style/README.md](Docs/Style/README.md) for the compiled coding standard.

## Documentation

Start at [Docs/README.md](Docs/README.md):

| Page | What it covers |
|---|---|
| [Building](Docs/BUILDING.md) | Prerequisites, CMake presets, Windows, Linux, Android, OpenHarmony, build options |
| [Shortcuts](Docs/SHORTCUTS.md) | Every keyboard shortcut, mouse and touch gesture, and command-palette action of the editor |
| [Running](Docs/RUNNING.md) | Editor scenes, headless & screenshot modes, `prismlab_render`, `prismlab_cli`, profiling |
| [Testing](Docs/TESTING.md) | `Tools/check.py`, CTest, GPU tests, golden images, sanitizers, benchmarks |
| [Engine layers](Docs/ENGINE_LAYERS.md) | Each layer with minimal examples and module documentation links |
| [Tools](Docs/TOOLS.md) | `Metagen`, `CodeFormat`, cache-line audit, and check scripts |
| [Troubleshooting](Docs/TROUBLESHOOTING.md) | Common GPU, shader, and toolchain issues |
| [Architecture](Docs/ARCHITECTURE.md) | Layers, ownership, jobs, reflection, profiling, and frame graph |
| [Platform status](Docs/PLATFORM_STATUS.md) | What has been run on which platform, and how far |
| [Learn](Docs/Learn/README.md) | Step-by-step guides to one part of the code each |
| [Benchmarks](Docs/Benchmarks/README.md) | Release performance numbers and methodology |
| [Contributing](Docs/CONTRIBUTING.md) | Multi-compiler checks, formatting, and commit guidelines |

## Licence

MIT, see [LICENSE](LICENSE).
Third-party licences and asset credits are listed in [Docs/THIRD_PARTY_NOTICES.md](Docs/THIRD_PARTY_NOTICES.md).
