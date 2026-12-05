# PrismLab

PrismLab is a node-based material and scene editor with a GPU-driven PBR renderer.
It is built on a small data-oriented C++20 engine: a work-stealing job system, reflection generated at build time by `metagen`, and a renderer with a frame graph over native Vulkan 1.3 and SDL GPU (Direct3D 12 and Vulkan).
In the editor you draw a node graph that uses the OpenPBR parameter names.
PrismLab compiles it to HLSL (DXIL and SPIR-V) and shows the result live in a viewport.

![Material graph with a live PBR preview](docs/screenshots/pbr_live.png)

The picture above is the editor's `pbr` scene.
The editor takes screenshots without a display: `prismlab_editor --scene pbr --screenshot out.png` renders headless and writes one PNG (see [docs/RUNNING.md](docs/RUNNING.md)).

## Measured proof

Timings depend on the machine; counts and results depend on the commit.

| What | Result | Source or command |
|---|---|---|
| `metagen`, 64 input files, in process | 2.6 ms warm, 18.8 ms cold | [BENCHMARKS.md](tools/metagen/BENCHMARKS.md) |
| Instanced drawing: `ModelViewer`, 100 spheres, 25 materials, shadows | 201 → 27 draw calls (7.44x fewer, -86.6%); 202 → 2 vertex uniform pushes; 0.000 pixel difference on Vulkan and D3D12 | `prismlab_render --viewer ... --bench` prints draw calls and uniform pushes |
| Zero-readback viewport (`--renderer gpu`, RTX 4070), 512x512 | 1.883 → 0.660 ms/frame (2.85x faster) | `prismlab_render_renderer` GPU tests, `zero-readback benchmark:` lines |
| Same, 1024x1024 | 2.725 → 0.673 ms/frame (4.05x faster) | as above |
| `python -I tools/check.py --fast` | 167/167 CTest targets pass, 0 failed, 0 skipped | [Testing](docs/TESTING.md) |
| Android and OpenHarmony tool unit tests | 17/17 and 8/8 tests pass | [test_android.py](tools/test_android.py), [test_ohos.py](tools/test_ohos.py) |
| `python -I tools/sanitize.py`, stress and fuzz tests | 3/3 presets pass (`msvc-asan`, `linux-clang-asan-ubsan`, `linux-clang-tsan`), 0 tests excluded | [sanitize.py](tools/sanitize.py) |
| Cache-line audit | row size in bytes, padding bytes and cache-line spans of the reflected structs | [`prismlab_cli --cache-lines all`](docs/TOOLS.md#prismlab_cli---cache-lines) |

## Demo walkthrough

The feature walkthrough and a 60-90 s highlight reel are not recorded yet; they will sit beside the screenshots.
Until then, [docs/EDITOR_FEATURES.md](docs/EDITOR_FEATURES.md) describes the editor features.

## Quick start

On Windows, with the [prerequisites](docs/BUILDING.md#prerequisites) installed (Visual Studio 2022 C++ build tools, CMake 3.25 or newer, Ninja on `PATH`, Git, Python 3 and the Vulkan SDK; `clang-format` is optional):

```powershell
git clone --recursive <repository URL> prismlab
cd prismlab
python -I tools/check.py --fast
```

`check.py --fast` configures, builds and tests the `msvc` preset, starts the editor headless once, and prints a table of the results.
A test result marked `PASS+nSKIP` means GPU tests were skipped; require them with `python -I tools/check.py --fast --require gpu,dxc` on Windows with DXC (from the Vulkan SDK or `PRISMLAB_DXC`) and a suitable Vulkan 1.3 or Direct3D 12 GPU ([troubleshooting](docs/TROUBLESHOOTING.md#shaders-and-the-gpu)).
Then start the editor:

```powershell
build/msvc/bin/Debug/prismlab_editor.exe --scene pbr
```
The live GPU preview needs a working GPU and DXC; otherwise the editor shows a CPU placeholder ([troubleshooting](docs/TROUBLESHOOTING.md#shaders-and-the-gpu)).

Or build by hand:
`tools\vsdev.cmd` loads the Visual Studio environment and runs the command given after it, from any shell:

```powershell
tools\vsdev.cmd cmake --preset msvc
tools\vsdev.cmd cmake --build --preset msvc
tools\vsdev.cmd ctest --preset msvc
```

In a Visual Studio developer shell the plain `cmake` and `ctest` commands work without the prefix.

Before a commit, run every compiler that is installed: `python -I tools/check.py --compilers all`.
Linux, Android, OpenHarmony, MinGW GCC, clang and zig builds are described in [docs/BUILDING.md](docs/BUILDING.md).

## Documentation

Start at [docs/README.md](docs/README.md).
It leads to:

| Page | What it answers |
|---|---|
| [Building](docs/BUILDING.md) | prerequisites, every CMake preset, Windows, Linux, Android and OpenHarmony, build options |
| [Running](docs/RUNNING.md) | the editor and its scenes, headless and screenshot modes, `prismlab_render`, `prismlab_cli`, profiling |
| [Testing](docs/TESTING.md) | `tools/check.py` and each flag, CTest, GPU tests, golden images, sanitizers, benchmarks and how to read them |
| [Engine layers](docs/ENGINE_LAYERS.md) | each layer in a few lines with a code example and its module README |
| [Tools](docs/TOOLS.md) | `metagen`, `codeformat`, the VS Code extension, the cache-line report and the check scripts |
| [Troubleshooting](docs/TROUBLESHOOTING.md) | the errors people hit and what to do |
| [Architecture](docs/ARCHITECTURE.md) | layers, ownership, jobs, reflection, profiling and the frame graph across the code |
| [Contributing](CONTRIBUTING.md) | how to build, test, check the format and write a commit |

## What is in it

- **Node editor**:
  pan and zoom canvas, node library with search, inspector generated from reflected types, an undo tree with a History panel, mini map.
- **Material compiler** (`Source/Material`): turns the node graph into HLSL.
  It folds constants and removes common subexpressions and dead code.
  A CPU interpreter checks the generated shader.
- **MaterialX subset interchange** (`Source/Material`):
  import and export of a supported subset of MaterialX 1.39 `.mtlx` files, with `open_pbr_surface` as the surface node ([mapping and limits](Source/Material/README.md#node-mapping)).
  `standard_surface` and `gltf_pbr` files are read too.
  The official MaterialX library reads, validates and writes the files; nodes, inputs and outputs that have no mapping are listed in the import report as warnings.
  Use the File menu in the editor, or `prismlab_cli --import-mtlx` / `--export-mtlx` on the command line.
- **Renderer** (`Source/Render`):
  - Two GPU backends behind one device API:
    native Vulkan 1.3 (with feature tiers such as bindless and indirect count, each with a fallback) and SDL GPU on Direct3D 12 or Vulkan.
  - glTF 2.0 import:
    alpha mask and sorted alpha blending, KHR_texture_transform, samplers, emissive strength, IOR, specular, clearcoat.
  - Image based lighting.
  - Direct lights:
    directional, point and spot (KHR_lights_punctual), with a shadow-mapped sun.
  - A frame graph with render, compute and transfer passes and transient texture reuse.
  - CPU and GPU frustum culling with indirect draws.
  - Two-phase Hi-Z occlusion culling.
  - GPU particles.
  - Offscreen golden-image tests on every backend.
- **Engine** (`Engine/`):
  - Core types, allocators passed down by the caller, generational handles, SIMD math.
  - A lock-free work-stealing job system.
  - Reflection tables generated by `metagen`: inspector, JSON, binary documents, command-line flags.
  - An undo tree for any reflected data.
  - A typed node graph.
  - An immediate-mode UI canvas with MSDF text.
  - A profiler (Tracy, or in-process zone statistics).
- **Tools** (`tools/`):
  - `metagen`, the code generator.
  - `codeformat`, the formatter, and its VS Code extension.
  - The Python scripts that build and test every platform.

| | | |
|---|---|---|
| ![glTF model viewer](docs/screenshots/render_viewer_flighthelmet.png) | ![Model showcase](docs/screenshots/render_showcase_models_20000.png) | ![GPU particles](docs/screenshots/render_showcase_particles.png) |
| glTF model with image based lighting | 20,000 instances, GPU culling | GPU particles |
| ![Frame graph](docs/screenshots/frame_graph.png) | ![Orange metal material](docs/screenshots/render_material_orange_metal.png) | ![Stress scene](docs/screenshots/stress-3d.png) |
| Frame graph plan | Material preview | Stress scene |

## Architecture at a glance

```mermaid
flowchart TD
    subgraph apps["applications"]
        editor["editor: dock panels, node canvas, inspector, history"]
        cli["cli: MaterialX and HLSL on the command line"]
    end
    subgraph domain["Source/"]
        material["material: graph to HLSL compiler and interpreter"]
        scene["scene: editor scene as data-oriented tables"]
        render["render: Vulkan and SDL GPU device, frame graph, culling, glTF, IBL"]
    end
    subgraph engine["Engine/"]
        ui["ui: canvas, theme, MSDF text"]
        graph["graph: typed node graph"]
        undo["undo: undo tree"]
        reflect["reflect: generated type tables, JSON, binary"]
        jobs["jobs: work-stealing job system"]
        profile["profile: zones and traces"]
        platform["platform: threads, trace markers, assets, crash files"]
        core["core: types, memory, handles, math"]
    end
    metagen["tools/metagen: generates the reflect tables"]
    editor --> material
    editor --> render
    editor --> ui
    editor --> scene
    cli --> material
    scene --> render
    material --> graph
    render --> jobs
    graph --> undo
    undo --> reflect
    ui --> reflect
    reflect --> core
    jobs --> profile
    profile --> platform
    platform --> core
    metagen -.generates.-> reflect
```

The code is data-oriented:
public data structs, free functions, generational handles, no exceptions in core code, explicit error values.
A module links only to modules in its own or a lower layer; `tools/check_layers.py` enforces that in every check run.
The full layer table and how jobs, reflection, profiling and the frame graph cross the layers are in [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md).
The coding standard, with examples that compile and run as a test, is in [docs/style](docs/style/README.md).

## Module map

| Folder | What |
|---|---|
| [Engine/](Engine/README.md) | Reusable engine modules: `core`, `platform`, `profile`, `jobs`, `compress`, `graph`, `undo`, `reflect`, `ui`, `test` |
| [Source/Editor](Source/Editor) | The editor application: panels, canvas document, entry point |
| [Source/Material](Source/Material/README.md) | Material graph compiler and interpreter, MaterialX |
| [Source/Scene](Source/Scene/README.md) | The editor scene as data-oriented tables |
| [Source/Render](Source/Render/README.md) | Renderer, Vulkan backend, frame graph, GPU culling, glTF and IBL |
| [Source/Cli](Source/Cli) | Command-line front end |
| [tools/](tools/README.md) | `metagen`, `codeformat`, the VS Code extension, build and test scripts |
| [platform/android](platform/android/README.md) | Android activity and notes; `tools/android.py` generates the Gradle project |
| [docs/](docs/README.md) | Building, running, testing, engine layers, tools, troubleshooting, architecture, coding standard |
| [thirdparty/](THIRD_PARTY_NOTICES.md) | SDL3, Dear ImGui, doctest, mimalloc, glslang (submodules) and vendored libraries |

## Licence

MIT, see [LICENSE](LICENSE).
Third-party licences are in [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).
