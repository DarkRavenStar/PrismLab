# PrismLab documentation

Start with the task you have; each page links on to the detail.

## Use it

| I want to | Read |
|---|---|
| see what PrismLab is and build it in five minutes | [the top-level README](../README.md) |
| install the tools and build for my platform | [BUILDING.md](BUILDING.md): prerequisites, every preset, Windows, Linux, Android, OpenHarmony, build options, environment variables |
| run the editor, take screenshots, use the command-line tools | [RUNNING.md](RUNNING.md): scenes, headless modes, every flag of `prismlab_editor`, `prismlab_render` and `prismlab_cli`, profiling |
| run the tests, read the results, update a golden image, benchmark | [TESTING.md](TESTING.md): `tools/check.py` and its flags, CTest, GPU tests, goldens, sanitizers, benchmarks |
| try every feature by hand with pictures to compare | [MANUAL_TESTING.md](MANUAL_TESTING.md) |
| know what runs on which platform | [PLATFORM_STATUS.md](PLATFORM_STATUS.md) |
| fix an error | [TROUBLESHOOTING.md](TROUBLESHOOTING.md) |

## Understand and extend it

| I want to | Read |
|---|---|
| see how the code is layered and who owns what | [ARCHITECTURE.md](ARCHITECTURE.md) |
| use one engine layer in my own code | [ENGINE_LAYERS.md](ENGINE_LAYERS.md): each layer with an example and its module README |
| use the code generator, the formatter or the VS Code extension | [TOOLS.md](TOOLS.md) |
| write code in the house style | [style/README.md](style/README.md): the coding standard, as code that compiles and runs as a test |
| learn one part of the code step by step | [learn/README.md](learn/README.md) |
| write a guided tour for the editor | [WRITING_TOURS.md](WRITING_TOURS.md) |

## Module documentation

Every module has its own README with all its usages, and the measured ones a BENCHMARKS page.

| Module | README | Benchmarks |
|---|---|---|
| engine overview | [engine/README.md](../engine/README.md) | |
| `engine/core` | [README](../engine/core/README.md) | [BENCHMARKS](../engine/core/BENCHMARKS.md) |
| `engine/platform` | [README](../engine/platform/README.md) | |
| `engine/profile` | [README](../engine/profile/README.md) | |
| `engine/jobs` | [README](../engine/jobs/README.md) | [BENCHMARKS](../engine/jobs/BENCHMARKS.md) |
| `engine/reflect` | [README](../engine/reflect/README.md) | |
| `engine/undo` | [README](../engine/undo/README.md) | |
| `engine/entities` | [README](../engine/entities/README.md) | [BENCHMARKS](../engine/entities/BENCHMARKS.md) |
| `engine/compress` | [README](../engine/compress/README.md) | |
| `engine/graph` | [README](../engine/graph/README.md) | |
| `engine/ui` | [README](../engine/ui/README.md) | |
| `engine/test` | [README](../engine/test/README.md) | |
| `source/material` | [README](../source/material/README.md) | [BENCHMARKS](../source/material/BENCHMARKS.md) |
| `source/render` | [README](../source/render/README.md) | [BENCHMARKS](../source/render/BENCHMARKS.md) |
| `source/scene` | [README](../source/scene/README.md) | [BENCHMARKS](../source/scene/BENCHMARKS.md) |
| `tools/metagen` | [README](../tools/metagen/README.md) | [BENCHMARKS](../tools/metagen/BENCHMARKS.md) |
| `tools/codeformat` | [README](../tools/codeformat/README.md) | [BENCHMARKS](../tools/codeformat/BENCHMARKS.md) |
| `tools/vscode/prismlab-cpp` | [README](../tools/vscode/prismlab-cpp/README.md) | |
| `platform/android` | [README](../platform/android/README.md) | |
