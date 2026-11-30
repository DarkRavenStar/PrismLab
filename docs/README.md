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

Each engine module and library has its own README with its usages, and the measured ones a BENCHMARKS page.

| Module | README | Benchmarks |
|---|---|---|
| engine overview | [Engine/README.md](../Engine/README.md) | |
| `Engine/Core` | [README](../Engine/Core/README.md) | [BENCHMARKS](../Engine/Core/BENCHMARKS.md) |
| `Engine/Platform` | [README](../Engine/Platform/README.md) | |
| `Engine/Profile` | [README](../Engine/Profile/README.md) | |
| `Engine/Jobs` | [README](../Engine/Jobs/README.md) | [BENCHMARKS](../Engine/Jobs/BENCHMARKS.md) |
| `Engine/Reflect` | [README](../Engine/Reflect/README.md) | |
| `Engine/Undo` | [README](../Engine/Undo/README.md) | |
| `Engine/Entities` | [README](../Engine/Entities/README.md) | [BENCHMARKS](../Engine/Entities/BENCHMARKS.md) |
| `Engine/Compress` | [README](../Engine/Compress/README.md) | |
| `Engine/Graph` | [README](../Engine/Graph/README.md) | |
| `Engine/Ui` | [README](../Engine/Ui/README.md) | |
| `Engine/Test` | [README](../Engine/Test/README.md) | |
| `Source/Material` | [README](../Source/Material/README.md) | [BENCHMARKS](../Source/Material/BENCHMARKS.md) |
| `Source/Render` | [README](../Source/Render/README.md) | [BENCHMARKS](../Source/Render/BENCHMARKS.md) |
| `Source/Scene` | [README](../Source/Scene/README.md) | [BENCHMARKS](../Source/Scene/BENCHMARKS.md) |
| `tools/metagen` | [README](../tools/metagen/README.md) | [BENCHMARKS](../tools/metagen/BENCHMARKS.md) |
| `tools/CodeFormat` | [README](../tools/CodeFormat/formatter/README.md) | [BENCHMARKS](../tools/CodeFormat/formatter/BENCHMARKS.md) |
| `tools/CodeFormat/vscode` | [README](../tools/CodeFormat/vscode/README.md) | |
| `platform/android` | [README](../platform/android/README.md) | |
