# PrismLab documentation

This page is the map of the documentation.
Find the task you have, and follow the link; each page links on to its detail.
Every document of the repository lives under `Docs/`, except the top-level README, the README of the VS Code extension in `Tools/CodeFormat/vscode/`, and the short notes and licence files beside each vendored library in `ThirdParty/`; the tools and the build folders hold code and project files only.

## First steps

Read these in order the first time:

1. [The top-level README](../README.md): what PrismLab is, and a short quick start.
2. [BUILDING.md](BUILDING.md): install the tools and build for your platform.
3. [RUNNING.md](RUNNING.md):
   run the editor, take screenshots, use the command-line tools.
4. [TROUBLESHOOTING.md](TROUBLESHOOTING.md): fix an error.

## Use it

- [RUNNING.md](RUNNING.md): scenes, headless modes, every flag of `prismlab_editor`, `prismlab_render` and `prismlab_cli`, profiling.
- [SHORTCUTS.md](SHORTCUTS.md):
  look up a keyboard shortcut, gesture or command-palette action.
- [EDITOR_FEATURES.md](EDITOR_FEATURES.md): which editor controls and gestures a test covers.
- [Examples/README.md](Examples/README.md): the example material graphs in `Examples/`.
- [PLATFORM_STATUS.md](PLATFORM_STATUS.md): what runs on which platform.
- [WRITING_TOURS.md](WRITING_TOURS.md): write a guided tour for the editor.

## Test and release

- [TESTING.md](TESTING.md):
  `Tools/Check.py` and its flags, CTest, GPU tests, golden images, sanitizers, benchmarks.
- [MANUAL_TESTING.md](MANUAL_TESTING.md): try every feature by hand, with pictures to compare.
- [CI.md](CI.md):
  what the continuous integration builds and publishes, and running it offline.
- [Benchmarks/README.md](Benchmarks/README.md): every benchmark page.
- [CONTRIBUTING.md](CONTRIBUTING.md): the short route from a change to a commit.

## Understand and extend it

- [ARCHITECTURE.md](ARCHITECTURE.md): how the code is layered and who owns what.
- [RenderingWalkthrough.md](RenderingWalkthrough.md): follow one mesh and material through import, tables, culling, the frame graph and the backends to the pixel on screen.
- [ENGINE_LAYERS.md](ENGINE_LAYERS.md):
  use one engine layer in your own code; each layer has an example and a link to its module page.
- [Learn/README.md](Learn/README.md): learn one part of the code step by step.
- [Style/README.md](Style/README.md):
  the coding standard, as code that compiles and runs as a test.
- [IDE_SETUP.md](IDE_SETUP.md): VS Code and Zed: extensions, tasks, debugging and formatting.
- [TOOLS.md](TOOLS.md): the code generator, the formatter and the VS Code extension.

## Module documentation

Each engine module and library has its page in `Docs/Modules/`.
The measured ones also have a benchmark page in `Docs/Benchmarks/`.

- Engine overview: [Engine.md](Modules/Engine.md).
- `Source/Core`: [Core.md](Modules/Core.md), [benchmarks](Benchmarks/Core.md).
- `Source/Platform`: [Platform.md](Modules/Platform.md).
- `Source/Profile`: [Profile.md](Modules/Profile.md).
- `Source/Jobs`: [Jobs.md](Modules/Jobs.md), [benchmarks](Benchmarks/Jobs.md).
- `Source/Reflect`: [Reflect.md](Modules/Reflect.md).
- `Source/Undo`: [Undo.md](Modules/Undo.md).
- `Source/Compression`: [Compress.md](Modules/Compress.md).
- `Source/Graph`: [Graph.md](Modules/Graph.md).
- `Source/UI`: [UI.md](Modules/UI.md).
- `Source/Test`: [Test.md](Modules/Test.md).
- `Source/Material`: [Material.md](Modules/Material.md), [benchmarks](Benchmarks/Material.md).
- `Source/Render`: [Render.md](Modules/Render.md), [benchmarks](Benchmarks/Render.md).
- `Source/Scene`: [Scene.md](Modules/Scene.md), [benchmarks](Benchmarks/Scene.md).
- `Platform/Android`: [Android.md](Modules/Android.md).

## Tools, project and build files

- All tools and scripts in `Tools/`: [Tools/README.md](Tools/README.md).
- Code generator `Tools/Metagen`: [Metagen/README.md](Metagen/README.md), [how it works](Metagen/HOW_IT_WORKS.md), [benchmarks](Metagen/BENCHMARKS.md).
- Linter `Tools/Lint`: [Lint/README.md](Lint/README.md).
- Formatter `Tools/CodeFormat`: [CodeFormat/README.md](CodeFormat/README.md), [formatter options](CodeFormat/Formatter.md), [manual test](CodeFormat/MANUAL_TEST.md), [benchmarks](CodeFormat/BENCHMARKS.md).
- Style files in `Tools/Style`: [Setup.md](Style/Setup.md), [Standard.md](Style/Standard.md).
- Zig stub libraries in `Cmake/Toolchain/ZigStubLibs`: [Build/ZigStubLibs.md](Build/ZigStubLibs.md).
- Third-party licences and asset credits: [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).
