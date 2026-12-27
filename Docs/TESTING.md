# Testing PrismLab

This page explains how to run and write the tests:
the one script that builds and tests everything, CTest underneath it, the GPU tests, golden images, sanitizers and benchmarks, and what continuous integration and releases do.
It is for a contributor who wants to check a change before committing, and for maintainers who cut a release.

## Contents

- [The check script](#the-check-script)
- [Reading the result table](#reading-the-result-table)
- [CTest](#ctest)
- [Writing tests](#writing-tests)
- [GPU tests](#gpu-tests)
- [Golden images](#golden-images)
- [Sanitizers](#sanitizers)
- [Benchmarks](#benchmarks)
- [CI and releases](#ci-and-releases)
- [Manual testing](#manual-testing)

## The check script

[Tools/Check.py](../Tools/Check.py) configures, builds and tests every preset you ask for, then runs the checks that are not tied to one preset.

```powershell
python -I Tools/Check.py --fast                 # while working: msvc only (linux-gcc off Windows), without the Release build
python -I Tools/Check.py                        # the default compiler: window (MinGW GCC) on Windows, linux-gcc elsewhere
python -I Tools/Check.py --compilers msvc,clang # a list of presets
python -I Tools/Check.py --compilers all        # every preset: run this before a commit
```

`Check.bat` in the repository root runs the same script with the same flags.
With only Visual Studio installed, use `--fast` or `--compilers msvc`: the default `window` preset needs MinGW GCC and otherwise reports `MISSING`.

### What one run does

For each selected preset the script runs five steps, in this order:

1. `configure`:
   `cmake --preset <preset>`.
   Cross presets build a host `Metagen` first.
2. `build`: `cmake --build --preset <preset>`.
3. `test`: `ctest --preset <preset> -j <up to 8> --timeout 600`.
   A preset run through WSL also fails when one of its programs leaves a crash dump in `%TEMP%/wsl-crashes`; the dump is reported and deleted ([WSLCrashDumps.py](../Tools/WSLCrashDumps.py)).
4. `smoke`: `PrismLabEditor --smoke`, which must print `smoke ok: 3 frames`.
   Cross presets instead check that the material library holds the generated node catalogue.
5. `manifest`:
   every Windows program has an embedded `asInvoker` manifest and no name Windows takes for an installer (`setup`, `install`, `update`, `patch`, `upgrade`).

With `msvc` selected (not with `--fast`) a second row, `msvc-rel`, configures and builds Release.

Then, once per run:

1. `format`: `clang-format`, then [codeformat](CodeFormat/Formatter.md), in check mode over the folders listed under `[format]` in [LintRules.toml](../Tools/LintRules.toml).
   These are `Source`, `Tests`, `Tools/Metagen`, `Tools/Common`, the formatter's own sources, tests and benchmark, the sources and tests of `Tools/Lint`, and `Docs/Style`.
   Differences are a FAIL by default and a WARN with `--no-enforce-format`.
   A format check that cannot run is a FAIL by default and a SKIP with `--no-enforce-format`; a formatter that cannot be built is always a FAIL.
2. `lint`:
   - [CheckSource.py](../Tools/CheckSource.py) `--rule layers`: no link to a higher layer.
   - [CheckSource.py](../Tools/CheckSource.py) `--rule integration`: no bypass of the shared job system or registry.
   - [CheckSource.py](../Tools/CheckSource.py) `--rule comments`: member names in comments exist.
   - [CheckSource.py](../Tools/CheckSource.py) `--rule reflected`: `*Settings`, `*Desc`, `*Stats` and `*Options` structs are reflected.
   - The selftests of the rules of `CheckSource.py`, `CheckRepository.py` and `CheckBinaries.py` and of `IncludeOrder.py`, `WindowWatch.py`, `WSLCrashDumps.py`, `Lint.py`, `SceneScreenshots.py`, `SymbolizeCrash.py`, `PackageRelease.py` and the reflection benchmark script, the command-line tests of the lint engine (`Tools/Lint/Tests/CLITests.py`), then `IncludeOrder.py --check`.
   - [CheckRepository.py](../Tools/CheckRepository.py) `--rule links`:
     every link of the Markdown files under `Docs/` and of `README.md`, and the `// Guide:` comments of the learning guides.
   - The rules of [LintRules.toml](../Tools/LintRules.toml) run by [Lint.py](../Tools/Lint.py):
     hot-module containers, function length, control nesting, local types, acronym casing, regex rules and the anonymous-namespace count.
3. `tools`:
   the codeformat tests and `TestCLI.py`, `LintTests` (the lint rules' unit tests, built from `Tools/Lint` with its own preset), `Tools/Style/TestGolden.py`, `Toolchains.py selftest`, `Check.py --selftest`, the unit tests of the Android, OpenHarmony and struct-layout scripts and the shader compiler and submodule lookups (`TestAndroid.py`, `TestOHOS.py`, `TestTools.py`) and of the lookup of the built tools (`TestToolSources.py`), and the unit tests of the VS Code extension in `Tools/CodeFormat/VSCode` when Node, npm and its installed packages are present.
   A host that cannot build codeformat skips its tests, skips `TestGolden.py` when `clang-format` is not on `PATH`, and skips `LintTests` without `cmake` or `ThirdParty/doctest`; the step names what it skipped and runs the rest.
4. `spirv`:
   `spirv-val` on every SPIR-V blob of the built presets; SKIP without the Vulkan SDK.
5. `windows`:
   fails when any build or test process opened a visible window.
   Every check runs in the background.

### Flags

| Flag | Effect |
|---|---|
| `--fast` | one compiler (`msvc` on Windows, `linux-gcc` elsewhere), no Release build |
| `--compilers a,b` / `all` | the presets to run; `ohos` is short for `ohos-arm64`; `all` is every preset in `Tools/Toolchains.py` except the sanitizer ones and `zig` (run it by name) |
| `--config Release` | Release, for `msvc` only; every other preset has a Debug build and test preset only (default `Debug`) |
| `--skip a,b` | skip steps by name: `configure`, `build`, `test`, `smoke`, `manifest` (per compiler) and `format`, `lint`, `tools`, `spirv`, `windows`, `sanitizers`, `tidy`, `release` (once per run; `release` is the extra `msvc-rel` row) |
| `--tidy` | also run the clang-tidy step |
| `--require gpu,dxc,extension` | a skipped GPU test on a Windows preset fails; a missing DXC fails the shader step (and the `spirv` step when `spirv-val` or the SPIR-V blobs are missing); VS Code extension tests that cannot run fail the `tools` step. All three are on by default with `--compilers all`; `--require none` turns them off |
| `--allow-missing a,b` | these presets may be absent (SKIP); any other requested preset that is not installed fails as `MISSING` |
| `--no-enforce-format` | report formatting differences as WARN instead of failing the run (they fail by default) |
| `--format-clang-only` | check formatting with `clang-format` alone |
| `--clean-after` | delete each preset's build folder once all its steps passed (its SPIR-V blobs are validated first), for a nearly full disk; not together with `--tidy` |
| `--sanitizers` | also run [Sanitize.py](#sanitizers) (slow) |
| `-v` | print the output of every step |
| `--selftest` | check the script's own judgements and exit; builds nothing |
| `--function-baseline` | print the current function-length baseline of the lint step |

The exit code is the number of failed steps, so 0 means everything passed.
The log of every step is in `Build/CheckLogs/<preset>-<step>.log`; a failed step also prints its last 25 lines.

Limits that protect the machine:

- Every test program runs under a 1 GB per-process commit cap on the Windows presets (the natvis checks and one configure test of `Source/Reflect` are the only tests without it) ([TestMemoryCap.py](../Tools/TestMemoryCap.py) as the CTest launcher); a test that commits more fails and is named.
- Every step has a time limit; a step that runs over is ended with its process tree and fails.
- GPU tests share one CTest resource lock, so only one of them holds a GPU device at a time.

## Reading the result table

An example (the numbers vary by machine):

```text
compiler    configure    build        test         smoke        manifest        sec  note
msvc        PASS         PASS         PASS+3SKIP   PASS         PASS          412.0  gltf samples: not exercised
format      WARN                                                                  9.1
lint        PASS                                                                  2.3
...
total       PASS                                                                 501.4  failed steps: 0
```

The cells mean:

- `PASS`: the step passed.
- `PASS+<n>SKIP`:
  it passed, but n tests skipped (exit code 77, for example a GPU test without a suitable adapter).
  For the `tools` step it means n of its parts did not run, for example no compiler to build codeformat.
  What was skipped is listed above the table.
- `FAIL`: the step failed; its log names the cause.
- `MISSING`: the preset's toolchain is not installed ([BUILDING.md](BUILDING.md#1-prerequisites)).
  It counts as a failure unless named in `--allow-missing`.
- `SKIP`: not run, with the reason printed.
- `WARN`:
  for `format` (files differ from the formatter's output) and for `tidy` (findings).
- `n/a`:
  the step does not apply, for example tests of a cross build or a manifest on Linux or zig.

The note column says whether the glTF sample-model test ran: `gltf samples: exercised` or `not exercised`.
To run it, clone [glTF-Sample-Assets](https://github.com/KhronosGroup/glTF-Sample-Assets) and add the row `gltf_samples<TAB><its Models folder>` to the untracked file `Deps.local.tsv`.
A second table prints the seconds of every step.

## CTest

Inside a configured build folder the usual CTest commands work:

```powershell
ctest --preset msvc                           # everything
ctest --preset msvc -R jobs                   # tests whose name matches a regular expression
ctest --preset msvc -L stress                 # by label: stress (lock-free and threaded code) or fuzz (damaged input)
ctest --preset msvc -N                        # list the tests without running them
ctest --preset msvc -R prismlab_render_ --output-on-failure -V
```

Most engine modules have a test program, named `Engine<Module>Tests` (for example `EngineCoreTests`, CTest name `engine_core_tests`); PrismLab's own are under `Source/*/Tests` and `Tests/`.
Ten lint scripts run in CTest too, as `prismlab_check_layers`, `prismlab_check_integration`, `prismlab_check_reflected_types`, `prismlab_check_lint_caps`, `prismlab_check_notices`, `prismlab_check_test_trailer`, `prismlab_check_include_caps`, `prismlab_check_natvis_coverage`, `prismlab_check_allocation_budgets` and `prismlab_check_build_paths`.

A test program can run on its own, which is the fastest way to step through one test.
Every unit test program uses [doctest](https://github.com/doctest/doctest) ([Writing tests](#writing-tests)): `-tc=<name>` runs one test case and `-ltc` lists them.
The GPU test programs have their own `main` and take `--backend <name>`.
`MetagenTests` and `CodeFormatTests` (tools) are doctest programs too.
`METAGEN_UPDATE_GOLDEN=1` makes the metagen golden tests rewrite their files, and `CODEFORMAT_CORPUS` adds files to the codeformat incremental-lex check.

### Random tests

These programs run a fixed, small set of seeds or pairs, so a failure names its seed or pair and repeats.
An environment variable runs more of them.

| Program | What it runs | More of them |
|---|---|---|
| `prismlab_editor_random_tests` | edits of a material document, checked against its undo tree and file | `PRISMLAB_RANDOM_EDIT_SEEDS=<count>` |
| `prismlab_editor_random_tests` | use of the editor without a window: clicks, drags, keys, menus, file commands and edits | `PRISMLAB_EDITOR_USE_SEEDS=<count>`, `PRISMLAB_EDITOR_USE_FIRST_SEED=<seed>`, `PRISMLAB_EDITOR_USE_STEPS=<count>`, `PRISMLAB_EDITOR_USE_TRACE=1` |
| `prismlab_editor_random_tests` | Outliner sessions | `PRISMLAB_OUTLINER_SEEDS=<count>`, `PRISMLAB_OUTLINER_FIRST_SEED=<seed>` |
| `prismlab_material_random_graph_tests` | material graphs, each evaluated in several ways | `PRISMLAB_RANDOM_MATERIAL_SEEDS=<count>`, `PRISMLAB_RANDOM_MATERIAL_FIRST_SEED=<seed>` |
| `prismlab_material_pairwise_graph_tests` | every node output linked into every node input, with edge values | `PRISMLAB_PAIRWISE_STRIDE=1` (every pair), `PRISMLAB_PAIRWISE_FIRST=<pair>` |
| `PrismLabRenderMaterialGPUTests` | random material graphs drawn by the graphics card, compared with the interpreter | `PRISMLAB_RANDOM_GPU_SEEDS=<count>`, `PRISMLAB_RANDOM_GPU_FIRST_SEED=<seed>` |

### Damaged files (libFuzzer)

The programs of [Source/Fuzz](../Source/Fuzz) feed changed and damaged bytes to the loaders in the table below, under AddressSanitizer and UBSan.
Not covered: the recovery record, glTF with external files, the shader caches, the MSDF atlas cache, the Vulkan pipeline cache and the layout ini.
The test `prismlab_damaged_input_tests` gives the same loaders a few fixed damaged inputs in every test run.
What loads must hold its invariants and survive save and load.
The programs themselves are built only with the preset `linux-clang-fuzz` (folder `Build/LinuxClangFuzz`).

| Program | Input |
|---|---|
| `fuzz_document`, `fuzz_clipboard` | material documents, pasted text |
| `fuzz_undo_file` | the `.undo` file beside a document |
| `fuzz_settings`, `fuzz_tour` | the settings file, tour files |
| `fuzz_scene`, `fuzz_materialx` | scene files, MaterialX imports |
| `fuzz_gltf`, `fuzz_image`, `fuzz_texture_cache` | models, textures and environments, KTX2 cache files |

In a Linux shell with clang, or on Windows with each command behind `python -I Tools/Toolchains.py run linux-clang --` (WSL):

```sh
cmake --preset linux-clang-fuzz
cmake --build --preset linux-clang-fuzz --target fuzz_document
python3 -I Source/Fuzz/MakeSeeds.py Build/FuzzSeeds
# fuzz_undo_file and fuzz_texture_cache write their own seed
Build/LinuxClangFuzz/Bin/fuzz_document Build/FuzzSeeds/fuzz_document -max_total_time=60 -max_len=65536
```

A failing input is kept as a `crash-*`, `timeout-*` or `oom-*` file in the current folder; run the program with that file as its argument to repeat it.

## Writing tests

All unit tests use [doctest](https://github.com/doctest/doctest) (MIT, pinned commit in the `Deps.tsv` of this repository); the GPU test programs have their own `main`.
There is no own test registry: the `engine::test` namespace holds only `MarkTestSkipped` and `EXIT_SKIPPED` ([TestSkip.h](../Source/Test/TestSkip.h)).

1. Add the sources to the module's `CMakeLists.txt`: `engine_add_tests(EngineXTests TEST engine_x_tests LIBS engine::x SOURCES Tests/XTests.cpp)`.
   That links `engine::doctest` (doctest plus one shared `main`); do not define your own `main` or `DOCTEST_CONFIG_IMPLEMENT`.
2. `#include <doctest/doctest.h>`, then `TEST_CASE("Name") { CHECK(a == b); REQUIRE(ptr != nullptr); }`.
   A condition with `&&` or `||` needs a second pair of parentheses: `CHECK((a && b))`.
   Split it into two checks when you want the operand values in the failure text; keep it together when the second part depends on the first.
3. Build with `PRISMLAB_BUILD_TESTS` on:
   the root `CMakeLists.txt` then sets `ENGINE_DOCTEST_DIR` to the `ThirdParty/doctest` folder of `Deps.tsv`, the copy the application build uses too.
4. Run the executable: it prints the number of test cases and assertions.
   `--help` lists the filters (`-tc=<name>`, `-ltc` to list), and `--reporters=junit` writes XML.
5. Useful: `CHECK(x == doctest::Approx(1.0))`, `SUBCASE("name")` for shared setup, `TEST_CASE_TEMPLATE` for several types.
6. MSVC: `CHECK(stringView == "text")` fails with C2027 (undefined `std::basic_ostream`); add `#include <ostream>` to that test file.
7. The exit code is 0 for a pass and 1 for a failure, never the failure count (an exit code is taken modulo 256).
   A test that cannot run here calls `engine::test::MarkTestSkipped()` ([TestSkip.h](../Source/Test/TestSkip.h)) before it returns; a run with a skip and no failure exits with 77.
   Give that executable `SKIP_RETURN_CODE 77` in its `CMakeLists.txt`, so CTest reports it as skipped (the whole executable, not the one test case).
   The GPU test programs skip (exit 77) when no device can be created; on a machine that has a GPU set the environment variable `PRISMLAB_REQUIRE_GPU=1` and a device that cannot be created prints `FAIL: no GPU device` and exits 1 instead (`render::gputest::CreateTestDevice`).
   `PRISMLAB_TIMING_CHECKS=1` makes `OverlappingPatchesOfOneDragCostPerRecordAndPerDropCheck` also run its largest case (1000 frames) in an optimized build and hold it to a generous time limit; without it the timings are printed and not asserted, because a loaded machine flips them.
   `EditorMicrobenchmarkAt2000Nodes` only prints its timings.
8. Standalone tools (`Tools/Metagen`, `Tools/CodeFormat`) build their tests against the same copy through `TOOLS_DOCTEST_DIR` and define their own `main` through `DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN`.

### Where doctest comes from

`ThirdParty/doctest` is a submodule of https://github.com/doctest/doctest.git, pinned to commit `2d0a9359a60c51affe2a9bebb1be1dca47868151` in `Deps.tsv`.

## GPU tests

The GPU tests render offscreen and read the picture back.
Each one is registered once per backend, with the backend in its name:

- `_direct3d12`: SDL GPU on Direct3D 12.
- `_sdlgpu-vulkan`: SDL GPU on Vulkan.
- `_vulkan`: the native Vulkan 1.3 backend.
  The exception is `prismlab_editor_screenshot_gpu_vulkan`, which selects SDL GPU on Vulkan.

More runs of the same pictures:

- `_vulkan_planned` and `_vulkan_full_barrier` run the native Vulkan pictures with `PRISMLAB_PLANNED_BARRIERS=1` and `=0`, so both barrier paths keep matching the stored images.
- The preview golden, GPU culling and occlusion tests also run with each feature tier turned off (`_vulkan_without_<tier>`), and some viewer pictures with all tiers off (`_vulkan_without_all`).
  The fallback paths are thus tested on a GPU that has the feature.

A GPU test exits with 77 when it cannot run:
no such device, or no compiled shaders (no DXC at build time).
CTest reports that as skipped, and the check table as `PASS+<n>SKIP`.
With `--require gpu` (the default of `--compilers all`) a skipped GPU test on a Windows preset fails the run, so a broken GPU path cannot hide behind a skip.
WSL may skip GPU tests; the Android and OpenHarmony presets build with tests off and run none.

To see validation messages, set `PRISMLAB_VULKAN_VALIDATION=1`; `prismlab_render_device_limits_vulkan_validation` runs with it and fails on any message.

## Golden images

A golden is a stored, reviewed output that a test compares with.

| Golden files | Test | Compared | Update |
|---|---|---|---|
| `Source/Render/Tests/Golden/*.png` | `prismlab_render_*golden*` | statistically: mean channel difference at most 1.0 of 255, at most 0.5 % of the pixels off by more than 12 | `PrismLabRender --viewer-golden <file> --write`, or the matching option of each golden ([RUNNING.md](RUNNING.md#prismlabrender)) |
| `Source/Render/Tests/Golden/MSDFTextZoom*.png` | `prismlab_render_text_golden_*` | against a CPU reference and the stored image | `PrismLabRenderTextGPUTests --write` |
| `Source/Material/Tests/Golden/*.ir`, `*.hlsl`, `Copper.mtlx` | `PrismLabMaterialTests` | text, exactly | run `PrismLabMaterialTests` by hand with `MATERIAL_UPDATE_GOLDEN=1` (refused under CTest) |
| `Tools/CodeFormat/Formatter/Tests/Golden/*.in.cpp`, `*.out.cpp` | the `tools` step | text, exactly | edit the `.out.cpp` by hand |

The image comparison is statistical because Direct3D 12 and Vulkan round differently at triangle edges; one stored image serves every backend.
A failed comparison saves the rendered picture next to the golden, and `--actual-dir DIR` saves it for passing runs too.
Always look at the new picture and the diff before committing an updated golden.

## Sanitizers

```powershell
python -I Tools/Sanitize.py
```

It builds the presets `msvc-asan`, `linux-clang-asan-ubsan` and `linux-clang-tsan` and runs `ctest -L stress` and `ctest -L fuzz` in each.
It is slow, so it is never part of `--compilers all`; `Check.py --sanitizers` runs it as an extra step.
The flags are in [Cmake/Sanitizers.cmake](../Cmake/Sanitizers.cmake).

## Benchmarks

Benchmarks are programs, not CTest entries (except short smoke or self-test runs such as `prismlab_render_stress_bench`, `prismlab_render_viewer_bench`, `prismlab_scene_permute_bench_selftest` and the `CodeFormatBench` run on an empty file).
Measure in Release with nothing else running, in the Visual Studio environment (a developer prompt, or `Tools\VSDev.cmd` before each command):

```powershell
cmake --preset msvc
cmake --build --preset msvc-release --target JobsBench
Build/MSVC/Bin/Release/JobsBench.exe
```

| Area | Programs | Results and how to run them |
|---|---|---|
| Memory | `PrismLabMaterialAllocatorBench` | [Benchmarks/Core.md](Benchmarks/Core.md) |
| Job system | `JobsBench`, `EngineJobsBurstBench`, `EngineJobsFrameBench` | [Benchmarks/Jobs.md](Benchmarks/Jobs.md) |
| Scene | `PrismLabScenePropagationBench` (with `ENGINE_SCENE_BENCH=ON`; `--repeat`, `--sizes` and `--workers` options) | [Benchmarks/Scene.md](Benchmarks/Scene.md) |
| Material compiler | `PrismLabMaterialBench`, `PrismLabMaterialDXCBench` | [Benchmarks/Material.md](Benchmarks/Material.md) |
| Renderer | `PrismLabRender --scene stress --bench --instances N --frames 200` | [Benchmarks/Render.md](Benchmarks/Render.md) |
| Model viewer | `PrismLabRender --viewer grid --bench --instances 5000 --frames 600` | [the Render module page](Modules/Render.md) |
| Other engine and editor benchmarks | `EngineCoreContainerBench`, `EngineCoreLogBench`, `EngineCoreSIMDMathBench`, `EngineCoreStringIDBench`, `EngineGraphBench`, `EngineGraphDODParallelBench`, `EngineReflectBenchTable` (with `ENGINE_REFLECT_BENCH=ON`), `PrismLabFrameGraphPanelBench`, `PrismLabRenderDODParallelBench`, `PrismLabViewerPrepareBench` | run the program; the module pages under [Modules](Modules/Core.md) and the pages above quote the numbers they have |
| metagen | `MetagenBench` | [Metagen/BENCHMARKS.md](Metagen/BENCHMARKS.md) |
| codeformat | `CodeFormatBench` | [CodeFormat/BENCHMARKS.md](CodeFormat/BENCHMARKS.md) |

How to read the result pages:

- Each page names the machine, compiler, configuration and date of its measurements, many also the commit.
  Numbers from another machine are only comparable in ratio.
- A row is the median or the best of several runs; the page says which.
  Medians describe a typical frame, the best run the cost without noise.
- Tables with a thread count show scaling:
  compare a row across thread counts, not across tables measured on different days.
- Where the numbers chose a default, the page says so (the job system's page opens with a summary of its default queue, wake and wait types).
  A later measurement that changes a number then shows which default to revisit.

## CI and releases

This part says what the continuous integration (CI) builds and checks, how a release is cut and packaged, how to run the workflows offline, and how to attach a GPU runner.
Editor setup (VS Code and Zed) is in [BUILDING.md](BUILDING.md#10-editor-setup-vs-code-and-zed).
The workflows in `.github/workflows/` define what GitHub Actions will build, test and package.

### Workflows

Both workflows are in `.github/workflows/`.

- [ci.yml](../.github/workflows/ci.yml) runs on a push to `main`, on pull requests and by hand.
  Its jobs:
  - `linux-gcc`: configure, build and test the `linux-gcc` preset, then `Tools/Lint.py`, `Tools/Format.py --all --check` and `Tools/CheckRepository.py --rule links`.
  - `linux-asan-ubsan`:
    the same tests under AddressSanitizer and UBSan (the `linux-clang-asan-ubsan` preset).
  - `android-arm64`:
    compile only, the native `android-arm64` build with the runner's NDK; no APK and no tests.
  - There is no OpenHarmony job.
    OpenHarmony is built locally (`python -I Tools/Check.py --compilers ohos`, [BUILDING.md](BUILDING.md#8-openharmony)), and [PLATFORM_STATUS.md](PLATFORM_STATUS.md#openharmony) lists what was run.
  - `windows-msvc`: configure, build and test the `msvc` preset (`msvc-release`), then `Tools/Lint.py` and `Tools/CheckRepository.py --rule links`.
  - The test jobs run the CPU and headless `ctest` with GPU tests excluded (`-E gpu`); GPU tests exit 77 without a GPU.
- [release.yml](../.github/workflows/release.yml) runs on a tag `v*` and by hand.
  - It runs `Tools/PackageRelease.py --smoke-test` on Windows (`windows-x64` job) and, for the tools only, on Linux (`linux-tools` job).
    The Windows job installs a pinned Vulkan SDK first, because the editor package holds the compiled shaders; without DXC the script stops before it builds.
  - Every run keeps the archives, the VS Code extension file (`.vsix`) and the checksum files as workflow artifacts.
    A run for a tag also makes a draft GitHub Release with them (`draft-release` job); when the tag has a release already, its files stay as they are.

To cut a release, set its number in the `project()` line of the root `CMakeLists.txt` (and in the test `prismlab_cli_version`, [CMakeLists.txt](../Source/CLI/CMakeLists.txt)): the CLI, the packages and the Android and OpenHarmony apps take it from there.
Then tag the commit with the same number and push the tag:

```powershell
git tag v1.0.0
git push origin v1.0.0
```

### Release archives

`Tools/PackageRelease.py` builds and packs the archives:

```powershell
python -IB Tools/PackageRelease.py --out Dist --smoke-test     # build, pack, then run from a clean temp folder
python -IB Tools/PackageRelease.py --out Dist --skip-build     # pack what is already built
```

The `Dist/` folder at the repository root holds the release downloads and is git-ignored.
The archives:

- `PrismLabTools-Win-x64.zip`: `PrismLabLint.exe`, `CodeFormat.exe`, `Metagen.exe`, `README.txt`, `LICENSE.txt`, `THIRD_PARTY_NOTICES.md`, `licences/` (the licence text of every bundled library, and of the code SDL and Tracy carry).
- `PrismLabEditor-Win-x64.zip`:
  `PrismLabEditor.exe`, `PrismLabCLI.exe`, `dxcompiler.dll` and `dxil.dll` (from the build folder or the SDKs, when found), `Fonts/`, `Tours/`, compiled `Shaders/`, `Assets/`, `Examples/`, `README.txt`, `LICENSE.txt`, `THIRD_PARTY_NOTICES.md`, `licences/`.
- `PrismLabTools-Linux-x64.tar.gz`: the three tools and the same text files (the Linux job).
- `SHA256SUMS.txt`: in `sha256sum -c` format.
  The Linux job names its file `SHA256SUMS-linux.txt` (`--sums-name`), so two machines can upload to one release.
  On Windows, the sums also cover `PrismLab-CodeFormat-<version>.vsix`; the editor zip contains `Samples/` (only `.prismdoc` files: another file there, such as the `.undo` that `--save-document` writes, stops the packing) and `GettingStarted.md`, and both zips contain the guide.
  The smoke test checks the extension package and each guide, and opens every packed `.prismdoc` sample headlessly: each must exit 0 and print no `[WARN]` or `[ERROR]` line, at least three samples must exist, and an exit with 77 (no graphics adapter) is reported as skipped, with the counts of samples opened and skipped.

Packaging rules:

- The Windows jobs run on `windows-2022`.
- The packager never packs a path with a `Debug` folder.
- `PrismLabLint`, `CodeFormat` and `Metagen` are packed only when their `--source-hash` is the hash of the sources in the checkout ([ToolSources.py](../Tools/ToolSources.py)); the smoke test asks the unpacked programs again.
- A program whose file name differs from the expected one only in upper and lower case stops the packing.
- It fails, and never falls back to raw HLSL, when the editor build has no compiled `.spv` or `.dxil` shaders in `Shaders/`.
- On Linux each tool is configured directly with `cmake -G Ninja -DCMAKE_BUILD_TYPE=Release`; no preset is needed.
- The programs link the dynamic C runtime.
  Users need the Microsoft Visual C++ Redistributable 2015-2022 (x64), <https://aka.ms/vs/17/release/vc_redist.x64.exe>, if `VCRUNTIME140.dll` or `MSVCP140.dll` is reported missing; both `README.txt` files say so.

The smoke test unpacks every archive below the system temp folder, outside the repository.
It runs the lint, formatter, `Metagen` and editor programs (the editor with `--smoke`) with a `PATH` of the Windows folders only, so a missing DLL or a path into the repository fails it.

### Run the CI offline with act

[nektos/act](https://github.com/nektos/act) runs a workflow in Docker containers.
It runs Linux jobs only: `windows-msvc` and the Windows job of `release.yml` need a real Windows machine.

1. Install it once, start Docker Desktop and wait for "Engine running":

   ```powershell
   winget install nektos.act
   docker info                                     # must print a Server section
   ```

2. List the jobs, run a dry run, then run a job:

   ```powershell
   act --list -W .github/workflows/ci.yml          # parses the file; needs no Docker
   act -n -W .github/workflows/ci.yml -j linux-gcc # dry run
   act -W .github/workflows/ci.yml -j linux-gcc -P ubuntu-latest=catthehacker/ubuntu:act-latest
   ```

`act` reads the Git repository of the folder it runs in, so run it from the repository root.

### Self-hosted Windows runner (RTX GPU tests)

Hosted runners have no GPU, so the Vulkan and Direct3D 12 tests skip there.
A runner on your own PC can run them:

1. In the repository, open **Settings > Actions > Runners > New self-hosted runner > Windows x64**.
   Follow the download and `config.cmd --url ... --token ... --labels gpu,rtx` commands it shows.
2. Run `run.cmd` in a logged-in session, or install it as a service with the user account that owns the GPU (a service in session 0 may not see the GPU).
3. Add a job that targets the labels:

   ```yaml
   windows-gpu:
       runs-on: [self-hosted, windows, gpu]
       steps:
           - uses: actions/checkout@v4
             with: { submodules: recursive }
           - run: python -IB Tools/Toolchains.py run msvc -- cmake --preset msvc
           - run: python -IB Tools/Toolchains.py run msvc -- cmake --build --preset msvc-release
           - run: python -IB Tools/Toolchains.py run msvc -- ctest --preset msvc-release --output-on-failure
   ```

Never run pull requests from forks on a self-hosted runner: they execute code on your machine.
Use `if: github.event.pull_request.head.repo.full_name == github.repository`, or run the job on `push` and `workflow_dispatch` only.

## Manual testing

[MANUAL_TESTING.md](MANUAL_TESTING.md) is a 30-minute tour of everything that needs eyes:
each scene, the interaction demos, MaterialX, Android and Linux, with pictures to compare with.
[PLATFORM_STATUS.md](PLATFORM_STATUS.md) records what has run on which platform.
