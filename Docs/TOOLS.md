# Tools

PrismLab ships its own code generator, formatter and editor extension, plus Python scripts that build and test every platform.
All of them live in [Tools/](../tools/README.md) and run from the repository root unless a section says otherwise.
The Python scripts run with `python -I` (isolated mode), so nothing from the current folder or the user's site packages leaks in.

## Contents

- [metagen: the code generator](#metagen-the-code-generator)
- [codeformat: the formatter](#codeformat-the-formatter)
- [The VS Code extension](#the-vs-code-extension)
- [prismlab_cli --cache-lines](#prismlab_cli---cache-lines)
- [Build and check scripts](#build-and-check-scripts)
- [Writing your own tool](#writing-your-own-tool)

## metagen: the code generator

`metagen` reads tags in C++ headers (`META_STRUCT`, `META_ENUM`, `META_PROPERTY`, or `//[[meta::struct[...]]]` comments) and records in `.meta` files, and writes the reflection tables that [Engine/Reflect](../Engine/Reflect/README.md) loads at run time.
The same description then drives the inspector, JSON and binary documents, undo, command-line flags and the material node catalogue.

You normally never run it by hand: the build does, through one CMake call per target.

```cmake
metagen_target(my_target HEADERS Transform.h Light.h TABLES nodes.meta)
```

Key features:

- Build-time reflection from `META_STRUCT`, `META_ENUM`, `META_PROPERTY` and `.meta` tables.
- HLSL structs for GPU data: `metagen_target(... HLSL_HEADER GpuStructs.generated.hlsli)` writes every struct tagged `.Hlsl = true` into one include.
- Layout checks: the generated C++ `static_assert`s each member offset and the total size against the HLSL layout.
- Speed: 2.6 ms warm and 18.8 ms cold over 64 input files, measured in process ([BENCHMARKS.md](../tools/metagen/BENCHMARKS.md)).

By hand, for example to check that generated files are up to date:

```text
metagen --out-dir <dir> [--target <name>] [--check] [--time] <inputs...>
```

Exit codes: 0 ok, 1 stale outputs (`--check`), 2 errors (printed as `path:line:col: error: message`).
`--check` reports stale outputs and `--time` reports timings.
Outputs are cached per target.

`metagen` has its own CMake project and tests:

```powershell
cd Tools/metagen
python -I ../toolchains.py run msvc -- cmake --preset msvc
python -I ../toolchains.py run msvc -- cmake --build --preset msvc
python -I ../toolchains.py run msvc -- ctest --preset msvc
```

Read: [Tools/metagen/README.md](../tools/metagen/README.md) (tags, every option, how to add a generator), [HOW_IT_WORKS.md](../tools/metagen/HOW_IT_WORKS.md).

## codeformat: the formatter

A small, fast C++ formatter for the layout rules `clang-format` cannot express: an open parenthesis on its own line for wrapped lists of five or more arguments, trailing commas in multi-line initializers, and the other passes of the [coding standard](style/README.md).
Its settings are the YAML file `.codeformat` at the repository root, a copy of `Tools/style/.codeformat` ([Tools/style/README.md](../tools/style/README.md) lists what each key does).
The pipeline is always `clang-format`, then `codeformat`; `--clang-format` runs both in one call.

Key features: layout passes on top of `clang-format`, settings in `.codeformat`, a `--server` mode and a [VS Code extension](#the-vs-code-extension).

```powershell
codeformat -i --clang-format Source/Editor/main.cpp          # format files in place
codeformat --check --clang-format Source/Editor/main.cpp     # exit 1 when a file would change
codeformat --list-passes
```

Run it from inside the repository: the command line reads the `.codeformat` at or above the folder it runs in.

`Tools/CodeFormat` is a git submodule: run `git submodule update --init Tools/CodeFormat` after a clone or checkout.
`check.py` builds it once into `Tools/CodeFormat/formatter/build/msvc` and runs it as the `format` step.
Where no MSVC is found it builds it with GCC (MinGW on Windows) into `Tools/CodeFormat/formatter/build/gate-gcc`; that program needs `clang-format` on `PATH`, as the MSVC one does.
Differences are a warning until `--enforce-format` is given.
To build it yourself: `cd Tools/CodeFormat/formatter`, then `cmake --preset msvc` and `cmake --build --preset msvc`; its `msvc` preset uses the Visual Studio 17 2022 generator.
The program is `Tools/CodeFormat/formatter/build/msvc/Release/codeformat.exe`; it is not on `PATH`, so call it by that path or add its folder to `PATH`.
`codeformat --server` keeps one process alive for editors.
Read: [Tools/CodeFormat/formatter/README.md](../tools/CodeFormat/formatter/README.md), [Tools/style/README.md](../tools/style/README.md).

## The VS Code extension

The extension comes with the formatter: its source is in `Tools/CodeFormat/vscode`, its id is `codeformat.codeformat-cpp` (the one `.vscode/extensions.json` recommends) and its settings start with `codeformat.`.
Its initializer, tag and formatting helpers work in a project that has a `.codeformat` file, which this repository has at its root.

It sits beside clangd and adds what the code style needs:

- completion of designated initializers in declaration order (`.` inside `{ ... }`), and a command that sorts them (also on save, as a setting);
- the struct type as an inlay hint before an anonymous `{` argument;
- Format Document and Format Selection through `clang-format`, then `codeformat`, and an information mark on each range that formatting would change;
- colouring and completion inside `//[[meta::...]]` tags, and colours for a name whose `(` or `<` stands alone on the next line;
- clickable links between the learning guides in [Docs/learn](learn/README.md) and the code.

The settings `codeformat.parts.format`, `.initializers`, `.syntax` and `.lint` switch each part off.

Build and install it (Node.js and npm needed):

```powershell
cd Tools/CodeFormat/vscode
npm ci --ignore-scripts
npm run compile
npm run package                                   # writes dist/codeformat-cpp.vsix
code --install-extension dist/codeformat-cpp.vsix
```

The extension looks for `codeformat` on `PATH`; otherwise set `codeformat.codeformatPath` to the program built above.
Use only a `codeformat` built from the pinned submodule.
`npm run test:unit` runs the unit tests; `check.py` runs them too when Node and the installed packages are present.
`npm run test:host:prismlab` runs the extension on a PrismLab checkout named by `CODEFORMAT_HOST_REPO`; it opens a VS Code window, so it only runs with `CODEFORMAT_ALLOW_WINDOW=1`.
Read: [Tools/CodeFormat/vscode/README.md](../tools/CodeFormat/vscode/README.md).

The repository also has VS Code tasks and launch configurations in `.vscode/` (configure, build, test, run, debug with gdb or the Visual Studio debugger); [MANUAL_TESTING.md](MANUAL_TESTING.md#2-vs-code-extensions-tasks-and-debugging) lists them.
Every preset writes `build/<preset>/compile_commands.json`; clangd reads the one named in `.clangd`, `build/window`.
With another preset, change `CompilationDatabase` in your local `.clangd` to `build/<preset>` (do not commit it) and restart clangd.

## prismlab_cli --cache-lines

Reports how the rows of reflected structs use cache lines.
It reads the generated reflection tables, so it needs no instance and measures nothing at run time.
Rows are assumed to lie back to back in an array that starts on a line boundary.

```text
prismlab_cli --cache-lines <type name part | all> [--cache-line-bytes <bytes>]
```

```powershell
build/msvc/bin/Debug/prismlab_cli.exe --cache-lines all                              # one line per struct
build/msvc/bin/Debug/prismlab_cli.exe --cache-lines render::                         # matching structs and their fields
build/msvc/bin/Debug/prismlab_cli.exe --cache-lines render:: --cache-line-bytes 128  # 128 B lines instead of 64 B
```

- Per struct: row size (B), lines per row, rows per line, straddling rows (%) and other bytes (padding and members that are not reflected).
- Per field, with a name filter: offset (B), size (B) and the cache lines it crosses; arrays and vectors also show elements per line.
- Coverage: reflected structs of the modules the program links (command line, material, renderer core, scene); editor types are not included.
- Exit code 1 when no struct matches.

Read: [Engine/Reflect/README.md](../Engine/Reflect/README.md#cache-line-report).

## Build and check scripts

The two main gates:

```powershell
python -I Tools/check.py --fast                      # configure, build and test the default compiler
python -I Tools/check.py --compilers all             # every installed compiler
python -I Tools/check.py --fast --require gpu,dxc    # fail instead of skipping GPU and shader tests
python -I Tools/sanitize.py                          # all three sanitizer presets
```

`check.py` runs the Android and OpenHarmony tool unit tests ([test_android.py](../tools/test_android.py), [test_ohos.py](../tools/test_ohos.py)) in its `tools` step.
`sanitize.py` configures, builds and runs every stress and fuzz test under `msvc-asan` (Windows), `linux-clang-asan-ubsan` and `linux-clang-tsan` (WSL).
A missing toolchain fails the run unless `--allow-missing` is given.

`check_layers.py` reads every `CMakeLists.txt` and `*.cmake` file (not `ThirdParty/` or build folders) and rejects a library that links a higher layer of [layers.toml](../tools/layers.toml), or that has no layer entry.
It runs in `check.py` and as the CTest `prismlab_check_layers`.

```powershell
python -I Tools/check_layers.py              # check the tree
python -I Tools/check_layers.py --selftest   # prove violations are detected, then check the tree
```

`ohos.py` runs an existing OpenHarmony build on an emulator; it does not build.
`--shaders` names the shaders folder of a desktop build.

```powershell
python -I Tools/ohos.py run --build <build folder> --shaders <folder> --abi x86_64   # capability and golden checks
python -I Tools/ohos.py app --build <build folder> --shaders <folder> --abi x86_64   # pack, sign, install and start the editor
```

`--abi` is `arm64-v8a` or `x86_64` and must agree with the build folder's `OHOS_ARCH`.
`app` needs a build made with `-DPRISMLAB_OHOS_APP=ON` and the settings listed at the top of [ohos.py](../tools/ohos.py).


| Script | What it does |
|---|---|
| [check.py](../tools/check.py) | configure, build, test, smoke run and manifest check per preset, plus format, lint, tools, SPIR-V and the standalone engine; prints a table ([TESTING.md](TESTING.md#the-check-script)) |
| [toolchains.py](../tools/toolchains.py) | `list` the presets and their compilers; `run <preset> -- <command>` in a preset's environment; `host-metagen` for cross builds ([BUILDING.md](BUILDING.md#presets)) |
| [deps.py](../tools/deps.py) | `status`, `init`, `pin`, `bump` and `link` for the pinned submodules in `deps.tsv` |
| [compile_shaders.py](../tools/compile_shaders.py) | HLSL to DXIL and SPIR-V with DXC; run by the build |
| [android.py](../tools/android.py) | `doctor`, `host`, `build`, `run`, `render`, `show` and `stop` for Android ([BUILDING.md](BUILDING.md#android)) |
| [ohos.py](../tools/ohos.py) | `run` and `app` on an OpenHarmony emulator, with `--abi arm64-v8a` or `x86_64` |
| [scene_screenshots.py](../tools/scene_screenshots.py) | every editor scene rendered headless for the given presets, into `build/screenshots` |
| [sanitize.py](../tools/sanitize.py) | the AddressSanitizer, UBSan and ThreadSanitizer builds on the stress and fuzz tests |
| [check_layers.py](../tools/check_layers.py) | no target links a target of a higher layer ([layers.toml](../tools/layers.toml)) |
| [check_integration.py](../tools/check_integration.py) | no code bypasses the job system, the reflection registry or the other shared systems ([rules](../tools/integration_rules)) |
| [check_comment_identifiers.py](../tools/check_comment_identifiers.py) | every `m_Name` in a header comment exists in the code |
| [check_reflected_types.py](../tools/check_reflected_types.py) | every `*Settings`, `*Desc`, `*Stats` and `*Options` struct is reflected |
| [check_doc_links.py](../tools/check_doc_links.py) | the links of the learning guides resolve and still name the code they point at |
| [test_memory_cap.py](../tools/test_memory_cap.py) | runs one command with a cap on its committed memory (the CTest launcher on Windows) |
| [window_watch.py](../tools/window_watch.py) | logs every window a command and its children open; the check run fails on any |
| [symbolize_crash.py](../tools/symbolize_crash.py) | turns a crash file from `Engine/Platform` into function names |
| [vsdev.cmd](../tools/vsdev.cmd) | loads the Visual Studio build environment and runs the command given after it (`Tools\vsdev.cmd cmake --preset msvc`) |

Every lint script except `check_doc_links.py` has `--selftest`; `check_layers`, `check_integration` and `check_reflected_types` also run in CTest as `prismlab_<script>`.
[Tools/README.md](../tools/README.md) has more details on several of them.

## Writing your own tool

- A Python tool goes in `Tools/`, loads [tool_common.py](../tools/tool_common.py) by path the way the others do (isolated mode keeps `Tools/` off `sys.path`), opens files with an explicit `encoding="utf-8"`, and carries a usage docstring.
- A lint that should run on every check gets a `--selftest`, a CTest entry beside the others in the root `CMakeLists.txt`, and a call in `check.py`'s `lint` step.
- A generator for reflected data is a metagen generator: see "Make your own" in [Tools/metagen/README.md](../tools/metagen/README.md).
