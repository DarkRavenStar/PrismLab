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
| see which editor controls and gestures a test covers | [EDITOR_FEATURES.md](EDITOR_FEATURES.md) |
| know what the continuous integration builds and publishes, and set up the editor | [CI.md](CI.md) |
| fix an error | [TROUBLESHOOTING.md](TROUBLESHOOTING.md) |

## Understand and extend it

| I want to | Read |
|---|---|
| see how the code is layered and who owns what | [ARCHITECTURE.md](ARCHITECTURE.md) |
| use one engine layer in my own code | [ENGINE_LAYERS.md](ENGINE_LAYERS.md): each layer with an example and a link to its module page |
| use the code generator, the formatter or the VS Code extension | [TOOLS.md](TOOLS.md) |
| write code in the house style | [Style/README.md](Style/README.md): the coding standard, as code that compiles and runs as a test |
| learn one part of the code step by step | [Learn/README.md](Learn/README.md) |
| write a guided tour for the editor | [WRITING_TOURS.md](WRITING_TOURS.md) |
| look up a keyboard shortcut, gesture or command-palette action | [SHORTCUTS.md](SHORTCUTS.md) |

## Module documentation

Each engine module and library has its documentation in `Docs/Modules/`, and the measured ones link to their page in `Docs/Benchmarks/`.

| Module | Documentation | Benchmarks |
|---|---|---|
| engine overview | [Engine.md](Modules/Engine.md) | |
| `Source/Core` | [Core.md](Modules/Core.md) | [BENCHMARKS](Benchmarks/Core.md) |
| `Source/Platform` | [Platform.md](Modules/Platform.md) | |
| `Source/Profile` | [Profile.md](Modules/Profile.md) | |
| `Source/Jobs` | [Jobs.md](Modules/Jobs.md) | [BENCHMARKS](Benchmarks/Jobs.md) |
| `Source/Reflect` | [Reflect.md](Modules/Reflect.md) | |
| `Source/Undo` | [Undo.md](Modules/Undo.md) | |
| `Source/Compression` | [Compress.md](Modules/Compress.md) | |
| `Source/Graph` | [Graph.md](Modules/Graph.md) | |
| `Source/UI` | [UI.md](Modules/UI.md) | |
| `Source/Test` | [Test.md](Modules/Test.md) | |
| `Source/Material` | [Material.md](Modules/Material.md) | [BENCHMARKS](Benchmarks/Material.md) |
| `Source/Render` | [Render.md](Modules/Render.md) | [BENCHMARKS](Benchmarks/Render.md) |
| `Source/Scene` | [Scene.md](Modules/Scene.md) | [BENCHMARKS](Benchmarks/Scene.md) |
| `Tools/Metagen` | [Metagen/README.md](Metagen/README.md) | [BENCHMARKS](Metagen/BENCHMARKS.md) |
| `Tools/CodeFormat` | [Formatter.md](CodeFormat/Formatter.md) | [BENCHMARKS](../Tools/CodeFormat/Formatter/BENCHMARKS.md) |
| `Platform/Android` | [Android.md](Modules/Android.md) | |

## Tools, project and build files

Every document of the repository lives under `Docs/`; the tools and the build folders hold code and project files only.

| Subject | Documentation |
|---|---|
| all tools and scripts in `Tools/` | [Tools/README.md](Tools/README.md) |
| code generator `Tools/Metagen` | [Metagen/README.md](Metagen/README.md), [how it works](Metagen/HOW_IT_WORKS.md), [benchmarks](Metagen/BENCHMARKS.md) |
| linter `Tools/Lint` | [Lint/README.md](Lint/README.md) |
| formatter `Tools/CodeFormat` | [CodeFormat/README.md](CodeFormat/README.md), [formatter options](CodeFormat/Formatter.md), [manual test](CodeFormat/MANUAL_TEST.md) |
| style files `Tools/Style` | [Setup.md](Style/Setup.md), [Standard.md](Style/Standard.md) |
| examples scenes `Examples/` | [Examples/README.md](Examples/README.md) |
| Zig stub libraries `Cmake/Toolchain/ZigStubLibs` | [Build/ZigStubLibs.md](Build/ZigStubLibs.md) |
| contributing | [CONTRIBUTING.md](CONTRIBUTING.md) |
| third-party licences and asset credits | [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md) |
| all benchmark pages | [Benchmarks/README.md](Benchmarks/README.md) |
