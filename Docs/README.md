# PrismLab documentation

Pick your task and follow the link.
Every document of the repository lives under [Docs/](.), except the top-level README, the README of the VS Code extension in [Tools/CodeFormat/VSCode/](../Tools/CodeFormat/VSCode), and the short notes and licence files beside each vendored library in [ThirdParty/](../ThirdParty).

## First steps

Read these in order the first time:

1. [The top-level README](../README.md): what PrismLab is, and a short quick start.
2. [BUILDING.md](BUILDING.md): install the tools and build for your platform.
3. [RUNNING.md](RUNNING.md):
   run the editor, take screenshots, use the command-line tools.
4. [TROUBLESHOOTING.md](TROUBLESHOOTING.md): fix an error.

## Use it

- [GettingStarted.md](GettingStarted.md): the short guide that ships with the editor: start, open a sample, your own model, export, where settings go.
- [Videos.md](Videos.md): tutorials, materials built step by step and full walkthroughs.
- [RUNNING.md](RUNNING.md): scenes, headless modes, every flag of `PrismLabEditor`, `PrismLabRender` and `PrismLabCLI`, profiling.
- [EDITOR_FEATURES.md](EDITOR_FEATURES.md):
  every keyboard shortcut, gesture and command of the editor.
- [Examples/README.md](Examples/README.md): the example material graphs in [Examples/](../Examples); five of the saved documents in [Samples/](../Samples) are the same materials for the editor.
- [PLATFORM_STATUS.md](PLATFORM_STATUS.md): what runs on which platform.
- [RELEASE_NOTES.md](RELEASE_NOTES.md): what each release holds and what it fixed.
- [WRITING_TOURS.md](WRITING_TOURS.md): write a guided tour for the editor.

## Test and release

- [TESTING.md](TESTING.md):
  [Tools/Check.py](../Tools/Check.py) and its flags, CTest, writing tests, GPU tests, golden images, sanitizers, benchmarks, CI and releases.
- [MANUAL_TESTING.md](MANUAL_TESTING.md): try every feature by hand, with pictures to compare.
- [PERFORMANCE.md](PERFORMANCE.md): the current build time, memory, frame time and throughput.
- [Benchmarks/README.md](Benchmarks/README.md): every benchmark page.
- [CONTRIBUTING.md](CONTRIBUTING.md): the short route from a change to a commit.

## Understand and extend it

- [ARCHITECTURE.md](ARCHITECTURE.md):
  how the code is layered and who owns what, with a tour of each layer and the reusable engine modules.
- [RenderingWalkthrough.md](RenderingWalkthrough.md):
  follow one mesh and material through import, tables, culling, the frame graph and the backends to the pixel on screen.
- [Learn/README.md](Learn/README.md): learn one part of the code step by step.
- [Style/README.md](Style/README.md):
  the coding standard, as code that compiles and runs as a test.
- [Editor setup](BUILDING.md#10-editor-setup-vs-code-and-zed):
  VS Code and Zed: extensions, tasks, debugging and formatting.
- [TOOLS.md](TOOLS.md): the code generator, the formatter and the VS Code extension.

## Module documentation

Each engine module and library has its page in [Docs/Modules/](Modules).
The measured ones also have a benchmark page in [Docs/Benchmarks/](Benchmarks).

- Engine overview: [the reusable engine modules](ARCHITECTURE.md#the-reusable-engine-modules).
- [Source/Core](../Source/Core): [Core.md](Modules/Core.md), [benchmarks](Benchmarks/Core.md).
- [Source/Platform](../Source/Platform): [Platform.md](Modules/Platform.md).
- [Source/Profile](../Source/Profile): [Profile.md](Modules/Profile.md).
- [Source/Jobs](../Source/Jobs): [Jobs.md](Modules/Jobs.md), [benchmarks](Benchmarks/Jobs.md).
- [Source/Reflect](../Source/Reflect): [Reflect.md](Modules/Reflect.md).
- [Source/Undo](../Source/Undo): [Undo.md](Modules/Undo.md).
- [Source/Compression](../Source/Compression): [Compress.md](Modules/Compress.md).
- [Source/Graph](../Source/Graph): [Graph.md](Modules/Graph.md).
- [Source/UI](../Source/UI): [UI.md](Modules/UI.md).
- [Source/Test](../Source/Test): [Writing tests](TESTING.md#writing-tests).
- [Source/Material](../Source/Material): [Material.md](Modules/Material.md), [benchmarks](Benchmarks/Material.md).
- [Source/Render](../Source/Render): [Render.md](Modules/Render.md), [benchmarks](Benchmarks/Render.md).
- [Source/Scene](../Source/Scene): [Scene.md](Modules/Scene.md), [benchmarks](Benchmarks/Scene.md).
- [Platform/Android](../Platform/Android): [Android.md](Modules/Android.md).

## Tools, project and build files

- All tools and scripts in [Tools/](../Tools): [TOOLS.md](TOOLS.md).
- Code generator [Tools/Metagen](../Tools/Metagen): [Metagen/README.md](Metagen/README.md), [how it works](Metagen/HOW_IT_WORKS.md), [benchmarks](Metagen/BENCHMARKS.md).
- Linter [Tools/Lint](../Tools/Lint): [Lint/README.md](Lint/README.md).
- Formatter [Tools/CodeFormat](../Tools/CodeFormat): [CodeFormat/README.md](CodeFormat/README.md), [formatter options](CodeFormat/Formatter.md), [manual test](MANUAL_TESTING.md#formatter-and-vs-code-extension), [benchmarks](CodeFormat/BENCHMARKS.md).
- Style files in [Tools/Style](../Tools/Style): [the style options](CodeFormat/README.md#style-options-of-this-repository).
- Zig stub libraries in [Cmake/Toolchain/ZigStubLibs](../Cmake/Toolchain/ZigStubLibs): [zig stub libraries](BUILDING.md#zig-stub-libraries).
- Third-party licences and asset credits: [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).
