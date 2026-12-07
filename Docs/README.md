# PrismLab documentation

Start with the task you have; each page links on to the detail.

## Use it

| I want to | Read |
|---|---|
| see what PrismLab is and build it in five minutes | [the top-level README](../README.md) |
| install the tools and build for my platform | [BUILDING.md](BUILDING.md): prerequisites, every preset, Windows, Linux, Android, OpenHarmony, build options, environment variables |
| run the editor, take screenshots, use the command-line tools | [RUNNING.md](RUNNING.md): scenes, headless modes, every flag of `prismlab_editor`, `prismlab_render` and `prismlab_cli`, profiling |
| run the tests, read the results, update a golden image, benchmark | [TESTING.md](TESTING.md): `Tools/check.py` and its flags, CTest, GPU tests, goldens, sanitizers, benchmarks |
| try every feature by hand with pictures to compare | [MANUAL_TESTING.md](MANUAL_TESTING.md) |
| know what runs on which platform | [PLATFORM_STATUS.md](PLATFORM_STATUS.md) |
| fix an error | [TROUBLESHOOTING.md](TROUBLESHOOTING.md) |

## Understand and extend it

| I want to | Read |
|---|---|
| see how the code is layered and who owns what | [ARCHITECTURE.md](ARCHITECTURE.md) |
| use one engine layer in my own code | [ENGINE_LAYERS.md](ENGINE_LAYERS.md): each layer with an example and its module README |
| use the code generator, the formatter or the VS Code extension | [TOOLS.md](TOOLS.md) |
| write code in the house style | [style/README.md](Style/README.md): the coding standard, as code that compiles and runs as a test |
| learn one part of the code step by step | [learn/README.md](Learn/README.md) |
| write a guided tour for the editor | [WRITING_TOURS.md](WRITING_TOURS.md) |

## Module documentation

Each engine module and library has its documentation in `Docs/Modules/`, and the measured ones link to their `BENCHMARKS.md` page.

| Module | Documentation | Benchmarks |
|---|---|---|
| engine overview | [Engine.md](Modules/Engine.md) | |
| `Engine/Core` | [Core.md](Modules/Core.md) | [BENCHMARKS](../Engine/Core/BENCHMARKS.md) |
| `Engine/Platform` | [Platform.md](Modules/Platform.md) | |
| `Engine/Profile` | [Profile.md](Modules/Profile.md) | |
| `Engine/Jobs` | [Jobs.md](Modules/Jobs.md) | [BENCHMARKS](../Engine/Jobs/BENCHMARKS.md) |
| `Engine/Reflect` | [Reflect.md](Modules/Reflect.md) | |
| `Engine/Undo` | [Undo.md](Modules/Undo.md) | |
| `Engine/Compress` | [Compress.md](Modules/Compress.md) | |
| `Engine/Graph` | [Graph.md](Modules/Graph.md) | |
| `Engine/Ui` | [Ui.md](Modules/Ui.md) | |
| `Engine/Test` | [Test.md](Modules/Test.md) | |
| `Source/Material` | [Material.md](Modules/Material.md) | [BENCHMARKS](../Source/Material/BENCHMARKS.md) |
| `Source/Render` | [README](../Source/Render/README.md) | [BENCHMARKS](../Source/Render/BENCHMARKS.md) |
| `Source/Scene` | [Scene.md](Modules/Scene.md) | [BENCHMARKS](../Source/Scene/BENCHMARKS.md) |
| `Tools/Metagen` | [README](../Tools/Metagen/README.md) | [BENCHMARKS](../Tools/Metagen/BENCHMARKS.md) |
| `Tools/CodeFormat` | [README](../Tools/CodeFormat/Formatter/README.md) | [BENCHMARKS](../Tools/CodeFormat/Formatter/BENCHMARKS.md) |
| `Platform/Android` | [Android.md](Modules/Android.md) | |
