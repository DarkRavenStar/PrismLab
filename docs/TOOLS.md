# Tools

PrismLab ships its own code generator, formatter and editor extension, plus Python scripts that build and test every platform.
All of them live in [tools/](../tools/README.md) and run from the repository root unless a section says otherwise.
The Python scripts run with `python -I` (isolated mode), so nothing from the current folder or the user's site packages leaks in.

## Contents

- [metagen: the code generator](#metagen-the-code-generator)
- [codeformat: the formatter](#codeformat-the-formatter)
- [The VS Code extension](#the-vs-code-extension)
- [Build and check scripts](#build-and-check-scripts)
- [Writing your own tool](#writing-your-own-tool)

## metagen: the code generator

`metagen` reads tags in C++ headers (`META_STRUCT`, `META_ENUM`, `META_PROPERTY`, or `//[[meta::struct[...]]]` comments) and records in `.meta` files, and writes the reflection tables that [Engine/Reflect](../Engine/Reflect/README.md) loads at run time.
The same description then drives the inspector, JSON and binary documents, undo, command-line flags, entity store component rows and the material node catalogue.

You normally never run it by hand: the build does, through one CMake call per target.

```cmake
metagen_target(my_target HEADERS Transform.h Light.h TABLES nodes.meta)
```

By hand, for example to check that generated files are up to date:

```text
metagen --out-dir <dir> [--target <name>] [--check] [--time] <inputs...>
```

Exit codes: 0 ok, 1 stale outputs (`--check`), 2 errors (printed as `path:line:col: error: message`).
Outputs are cached per target, so a warm run of the whole repository takes milliseconds ([BENCHMARKS.md](../tools/metagen/BENCHMARKS.md)).

`metagen` has its own CMake project and tests:

```powershell
cd tools/metagen
python -I ../toolchains.py run msvc -- cmake --preset msvc
python -I ../toolchains.py run msvc -- cmake --build --preset msvc
python -I ../toolchains.py run msvc -- ctest --preset msvc
```

Read: [tools/metagen/README.md](../tools/metagen/README.md) (tags, every option, how to add a generator), [HOW_IT_WORKS.md](../tools/metagen/HOW_IT_WORKS.md), [RUNTIME_VARIANTS.md](../tools/metagen/RUNTIME_VARIANTS.md).

## codeformat: the formatter

A small, fast C++ formatter for the layout rules `clang-format` cannot express: an open parenthesis on its own line for wrapped lists of five or more arguments, trailing commas in multi-line initializers, and the other passes of the [coding standard](style/README.md).
Its settings are the YAML file `.codeformat` at the repository root, a copy of `tools/style/.codeformat` ([tools/style/README.md](../tools/style/README.md) lists what each key does).
The pipeline is always `clang-format`, then `codeformat`; `--clang-format` runs both in one call.

```powershell
codeformat -i --clang-format Source/Editor/main.cpp          # format files in place
codeformat --check --clang-format Source/Editor/main.cpp     # exit 1 when a file would change
codeformat --list-passes
```

Run it from inside the repository: the command line reads the `.codeformat` at or above the folder it runs in.

`tools/CodeFormat` is a git submodule: run `git submodule update --init tools/CodeFormat` after a clone or checkout.
`check.py` builds it once into `tools/CodeFormat/formatter/build/msvc` and runs it as the `format` step.
Differences are a warning until `--enforce-format` is given.
To build it yourself: `cd tools/CodeFormat/formatter`, then `cmake --preset msvc` and `cmake --build --preset msvc`; its `msvc` preset uses the Visual Studio 17 2022 generator.
The program is `tools/CodeFormat/formatter/build/msvc/Release/codeformat.exe`; it is not on `PATH`, so call it by that path or add its folder to `PATH`.
`codeformat --server` keeps one process alive for editors.
Read: [tools/CodeFormat/formatter/README.md](../tools/CodeFormat/formatter/README.md), [tools/style/README.md](../tools/style/README.md).

## The VS Code extension

The extension comes with the formatter: its source is in `tools/CodeFormat/vscode`, its id is `codeformat.codeformat-cpp` (the one `.vscode/extensions.json` recommends) and its settings start with `codeformat.`.
Its initializer, tag and formatting helpers work in a project that has a `.codeformat` file, which this repository has at its root.

It sits beside clangd and adds what the code style needs:

- completion of designated initializers in declaration order (`.` inside `{ ... }`), and a command that sorts them (also on save, as a setting);
- the struct type as an inlay hint before an anonymous `{` argument;
- Format Document and Format Selection through `clang-format`, then `codeformat`, and an information mark on each range that formatting would change;
- colouring and completion inside `//[[meta::...]]` tags, and colours for a name whose `(` or `<` stands alone on the next line;
- clickable links between the learning guides in [docs/learn](learn/README.md) and the code.

The settings `codeformat.parts.format`, `.initializers`, `.syntax` and `.lint` switch each part off.

Build and install it (Node.js and npm needed):

```powershell
cd tools/CodeFormat/vscode
npm ci --ignore-scripts
npm run compile
New-Item -ItemType Directory -Force dist          # the package script does not create it
npm run package                                   # writes dist/codeformat-cpp.vsix
code --install-extension dist/codeformat-cpp.vsix
```

The extension looks for `codeformat` on `PATH`; otherwise set `codeformat.codeformatPath` to the program built above.
A `codeformat` built before the YAML settings file reads it without any warning and applies its own default rules, so use only a build from the pinned submodule.
If the extension `prismlab.prismlab-cpp` is still installed, remove it with `code --uninstall-extension prismlab.prismlab-cpp`; its `prismlabCpp.` settings are still read where the `codeformat.` one is not set.
`npm run test:unit` runs the unit tests; `check.py` runs them too when Node and the installed packages are present.
`npm run test:host:prismlab` runs the extension on a PrismLab checkout named by `CODEFORMAT_HOST_REPO`; it opens a VS Code window, so it only runs with `CODEFORMAT_ALLOW_WINDOW=1`.
Read: [tools/CodeFormat/vscode/README.md](../tools/CodeFormat/vscode/README.md).

The repository also has VS Code tasks and launch configurations in `.vscode/` (configure, build, test, run, debug with gdb or the Visual Studio debugger); [MANUAL_TESTING.md](MANUAL_TESTING.md#2-vs-code-tasks-terminal--run-task) lists them.
Every preset writes `build/<preset>/compile_commands.json`; clangd reads the one named in `.clangd`, `build/window`.
With another preset, change `CompilationDatabase` in your local `.clangd` to `build/<preset>` (do not commit it) and restart clangd.

## Build and check scripts

| Script | What it does |
|---|---|
| [check.py](../tools/check.py) | configure, build, test, smoke run and manifest check per preset, plus format, lint, tools, SPIR-V and the standalone engine; prints a table ([TESTING.md](TESTING.md#the-check-script)) |
| [toolchains.py](../tools/toolchains.py) | `list` the presets and their compilers; `run <preset> -- <command>` in a preset's environment; `host-metagen` for cross builds ([BUILDING.md](BUILDING.md#presets)) |
| [deps.py](../tools/deps.py) | `status`, `init`, `pin`, `bump` and `link` for the pinned submodules in `deps.tsv` |
| [compile_shaders.py](../tools/compile_shaders.py) | HLSL to DXIL and SPIR-V with DXC; run by the build |
| [android.py](../tools/android.py) | `doctor`, `host`, `build`, `run` and `render` for Android ([BUILDING.md](BUILDING.md#android)) |
| [scene_screenshots.py](../tools/scene_screenshots.py) | every editor scene rendered headless for the given presets, into `build/screenshots` |
| [sanitize.py](../tools/sanitize.py) | the AddressSanitizer, UBSan and ThreadSanitizer builds on the stress and fuzz tests |
| [check_layers.py](../tools/check_layers.py) | no target links a target of a higher layer ([layers.toml](../tools/layers.toml)) |
| [check_integration.py](../tools/check_integration.py) | no code bypasses the job system, the reflection registry or the other shared systems ([rules](../tools/integration_rules)) |
| [check_comment_identifiers.py](../tools/check_comment_identifiers.py) | every `m_Name` in a header comment exists in the code |
| [check_reflected_types.py](../tools/check_reflected_types.py) | every `*Settings`, `*Desc`, `*Stats` and `*Options` struct is reflected |
| [test_memory_cap.py](../tools/test_memory_cap.py) | runs one command with a cap on its committed memory (the CTest launcher on Windows) |
| [window_watch.py](../tools/window_watch.py) | logs every window a command and its children open; the check run fails on any |
| [symbolize_crash.py](../tools/symbolize_crash.py) | turns a crash file from `Engine/Platform` into function names |
| [vsdev.cmd](../tools/vsdev.cmd) | loads the Visual Studio build environment and runs the command given after it (`tools\vsdev.cmd cmake --preset msvc`) |

Every lint script has `--selftest`; `check_layers`, `check_integration` and `check_reflected_types` also run in CTest as `prismlab_<script>`.
[tools/README.md](../tools/README.md) has the details of each.

## Writing your own tool

- A Python tool goes in `tools/`, loads [tool_common.py](../tools/tool_common.py) by path the way the others do (isolated mode keeps `tools/` off `sys.path`), opens files with an explicit `encoding="utf-8"`, and carries a usage docstring.
- A lint that should run on every check gets a `--selftest`, a CTest entry beside the others in the root `CMakeLists.txt`, and a call in `check.py`'s `lint` step.
- A generator for reflected data is a metagen generator: see "Make your own" in [tools/metagen/README.md](../tools/metagen/README.md).
