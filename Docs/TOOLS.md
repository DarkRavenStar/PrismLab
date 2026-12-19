# Tools

This page describes the developer tools of the repository: the code generator, the formatter, the editor extension and the Python scripts that build and test every platform.
It is for a contributor who wants to run one of them or add a new one.
All of them live in [Tools/](../Tools/) and run from the repository root unless a section says otherwise.
The Python scripts run with `python -I` (isolated mode), so nothing from the current folder or the user's site packages leaks in.

## Contents

- [metagen: the code generator](#metagen-the-code-generator)
- [Tools/bin: the built tools](#toolsbin-the-built-tools)
- [codeformat: the formatter](#codeformat-the-formatter)
- [The VS Code extension](#the-vs-code-extension)
- [prismlab_cli --cache-lines](#prismlab_cli---cache-lines)
- [Build and check scripts](#build-and-check-scripts)
- [Script reference](#script-reference)
- [Writing your own tool](#writing-your-own-tool)

## metagen: the code generator

`metagen` reads tags in C++ headers (`META_STRUCT`, `META_ENUM`, `META_PROPERTY`, or `//[[meta::struct[...]]]` comments) and records in `.meta` files, and writes the reflection tables that [Source/Reflect](Modules/Reflect.md) loads at run time.
The same description then drives the inspector, JSON and binary documents, undo, command-line flags and the material node catalogue.

You normally never run it by hand: the build does, through one CMake call per target.

```cmake
metagen_target(my_target HEADERS Transform.h Light.h TABLES nodes.meta)
```

Key features:

- Build-time reflection from `META_STRUCT`, `META_ENUM`, `META_PROPERTY` and `.meta` tables.
- HLSL structs for GPU data: `metagen_target(... HLSL_HEADER GpuStructs.generated.hlsli)` writes every struct tagged `.Hlsl = true` into one include.
- Layout checks: the generated C++ `static_assert`s each member offset and the total size against the HLSL layout.
- Speed: 2.6 ms warm and 18.8 ms cold over 64 input files, and about 175 to 182 ms warm for 2000 synthetic headers, measured in process ([BENCHMARKS.md](Metagen/BENCHMARKS.md)).

By hand, for example to check that generated files are up to date:

```text
metagen --out-dir <dir> [--target <name>] [--check] [--time] <inputs...>
```

Exit codes: 0 ok, 1 stale outputs (`--check`), 2 errors (printed as `path:line:col: error: message`).
`--check` reports stale outputs and `--time` reports timings.
Outputs are cached per target.

`metagen` has its own CMake project and tests:

```powershell
cd Tools/Metagen
python -I ../toolchains.py run msvc -- cmake --preset msvc
python -I ../toolchains.py run msvc -- cmake --build --preset msvc
python -I ../toolchains.py run msvc -- ctest --preset msvc
```

Read: [Metagen/README.md](Metagen/README.md) (tags, every option, how to add a generator) and [Metagen/HOW_IT_WORKS.md](Metagen/HOW_IT_WORKS.md).

## Tools/bin: the built tools

A Release build of `Tools/CodeFormat/Formatter` or `Tools/Lint` copies its program into `Tools/bin/` (`codeformat.exe`, `prismlab_lint.exe`).
The folder is git-ignored and sits outside every `build/` folder, so deleting `build/` (or `Tools/*/build/`) keeps the tools.
[format.py](../Tools/format.py) and [lint.py](../Tools/lint.py) look in `Tools/bin/` first and use a copy there only when it is newer than its sources; otherwise they fall back to the build folders.

```powershell
# from the repository root
cd Tools/CodeFormat/Formatter; cmake --preset msvc; cmake --build --preset msvc --config Release; cd ../../..   # Tools/bin/codeformat.exe
cd Tools/Lint; cmake --preset msvc; cmake --build --preset msvc; cd ../..                                       # Tools/bin/prismlab_lint.exe
```

`-DCODEFORMAT_TOOLS_BIN_DIR=` or `-DPRISMLINT_TOOLS_BIN_DIR=` (empty) turns the copy off; a Debug build never copies.

## codeformat: the formatter

A small, fast C++ formatter for the layout rules `clang-format` cannot express: an open parenthesis on its own line for wrapped call and declaration lists, trailing commas in multi-line initializers, and the other passes of the [coding standard](Style/README.md).
Its settings are the YAML file `.codeformat` at the repository root, a copy of `Tools/Style/.codeformat` ([Style/Setup.md](Style/Setup.md) lists what each key does).
The pipeline is always `clang-format`, then `codeformat`; `--clang-format` runs both in one call.

Key features: layout passes on top of `clang-format`, settings in `.codeformat`, a `--server` mode and a [VS Code extension](#the-vs-code-extension).

```powershell
codeformat -i --clang-format Source/Editor/main.cpp          # format files in place
codeformat --check --clang-format Source/Editor/main.cpp     # exit 1 when a file would change
codeformat --list-passes
```

Run it from inside the repository: the command line reads the `.codeformat` at or above the folder it runs in.

`Tools/CodeFormat` is vendored in the repository.
`check.py` builds it once into `Tools/CodeFormat/Formatter/build/msvc` and runs it as the `format` step.
Where no MSVC is found it builds it with GCC (MinGW on Windows) into `Tools/CodeFormat/Formatter/build/gate-gcc`; that program needs `clang-format` on `PATH`, as the MSVC one does.
Differences fail the check by default; `--no-enforce-format` reports them as warnings.
To build it yourself: `cd Tools/CodeFormat/Formatter`, then `cmake --preset msvc` and `cmake --build --preset msvc`; its `msvc` preset uses the Visual Studio 17 2022 generator.
The program is `Tools/CodeFormat/Formatter/build/msvc/Release/codeformat.exe`, and a copy in [Tools/bin](#toolsbin-the-built-tools); neither is on `PATH`, so call it by path or add the folder to `PATH`.
`codeformat --server` keeps one process alive for editors.
Read: [CodeFormat/Formatter.md](CodeFormat/Formatter.md) and [Style/Setup.md](Style/Setup.md).

## The VS Code extension

The formatting rules come from two files at the repository root: `.clang-format` and `.codeformat`.
Raw `clang-format` cannot lay out what `codeformat` adds (for example an open parenthesis on its own line), so formatting a file with the C/C++ extension's built-in formatter gives text that `check.py` then flags.
Use one of the three workflows below; all of them run `clang-format` and then `codeformat`.

`Exclude: [ "ThirdParty", "build", "Golden", "Malformed" ]` in `.codeformat` lists folders whose files are never formatted.
A file with one of those names as a path segment, such as `ThirdParty/foo/bar.cpp`, is left untouched by the command line, `--server`, `Tools/format.py` and the extension; `Source/Render/Foo.cpp` is formatted as usual.
The extension makes no edits to an excluded file, unless a `.clang-format` of its own sits below the excluded folder: then plain `clang-format` with that style is used.

### 1. Format on save with codeformat-cpp.vsix

1. Get `codeformat-cpp.vsix`: download it from the GitHub Release of the repository, or build it: `cd Tools/CodeFormat/vscode`, then `npm ci --ignore-scripts`, `npm run compile`, `npm run test:unit` and `npm run package` (the file is `dist/codeformat-cpp.vsix`; `node_modules`, `out` and `dist` are not committed).
2. Install it: `code --install-extension codeformat-cpp.vsix`, then reload VS Code.
3. Build `codeformat` once (`python -IB Tools/format.py --all --check` does it) and put `Tools/CodeFormat/Formatter/build/msvc/Release` on `PATH`, or set `codeformat.codeformatPath`; `clang-format` must be on `PATH` or set in `codeformat.clangFormatPath`.
4. `.vscode/settings.json` already sets `"editor.defaultFormatter": "codeformat.codeformat-cpp"` and `"editor.formatOnSave": true` for `[cpp]` and `[c]`, so saving any first-party file formats it automatically while leaving `ThirdParty/` untouched.

### 2. Run on save with any editor that has a run-on-save extension

With the `pucelle.run-on-save` extension, add this to your user settings (or `.vscode/settings.json`):

```jsonc
"runOnSave.commands": [
    {
        "match": "\\.(h|cpp|inl|hlsl|hlsli)$",
        "command": "python -IB ${workspaceFolder}/Tools/format.py --file ${file}",
        "runIn": "backend"
    }
]
```

### 3. Command line, any IDE

```
python -IB Tools/format.py --file Source/Render/Foo.cpp   # one or more files (repeat --file)
python -IB Tools/format.py --staged                       # staged first-party files; stage them again afterwards
python -IB Tools/format.py --all                          # every file the check.py format step covers
python -IB Tools/format.py --all --check                  # change nothing; exit 1 when a file needs formatting
```

The VS Code tasks `prismlab: format active file` and `prismlab: format all` run the first and third command.
`Tools/format.py` finds `clang-format` and builds `codeformat` the way `check.py` does; `python -IB Tools/format.py --selftest` checks the script itself.

## VS Code tasks and clangd

The repository includes VS Code tasks and launch configurations in `.vscode/` (configure, build, test, run, debug with gdb or the Visual Studio debugger); [MANUAL_TESTING.md](MANUAL_TESTING.md#2-vs-code-extensions-tasks-and-debugging) lists them.
`.clangd` reads `compile_commands.json` from the repository root (`CompilationDatabase: .`).
`python -IB Tools/gen_compile_commands.py` writes it without creating a build folder; `--preset <preset>` or `--from-build <folder>` take the commands from a preset or an existing build, and the VS Code task *ensure compile_commands.json* runs it with `--if-missing` when the folder opens.
Restart clangd after the file changes.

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

Read: [the Reflect module page](Modules/Reflect.md#cache-line-report).

## Build and check scripts

The two main gates:

```powershell
python -I Tools/check.py --fast                      # configure, build and test the default compiler
python -I Tools/check.py --compilers all             # every installed compiler
python -I Tools/check.py --fast --require gpu,dxc    # fail instead of skipping GPU and shader tests
python -I Tools/sanitize.py                          # all three sanitizer presets
```

`check.py` runs the Android, OpenHarmony and window-size tool unit tests ([test_android.py](../Tools/test_android.py), [test_ohos.py](../Tools/test_ohos.py), [test_window_size.py](../Tools/test_window_size.py)) in its `tools` step.
`sanitize.py` configures, builds and runs every stress and fuzz test under `msvc-asan` (Windows), `linux-clang-asan-ubsan` and `linux-clang-tsan` (WSL).
A missing toolchain fails the run unless `--allow-missing` is given.

`check_layers.py` reads every `CMakeLists.txt` and `*.cmake` file (not `ThirdParty/` or build folders) and rejects a library that links a higher layer of [layers.toml](../Tools/layers.toml), or that has no layer entry.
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
`app` needs a build made with `-DPRISMLAB_OHOS_APP=ON` and the settings listed at the top of [ohos.py](../Tools/ohos.py).

## Script reference

| Script | What it does |
|---|---|
| [check.py](../Tools/check.py) | configure, build, test, smoke run and manifest check per preset, plus format, lint, tools and SPIR-V; prints a table ([TESTING.md](TESTING.md#the-check-script)) |
| [toolchains.py](../Tools/toolchains.py) | `list` the presets and their compilers; `run <preset> -- <command>` in a preset's environment; `host-metagen` for cross builds ([BUILDING.md](BUILDING.md#presets)) |
| [deps.py](../Tools/deps.py) | `status`, `init`, `pin`, `bump` and `link` for the pinned submodules in `deps.tsv` |
| [compile_shaders.py](../Tools/compile_shaders.py) | HLSL to DXIL and SPIR-V with DXC; run by the build |
| [android.py](../Tools/android.py) | `doctor`, `host`, `build`, `run`, `render`, `show` and `stop` for Android ([BUILDING.md](BUILDING.md#7-android)) |
| [ohos.py](../Tools/ohos.py) | `run` and `app` on an OpenHarmony emulator, with `--abi arm64-v8a` or `x86_64` |
| [gen_compile_commands.py](../Tools/gen_compile_commands.py) | writes `compile_commands.json` at the repository root for clangd, from a preset or an existing build |
| [run_editor.py](../Tools/run_editor.py) | fetches missing submodules, configures if needed and builds the editor (`--preset msvc\|clang-cl\|window` on Windows, `--release`), and starts it with `--run`; the `msvc: build`, `msvc: build (release)` and `clang-cl: build` VS Code tasks call it |
| [include_order.py](../Tools/include_order.py) | the include rule: `--dry-run` (default), `--check`, `--apply`, `--selftest` |
| [test_matrix.py](../Tools/test_matrix.py) | builds and tests the tree for each row of [matrix.tsv](../Tools/matrix.tsv) (`list`, `run NAME`, `all`, `--dry-run`) |
| [encode_tour.py](../Tools/encode_tour.py) | encodes numbered tour or self-test PNG files to a video with `ffmpeg` ([WRITING_TOURS.md](WRITING_TOURS.md#recording-a-tour)) |
| [wsl_crash_dumps.py](../Tools/wsl_crash_dumps.py) | judges the crash dumps WSL writes while a Linux test step runs; used by `check.py` |
| [package_release.py](../Tools/package_release.py) | builds and packs the release archives ([CI.md](CI.md#release-archives)) |
| [format.py](../Tools/format.py) | formats or checks files with `clang-format` then `codeformat` (`--file`, `--staged`, `--all`, `--check`) |
| [scene_screenshots.py](../Tools/scene_screenshots.py) | every editor scene rendered headless for the given presets, into `build/screenshots` |
| [sanitize.py](../Tools/sanitize.py) | the AddressSanitizer, UBSan and ThreadSanitizer builds on the stress and fuzz tests |
| [check_layers.py](../Tools/check_layers.py) | no target links a target of a higher layer ([layers.toml](../Tools/layers.toml)) |
| [check_integration.py](../Tools/check_integration.py) | no code bypasses the job system, the reflection registry or the other shared systems ([rules](../Tools/IntegrationRules)) |
| [check_comment_identifiers.py](../Tools/check_comment_identifiers.py) | every `m_Name` in a header comment exists in the code |
| [check_reflected_types.py](../Tools/check_reflected_types.py) | every `*Settings`, `*Desc`, `*Stats` and `*Options` struct is reflected |
| [check_doc_links.py](../Tools/check_doc_links.py) | the links of the learning guides resolve and still name the code they point at |
| [lint.py](../Tools/lint.py) | the data-driven rules of [lint_rules.toml](../Tools/lint_rules.toml): hot-module containers, function length, control nesting, local types, acronym casing, anonymous namespaces inside named ones, custom regex rules (a pass-through launcher of the C++ engine `prismlab_lint` in [Tools/bin](#toolsbin-the-built-tools), built on demand, [Docs/Lint/README.md](Lint/README.md)); `--only`, `--file`, `--staged`, `--benchmark`, `--update-baseline` (shrinks only; refuses a missing baseline), `--init-baseline` (creates a missing one), `--selftest`; keys are schema-checked and every scan folder must exist |
| [test_memory_cap.py](../Tools/test_memory_cap.py) | runs one command with a cap on its committed memory (the CTest launcher on Windows) |
| [window_watch.py](../Tools/window_watch.py) | logs every window a command and its children open; the check run fails on any |
| [symbolize_crash.py](../Tools/symbolize_crash.py) | turns a crash file from `Source/Platform` into function names |
| [vsdev.cmd](../Tools/vsdev.cmd) | loads the Visual Studio build environment and runs the command given after it (`Tools\vsdev.cmd cmake --preset msvc`) |

Every lint script except `check_doc_links.py` has `--selftest`; `check_layers`, `check_integration` and `check_reflected_types` also run in CTest as `prismlab_<script>`.
[Tools/README.md](Tools/README.md) has more details on several of them.

## Writing your own tool

- A Python tool goes in `Tools/`, loads [tool_common.py](../Tools/tool_common.py) by path the way the others do (isolated mode keeps `Tools/` off `sys.path`), opens files with an explicit `encoding="utf-8"`, and carries a usage docstring.
- A pattern rule needs no script: add a `[[regex_rules]]` table to [lint_rules.toml](../Tools/lint_rules.toml) (documented example in its comments).
- A lint that should run on every check gets a `--selftest`, a CTest entry beside the others in the root `CMakeLists.txt`, and a call in `check.py`'s `lint` step.
- A generator for reflected data is a metagen generator: see "Extend metagen" in [Metagen/README.md](Metagen/README.md).
