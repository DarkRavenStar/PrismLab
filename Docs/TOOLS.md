# Tools

[Tools/](../Tools/) holds a code generator, a C++ formatter with a VS Code extension, a lint program, and the Python scripts that build and test every platform.
Run them from the repository root unless a section says otherwise.
The Python scripts run with `python -I` (isolated mode), so nothing from the current folder or the user's site packages leaks in.

Tools that come from elsewhere are listed where they are used:

- compilers, SDKs and build tools: [BUILDING.md](BUILDING.md);
- test tools, sanitizers and the Vulkan validation layer: [TESTING.md](TESTING.md);
- profilers and other measuring tools: [PERFORMANCE.md](PERFORMANCE.md#tools-used-to-measure);
- bundled libraries: [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).

## Contents

- [metagen: the code generator](#metagen-the-code-generator)
- [Tools/Bin: the built tools](#toolsbin-the-built-tools)
- [codeformat: the formatter](#codeformat-the-formatter)
- [The VS Code extension](#the-vs-code-extension)
- [PrismLabCLI --cache-lines](#prismlabcli---cache-lines)
- [Build and check scripts](#build-and-check-scripts)
- [Script reference](#script-reference)
- [Writing your own tool](#writing-your-own-tool)

## metagen: the code generator

`Metagen` reads tags in C++ headers (`META_STRUCT`, `META_ENUM`, `META_PROPERTY`, or `//[[meta::struct[...]]]` comments) and records in `.meta` files, and writes the reflection tables that [Source/Reflect](Modules/Reflect.md) loads at run time.
The same description then drives the inspector, JSON and binary documents, undo, command-line flags and the material node catalogue.

You normally never run it by hand: the build does, through one CMake call per target.

```cmake
metagen_target(my_target HEADERS Transform.h Light.h TABLES Nodes.meta)
```

For GPU data, `metagen_target(... HLSL_HEADER GpuStructs.generated.hlsli)` writes every struct tagged `.Hlsl = true` into one HLSL include.
The generated C++ then `static_assert`s each member offset and the total size against the HLSL layout.

In process, a run over 64 files of this repository takes 2.6 ms warm and 18.8 ms cold, and one over 2000 synthetic headers takes about 175 to 182 ms warm ([BENCHMARKS.md](Metagen/BENCHMARKS.md)).

By hand, for example to check that generated files are up to date:

```text
Metagen --out-dir <dir> [--target <name>] [--check] [--time] <inputs...>
```

Exit codes: 0 ok, 1 stale outputs (`--check`), 2 errors (printed as `path:line:col: error: message`).
`--time` reports timings.
Outputs are cached per target.

`Metagen` has its own CMake project and tests:

```powershell
cd Tools/Metagen
python -I ../Toolchains.py run msvc -- cmake --preset msvc
python -I ../Toolchains.py run msvc -- cmake --build --preset msvc
python -I ../Toolchains.py run msvc -- ctest --preset msvc
```

Read: [Metagen/README.md](Metagen/README.md) (tags, every option, how to add a generator) and [Metagen/HOW_IT_WORKS.md](Metagen/HOW_IT_WORKS.md).

## Tools/Bin: the built tools

Download the three tool programs if you can.
Formatting, linting and a build without tests then start at once and compile no tool first.

1. Check out the tag of a release (`git checkout v<version>`), then run `python -I Tools/Deps.py init`.
2. Get the tools archive of that release from the Releases page of this repository: `PrismLabTools-Win-x64.zip` or `PrismLabTools-Linux-x64.tar.gz`.
3. Make the folder `Tools/Bin` (a fresh clone has none) and unpack the programs and, on Windows, the DLLs into it: the files themselves, not the folder that holds them in the archive.
4. To see that they fit, compare the two lines that these commands print:

```powershell
python -IB Tools/ToolSources.py CodeFormat   # the hash of the sources in this checkout
Tools/Bin/CodeFormat --source-hash           # the hash of the sources the program was built from
```

The scripts and the build take a program only when it fits the checkout.
VS Code and Zed start `CodeFormat` and `PrismLabLint` from that folder without this check, so unpack only the archive of the release you checked out.

- Every program knows the hash of the source files it was built from; `Metagen --source-hash` prints it, and so do `CodeFormat` and `PrismLabLint`.
- [ToolSources.py](../Tools/ToolSources.py) (for the scripts) and [SourceHash.cmake](../Tools/Common/SourceHash.cmake) (for CMake) make the same hash from the checkout and compare the two.
  [ToolSources.txt](../Tools/Common/ToolSources.txt) lists the files that count.
- The dates of the files do not matter, and neither do their line endings (CRLF or LF).
- A program with another hash, or an older one that does not know the option, is built again from the sources; that needs CMake and a compiler.

To build them yourself, run `python -I Tools/Toolchains.py build-tools` (the VS Code and Zed task "prismlab: build tools (metagen, lint, codeformat)"): it builds all three, each only when the program there does not fit.
A Release build of [Tools/CodeFormat/Formatter](../Tools/CodeFormat/Formatter) or [Tools/Lint](../Tools/Lint) also copies its program there, and `Toolchains.py host-metagen` puts `Metagen` there.

A build with tests, which is the default, always compiles metagen, also when `Tools/Bin` holds one that fits:
its tests need the same library, and they are there to test the metagen that your compiler builds.
A build uses another one only when `METAGEN_EXECUTABLE` names it, as the Android and OpenHarmony/HarmonyOS builds do.
`-DPRISMLAB_BUILD_TESTS=OFF` builds PrismLab without its tests and uses the copy when it fits ([MetagenTool.cmake](../Source/Reflect/Cmake/MetagenTool.cmake)).

Each tool keeps its own CMake project (`Tools/CodeFormat/Formatter`, `Tools/Lint`, [Tools/Metagen](../Tools/Metagen)), so none of them is a target of the prismlab build that a clean would delete.
The folder is git-ignored and sits outside every `Build/` folder, so deleting `Build/` (or `Tools/*/Build/`) keeps the tools.
[Format.py](../Tools/Format.py) uses the copy in `Tools/Bin` when it fits, else a program of the build folders, which it builds when needed.
[Lint.py](../Tools/Lint.py) uses the copy when it fits, else it builds `PrismLabLint` (Release) with CMake first, with the same choice of compiler as the formatter.

```powershell
# from the repository root
cd Tools/CodeFormat/Formatter; cmake --preset msvc; cmake --build --preset msvc --config Release; cd ../../..   # Tools/Bin/CodeFormat.exe
cd Tools/Lint; cmake --preset msvc; cmake --build --preset msvc; cd ../..                                       # Tools/Bin/PrismLabLint.exe
python -I Tools/Toolchains.py build-tools                                                                         # all three, only those that do not fit
```

`-DCODEFORMAT_TOOLS_BIN_DIR=` or `-DPRISMLINT_TOOLS_BIN_DIR=` (empty) turns the copy of that CMake build off; a Debug build never copies.
A program that an editor is running is not replaced: the build says so, and the scripts use the one of the build folder until then.

## codeformat: the formatter

A C++ formatter for the layout rules `clang-format` cannot express:
an open parenthesis on its own line for wrapped call and declaration lists, trailing commas in multi-line initializers, and the other passes of the [coding standard](Style/README.md).
Its settings are the YAML file [.codeformat](../.codeformat) at the repository root ([the style options](CodeFormat/README.md#style-options-of-this-repository) list what each key does).
The pipeline is always `clang-format`, then `CodeFormat`; `--clang-format` runs both in one call.

```powershell
CodeFormat -i --clang-format Source/Editor/Main.cpp          # format files in place
CodeFormat --check --clang-format Source/Editor/Main.cpp     # exit 1 when a file would change
CodeFormat --list-passes
```

For each file the command line reads the `.codeformat` at or above that file's folder, unless `--config` or `--no-config` says otherwise.

[Tools/CodeFormat](../Tools/CodeFormat) is vendored in the repository.
The `format` step of `Check.py` runs the copy in `Tools/Bin` when it fits.
The `tools` step builds the formatter for its tests into `Tools/CodeFormat/Formatter/Build/MSVC`, and the `format` step runs that one when there is no copy that fits.
Without Visual Studio 2022 it uses Ninja and a newer Visual Studio, MinGW, or on Linux GCC or Clang, and builds into `Tools/CodeFormat/Formatter/Build/GateGCC`; that program needs `clang-format` on `PATH`, as the MSVC one does.
Differences fail the check by default; `--no-enforce-format` reports them as warnings.
To build it yourself: `cd Tools/CodeFormat/Formatter`, then `cmake --preset msvc` and `cmake --build --preset msvc`; its `msvc` preset uses the Visual Studio 17 2022 generator.
The program is `Tools/CodeFormat/Formatter/Build/MSVC/Release/CodeFormat.exe`, and a copy in [Tools/Bin](#toolsbin-the-built-tools); neither is on `PATH`, so call it by path or add the folder to `PATH`.
`CodeFormat --server` keeps one process alive for editors.
The folder [Tools/Style](../Tools/Style) holds the formatter test fixtures and the four-space style configuration.
Read: [CodeFormat/Formatter.md](CodeFormat/Formatter.md) and [the style options](CodeFormat/README.md#style-options-of-this-repository).

## The VS Code extension

The formatting rules come from two files at the repository root: [.clang-format](../.clang-format) and [.codeformat](../.codeformat).
Raw `clang-format` cannot lay out what `CodeFormat` adds (for example an open parenthesis on its own line), so formatting a file with the C/C++ extension's built-in formatter gives text that `Check.py` then flags.
Use one of the three workflows below; all of them run `clang-format` and then `CodeFormat`.

`Exclude: [ "ThirdParty", "build", "Build", "Golden", "Malformed" ]` in `.codeformat` lists folders whose files are never formatted.
A file with one of those names as a path segment, such as `ThirdParty/foo/bar.cpp`, is left untouched by the command line, `--server`, [Tools/Format.py](../Tools/Format.py) and the extension; `Source/Render/Foo.cpp` is formatted as usual.
The extension makes no edits to an excluded file, unless a `.clang-format` of its own sits below the excluded folder: then plain `clang-format` with that style is used.

### 1. Format on save with codeformat-cpp.vsix

1. Get `codeformat-cpp.vsix`:
   build it: `cd Tools/CodeFormat/VSCode`, then `npm ci --ignore-scripts`, `npm run compile`, `npm run test:unit` and `npm run package` (the file is `Tools/CodeFormat/VSCode/Dist/codeformat-cpp.vsix`; `node_modules`, `Out` and `Dist` are not committed).
2. Install it from [Tools/CodeFormat/VSCode](../Tools/CodeFormat/VSCode): `code --install-extension Dist/codeformat-cpp.vsix`, then reload VS Code.
3. Build `CodeFormat` once (`python -IB Tools/Format.py --all --check` does it) and put `Tools/CodeFormat/Formatter/Build/MSVC/Release` on `PATH`, or set `codeformat.codeformatPath`; `clang-format` must be on `PATH` or set in `codeformat.clangFormatPath`.
4. [.vscode/settings.json](../.vscode/settings.json) already sets `"editor.defaultFormatter": "codeformat.codeformat-cpp"` and `"editor.formatOnSave": true` for `[cpp]` and `[c]`, so saving any first-party file formats it automatically while leaving [ThirdParty/](../ThirdParty) untouched.

### 2. Run on save with any editor that has a run-on-save extension

With the `pucelle.run-on-save` extension, add this to your user settings (or `.vscode/settings.json`):

```jsonc
"runOnSave.commands": [
    {
        "match": "\\.(h|cpp|inl|hlsl|hlsli)$",
        "command": "python -IB ${workspaceFolder}/Tools/Format.py --file ${file}",
        "runIn": "backend"
    }
]
```

### 3. Command line, any IDE

```
python -IB Tools/Format.py --file Source/Render/Foo.cpp   # one or more files (repeat --file)
python -IB Tools/Format.py --staged                       # staged first-party files; stage them again afterwards
python -IB Tools/Format.py --all                          # every file the Check.py format step covers
python -IB Tools/Format.py --all --check                  # change nothing; exit 1 when a file needs formatting
```

The VS Code tasks `prismlab: format active file` and `prismlab: format all` run the first and third command.
[Tools/Format.py](../Tools/Format.py) finds `clang-format` and builds `CodeFormat` the way `Check.py` does; `python -IB Tools/Format.py --selftest` checks the script itself.

## VS Code tasks and clangd

The repository includes VS Code tasks and launch configurations in [.vscode/](../.vscode) (configure, build, test, run, debug with gdb or the Visual Studio debugger); [MANUAL_TESTING.md](MANUAL_TESTING.md#2-vs-code-extensions-tasks-and-debugging) lists them.
[.clangd](../.clangd) reads `compile_commands.json` from the repository root (`CompilationDatabase: .`).
`python -IB Tools/GenCompileCommands.py` writes it without creating a build folder; `--preset <preset>` or `--from-build <folder>` take the commands from a preset or an existing build, and the VS Code task *ensure compile_commands.json* runs it with `--if-stale` when the folder opens: it writes the file only when it is missing or older than a CMake file.
Restart clangd after the file changes.

## PrismLabCLI --cache-lines

Reports how the rows of reflected structs use cache lines.
It reads the generated reflection tables, so it needs no instance and measures nothing at run time.
Rows are assumed to lie back to back in an array that starts on a line boundary.

```text
PrismLabCLI --cache-lines <type name part | all> [--cache-line-bytes <bytes>]
```

```powershell
Build/MSVC/Bin/Debug/PrismLabCLI.exe --cache-lines all                              # one line per struct
Build/MSVC/Bin/Debug/PrismLabCLI.exe --cache-lines render::                         # matching structs and their fields
Build/MSVC/Bin/Debug/PrismLabCLI.exe --cache-lines render:: --cache-line-bytes 128  # 128 B lines instead of 64 B
```

- Per struct:
  row size (B), lines per row, rows per line, straddling rows (%) and other bytes (padding and members that are not reflected).
- Per field, with a name filter:
  offset (B), size (B) and the cache lines it crosses; arrays and vectors also show elements per line.
- Coverage:
  reflected structs of the modules the program links (command line, material, renderer core, scene); editor types are not included.
- Exit code 1 when no struct matches.

Read: [the Reflect module page](Modules/Reflect.md#cache-line-report).

## Build and check scripts

The two main gates:

```powershell
python -I Tools/Check.py --fast                      # one compiler: msvc on Windows, linux-gcc elsewhere (without --fast the default on Windows is the window preset)
python -I Tools/Check.py --compilers all             # every preset except zig; a missing toolchain fails the run unless --allow-missing names it
python -I Tools/Check.py --fast --skip-missing       # one installed compiler; a missing tool is listed instead of failing
python -I Tools/Check.py --everything                # all this machine can test: compilers, sanitizers, Android emulator, benchmarks
python -I Tools/Check.py --fast --require gpu,dxc    # fail instead of skipping GPU and shader tests
python -I Tools/Sanitize.py                          # all three sanitizer presets
```

`Check.py` runs the Android and OpenHarmony/HarmonyOS tool unit tests ([TestAndroid.py](../Tools/TestAndroid.py), [TestOHOS.py](../Tools/TestOHOS.py)) in its `tools` step.
`Sanitize.py` configures, builds and runs every stress and fuzz test under `msvc-asan` (Windows), `linux-clang-asan-ubsan` and `linux-clang-tsan` (WSL).
A missing toolchain fails the run unless `--allow-missing` is given.

`CheckSource.py --rule layers` reads every `CMakeLists.txt` and `*.cmake` file (not [ThirdParty/](../ThirdParty) or build folders) and rejects a library that links a higher layer of [Layers.toml](../Tools/Layers.toml), or that has no layer entry.
It runs in `Check.py` and as the CTest `prismlab_check_layers`.

```powershell
python -I Tools/CheckSource.py --list                      # the rules of the source checks
python -I Tools/CheckSource.py --rule layers               # check the tree
python -I Tools/CheckSource.py --rule layers --selftest    # prove violations are detected, then check the tree
```

`OHOS.py` runs an existing OpenHarmony/HarmonyOS build on an emulator; it does not build.
`--shaders` names the shaders folder of a desktop build.

```powershell
python -I Tools/OHOS.py run --build <build folder> --shaders <folder> --abi x86_64   # capability and golden checks
python -I Tools/OHOS.py app --build <build folder> --shaders <folder> --abi x86_64   # pack, sign, install and start the editor
```

`--abi` is `arm64-v8a` or `x86_64` and must agree with the build folder's `OHOS_ARCH`.
`app` needs a build made with `-DPRISMLAB_OHOS_APP=ON` and the settings listed at the top of [OHOS.py](../Tools/OHOS.py).

## Script reference

| Script | What it does |
|---|---|
| [Setup.py](../Tools/Setup.py) | what [Setup.bat](../Setup.bat) and [Setup.sh](../Setup.sh) run: lists the programs the desktop build needs, asks before it installs the missing ones, then builds and starts the editor (`--check`, `--yes`, `--no-build`) |
| [Check.py](../Tools/Check.py) | configure, build, test, smoke run and manifest check per preset, plus format, lint, tools and SPIR-V; prints a table ([TESTING.md](TESTING.md#the-check-script)) |
| [Toolchains.py](../Tools/Toolchains.py) | `list` the presets and their compilers; `run <preset> -- <command>` in a preset's environment; `host-metagen` for cross builds ([BUILDING.md](BUILDING.md#presets)) |
| [Deps.py](../Tools/Deps.py) | `status`, `init`, `pin`, `bump` and `link` for the pinned submodules in [Deps.tsv](../Deps.tsv) |
| [CompileShaders.py](../Tools/CompileShaders.py) | HLSL to DXIL and SPIR-V with DXC; run by the build |
| [Android.py](../Tools/Android.py) | `doctor`, `host`, `build`, `run`, `render`, `show` and `stop` for Android ([BUILDING.md](BUILDING.md#7-android)) |
| [OHOS.py](../Tools/OHOS.py) | `run` and `app` on an OpenHarmony/HarmonyOS x86_64 emulator (`--abi x86_64`; `arm64-v8a` is accepted for a build folder of that ABI, but no arm64 build has run) |
| [GenCompileCommands.py](../Tools/GenCompileCommands.py) | writes `compile_commands.json` at the repository root for clangd, from a preset or an existing build |
| [RunEditor.py](../Tools/RunEditor.py) | fetches missing submodules, configures if needed and builds the editor (`--preset msvc\|clang-cl\|window` on Windows, `--release`), and starts it with `--run`; the `msvc: build`, `msvc: build (release)` and `clang-cl: build` VS Code tasks call it |
| [IncludeOrder.py](../Tools/IncludeOrder.py) | the include rule: `--dry-run` (default), `--check`, `--apply`, `--selftest` |
| [TestMatrix.py](../Tools/TestMatrix.py) | builds and tests the tree for each row of [Matrix.tsv](../Tools/Matrix.tsv) (`list`, `run NAME`, `all`, `--dry-run`) |
| [WSLCrashDumps.py](../Tools/WSLCrashDumps.py) | judges the crash dumps WSL writes while a Linux test step runs; used by `Check.py` |
| [PackageRelease.py](../Tools/PackageRelease.py) | builds and packs the release archives ([TESTING.md](TESTING.md#release-archives)) |
| [Format.py](../Tools/Format.py) | formats or checks files with `clang-format` then `CodeFormat` (`--file`, `--staged`, `--all`, `--check`) |
| [SceneScreenshots.py](../Tools/SceneScreenshots.py) | every editor scene rendered headless for the given presets, into `Build/Screenshots`; `--encode <frame prefix> <video>` encodes numbered tour or self-test PNG files with `ffmpeg` ([WRITING_TOURS.md](WRITING_TOURS.md#recording-a-tour)) |
| [Sanitize.py](../Tools/Sanitize.py) | the AddressSanitizer, UBSan and ThreadSanitizer builds on the stress and fuzz tests |
| [StructLayout.py](../Tools/StructLayout.py) | ranks the records of the data headers by padding bytes from clang's record layouts (`--min-percent`, `--output`; tests: [TestTools.py](../Tools/TestTools.py)) |
| [CheckSource.py](../Tools/CheckSource.py) `--rule layers` | no target links a target of a higher layer ([Layers.toml](../Tools/Layers.toml)) |
| [CheckSource.py](../Tools/CheckSource.py) `--rule integration` | no code bypasses the job system, the reflection registry or the other shared systems ([rules](../Tools/IntegrationRules)) |
| [CheckBinaries.py](../Tools/CheckBinaries.py) `--rule paths` | a Release program names no folder of the machine that built it ([Cmake/SourcePaths.cmake](../Cmake/SourcePaths.cmake) cuts the repository folder off `__FILE__`); give it the built files (`--selftest`; CTest `prismlab_release_build_paths` runs it in Release configurations) |
| [CheckSource.py](../Tools/CheckSource.py) `--rule comments` | every `m_Name` in a header comment exists in the code |
| [CheckSource.py](../Tools/CheckSource.py) `--rule reflected` | every `*Settings`, `*Desc`, `*Stats` and `*Options` struct is reflected |
| [CheckRepository.py](../Tools/CheckRepository.py) `--rule links` | every link of the Markdown files under [Docs/](.) and of `README.md` resolves (file, `#L` lines, heading) and a link on a code name still finds it; the `// Guide:` comments name existing guides |
| [CheckBinaries.py](../Tools/CheckBinaries.py) `--rule dlls` | the Windows programs of a folder find every DLL they need on a new PC; the packager runs it on each archive |
| [CheckBinaries.py](../Tools/CheckBinaries.py) `--rule alignment` | every 64-bit native library of an Android build (an APK, a folder or single `.so` files) has segments aligned for 16 KB pages, and an uncompressed library in an APK starts at a multiple of 16384 bytes (`--selftest`; `Tools/Android.py` runs it on its APK, [Modules/Android.md](Modules/Android.md)) |
| [CheckSource.py](../Tools/CheckSource.py) `--rule includes` | no file of [Source/](../Source) has more `#include` lines than [IncludeCaps.toml](../Tools/IncludeCaps.toml) allows; a row above a file's real count is reported too, so the rows only shrink |
| [CheckRepository.py](../Tools/CheckRepository.py) `--rule lint-caps` | no cap in [LintRules.toml](../Tools/LintRules.toml) is higher than at the merge base with `main` |
| [CheckRepository.py](../Tools/CheckRepository.py) `--rule allocations` | no `operator new` budget in the `*AllocationTests.cpp` files is higher than at the merge base with `main`, and none is deleted |
| [CheckSource.py](../Tools/CheckSource.py) `--rule views` | every `*Table` or `*Tables` struct of `Source/` has a natvis entry or a row in [NatvisMissing.toml](../Tools/NatvisMissing.toml) |
| [CheckRepository.py](../Tools/CheckRepository.py) `--rule notices` | every folder of [ThirdParty/](../ThirdParty) has a row in [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md) |
| [CheckRepository.py](../Tools/CheckRepository.py) `--rule patches` | every patch file of [ThirdParty/Patches](../ThirdParty/Patches/README.md) (the local changes to bundled libraries) is applied in the tree (`git apply --reverse --check`) |
| [CheckRepository.py](../Tools/CheckRepository.py) `--rule test-trailer` | a commit that changes the code of a module changes its tests or has a `Test:` trailer; it runs as the commit-msg hook |
| [Lint.py](../Tools/Lint.py) | the data-driven rules of [LintRules.toml](../Tools/LintRules.toml): hot-module containers, function length, control nesting, local types, acronym casing, anonymous namespaces inside named ones, custom regex rules (a pass-through launcher of the C++ engine `PrismLabLint` in [Tools/Bin](#toolsbin-the-built-tools), built on demand, [Docs/Lint/README.md](Lint/README.md)); `--only`, `--file`, `--staged`, `--benchmark`, `--update-baseline` (shrinks only; refuses a missing baseline), `--init-baseline` (creates a missing one), `--selftest`; keys are schema-checked and every scan folder must exist |
| [ToolSources.py](../Tools/ToolSources.py) | prints the source hash of `Metagen`, `CodeFormat` or `PrismLabLint` in this checkout, which decides whether a program in [Tools/Bin](#toolsbin-the-built-tools) fits (tests: [TestToolSources.py](../Tools/TestToolSources.py)) |
| [TestMemoryCap.py](../Tools/TestMemoryCap.py) | runs one command with a cap on its committed memory (the CTest launcher on Windows) |
| [WindowWatch.py](../Tools/WindowWatch.py) | logs every window a command and its children open; the check run fails on any |
| [SymbolizeCrash.py](../Tools/SymbolizeCrash.py) | turns a crash file from [Source/Platform](../Source/Platform) into function names |
| [VSDev.cmd](../Tools/VSDev.cmd) | loads the Visual Studio build environment and runs the command given after it (`Tools\VSDev.cmd cmake --preset msvc`) |

Every lint script has `--selftest`.
Ten of the rules also run in CTest, as `prismlab_check_<name>` with the names `layers`, `integration`, `reflected_types`, `lint_caps`, `notices`, `test_trailer`, `include_caps`, `natvis_coverage`, `allocation_budgets` and `build_paths`.
[Script details](#script-details) says more about several of them.

### Script details

- `Check.py` ([TESTING.md](TESTING.md#the-check-script) has its flags and steps):
  - The format check uses the `CodeFormat` in `Tools/Bin` when it fits, else it builds [Tools/CodeFormat](../Tools/CodeFormat) once, into `Tools/CodeFormat/Formatter/Build/MSVC` (`Build/GateGCC` without Visual Studio 2022); `--clean-after` keeps that build.
  - It reports free disk space:
    one line at the start and one above the total, and a `disk:` line at the end of every compiler step log.
    No step fails because of it.
- `TestMemoryCap.py`:
  runs one command inside a Windows Job Object that caps its commit: `python -I Tools/TestMemoryCap.py --limit-mb 1024 -- <command>`.
- `Sanitize.py`: runs the tests that `engine_add_tests(... LABELS stress|fuzz)` labels, and excludes none of them.
  The Windows AddressSanitizer preset (`msvc-asan`) has no fiber backend, so its `SUSPEND_FIBER` waits run as `HELP`; the Linux sanitizer presets run fibers.
  It is slow and not part of `--compilers all`.
- `TestMatrix.py` with `Matrix.tsv`: the option matrix.
  Each row of `Matrix.tsv` sets several CMake options (allocator mode, heap, profiler, SIMD fallback, reflection batch size, job queues, job method variants, build type).
  The script configures, builds and tests the tree again for it in `Build/Matrix/<name>`.
  - `list` prints the rows, `run NAME` runs one, `all` runs every row, `--dry-run` prints the commands without running them, `--selftest` checks the script.
  - A full matrix run takes long and uses the whole machine, so run it when the machine is otherwise idle.
  - A new combination is one more line in `Matrix.tsv`; the header of the script has the exit codes.
- `Toolchains.py`: finds the compilers and CMake presets that `Check.py` uses (`list`, `run <preset> -- <command>`, `host-metagen`, `selftest`).
  After each MSVC-family configure, `Check.py` compares `CMAKE_LINKER`, `CMAKE_AR` and the compiler in `CMakeCache.txt` with the Visual Studio pinned in `Build/VSInstall.txt`.
  A tool from another install deletes `Build/<PresetFolder>` and configures once more, and the summary note shows the MSVC version used.
- `CompileShaders.py`: compiles the HLSL shaders to DXIL and SPIR-V.
  DXC is found in one order by Python (`tool_common.find_vulkan_tool`) and C++ (`material::FindDXC`, [Source/Material/ShaderService.cpp](../Source/Material/ShaderService.cpp)): an explicit path (`--dxc`, or the `ShaderService` description), the `PRISMLAB_DXC` environment variable, `$VULKAN_SDK/Bin`, then `PATH`.
  A missing DXC fails (exit 2) unless `--allow-missing` is given; the CMake build passes it unless `PRISMLAB_REQUIRE_DXC` is ON (`Check.py --require dxc` sets it).
- `PackageRelease.py`: builds and packages the editor and tools archives of Windows or of Linux; writes `SHA256SUMS.txt` and can unpack and smoke-test the release.
  The Windows release includes the saved documents from [Samples/](../Samples), [Docs/GettingStarted.md](GettingStarted.md), and a versioned VS Code extension `.vsix`.
- `IncludeOrder.py`: the include rule `[header.incl.order]` of [Docs/Style/CodingStandard.h](Style/CodingStandard.h).
  It quotes project, third-party and [Tools/Common](../Tools/Common) headers and sorts every include run into six groups (own header, standard, other angled, third party, same folder, project).
  - `--dry-run` prints what would change (the default), `--check` exits 1 when a file would change (a `Check.py` lint step), and `--apply` rewrites the files.
  - `--selftest` checks the rules and that the `IncludeCategories` of `.clang-format` give the same groups.
  - A quoted include that a same-named file next to the includer would shadow stays angled and is listed.
  - The header of the script has the rules and exit codes.
- `CheckRepository.py --rule links`: pass Markdown paths to check other files than those of [Docs/](.) and `README.md`.
- `WindowWatch.py`:
  a read-only watcher that logs every window that becomes visible, with its process and command line.
  - Windows of processes that descend from the watching process (and the WSLg bridge after a descendant `wsl.exe`) count as culprits.
    Ancestors (the terminal, the host application, the shell) and unrelated processes never do.
  - `python -I Tools/WindowWatch.py -- <command>` watches while a command runs.
  - `--selftest` checks the rules on a synthetic process table.
- `WSLCrashDumps.py`:
  what `Check.py` uses to judge the dumps WSL writes to `%TEMP%/wsl-crashes` while a Linux test step or the sanitizer step runs.
  A new dump of a program under that step's build folder fails the step, is reported with program, signal and size, and is deleted.
  Files from before the step and files of other programs are kept.
  `--selftest` checks this on synthetic files, without WSL.
- `SymbolizeCrash.py`: turns a crash report from `engine::platform` into function names.
  It reads the crash reports of Linux and Android (the OpenHarmony/HarmonyOS reports have the same format, but none has been produced on a device), and uses kept unstripped files matched by build id (`--symbols`, `--symbolizer`).
  `--selftest` checks the parser.

## Writing your own tool

- A Python tool goes in [Tools/](../Tools), loads [ToolCommon.py](../Tools/ToolCommon.py) by path the way the others do (isolated mode keeps `Tools/` off `sys.path`), opens files with an explicit `encoding="utf-8"`, and carries a usage docstring.
- A pattern rule needs no script: add a `[[regex_rules]]` table to [LintRules.toml](../Tools/LintRules.toml) (documented example in its comments).
- A lint that should run on every check gets a `--selftest`, a CTest entry beside the others in the root [CMakeLists.txt](../CMakeLists.txt), and a call in `Check.py`'s `lint` step.
- A generator for reflected data is a metagen generator: see "Extend metagen" in [Metagen/README.md](Metagen/README.md).
