# Testing PrismLab

This page explains how to run the tests:
the one script that builds and tests everything, CTest underneath it, the GPU tests, golden images, sanitizers and benchmarks.
It is for a contributor who wants to check a change before committing.

## Contents

- [The check script](#the-check-script)
- [Reading the result table](#reading-the-result-table)
- [CTest](#ctest)
- [GPU tests](#gpu-tests)
- [Golden images](#golden-images)
- [Sanitizers](#sanitizers)
- [Benchmarks](#benchmarks)
- [Manual testing](#manual-testing)

## The check script

[Tools/Check.py](../Tools/Check.py) configures, builds and tests every preset you ask for, then runs the checks that are not tied to one preset.

```powershell
python -I Tools/Check.py --fast                 # while working: msvc only (linux-gcc off Windows), without the Release build
python -I Tools/Check.py                        # the default compiler: window (MinGW GCC) on Windows, linux-gcc elsewhere
python -I Tools/Check.py --compilers msvc,clang # a list of presets
python -I Tools/Check.py --compilers all        # every preset: run this before a commit
```

`check.bat` in the repository root runs the same script with the same flags.
With only Visual Studio installed, use `--fast` or `--compilers msvc`: the default `window` preset needs MinGW GCC and otherwise reports `MISSING`.

### What one run does

For each selected preset the script runs five steps, in this order:

1. `configure`:
   `cmake --preset <preset>`.
   Cross presets build a host `metagen` first.
2. `build`: `cmake --build --preset <preset>`.
3. `test`: `ctest --preset <preset> -j <up to 8> --timeout 600`.
   A preset run through WSL also fails when one of its programs leaves a crash dump in `%TEMP%/wsl-crashes`; the dump is reported and deleted ([WSLCrashDumps.py](../Tools/WSLCrashDumps.py)).
4. `smoke`: `prismlab_editor --smoke`, which must print `smoke ok: 3 frames`.
   Cross presets instead check that the material library holds the generated node catalogue.
5. `manifest`:
   every Windows program has an embedded `asInvoker` manifest and no name Windows takes for an installer (`setup`, `install`, `update`, `patch`, `upgrade`).

With `msvc` selected (not with `--fast`) a second row, `msvc-rel`, configures and builds Release.

Then, once per run:

1. `format`: `clang-format`, then [codeformat](CodeFormat/Formatter.md), in check mode over the folders listed under `[format]` in [lint_rules.toml](../Tools/lint_rules.toml).
   These are `Source`, `Tests`, `Tools/Metagen`, `Tools/Common`, the formatter's own sources, tests and benchmark, the sources and tests of `Tools/Lint`, and `Docs/Style`.
   Differences are a FAIL by default and a WARN with `--no-enforce-format`.
   A format check that cannot run is a FAIL by default and a SKIP with `--no-enforce-format`; a formatter that cannot be built is always a FAIL.
2. `lint`:
   - [CheckLayers.py](../Tools/CheckLayers.py): no link to a higher layer.
   - [CheckIntegration.py](../Tools/CheckIntegration.py): no bypass of the shared job system or registry.
   - [CheckCommentIdentifiers.py](../Tools/CheckCommentIdentifiers.py): member names in comments exist.
   - [CheckReflectedTypes.py](../Tools/CheckReflectedTypes.py): `*Settings`, `*Desc`, `*Stats` and `*Options` structs are reflected.
   - The selftests of `IncludeOrder.py`, `WindowWatch.py`, `WSLCrashDumps.py` and `Lint.py`, then `IncludeOrder.py --check`.
   - [CheckDocLinks.py](../Tools/CheckDocLinks.py): the links of the learning guides.
   - The rules of [lint_rules.toml](../Tools/lint_rules.toml) run by [Lint.py](../Tools/Lint.py):
     hot-module containers, function length, control nesting, local types, acronym casing, regex rules and the anonymous-namespace count.
3. `tools`:
   the codeformat tests and `TestCLI.py`, `lint_tests` (the lint rules' unit tests, built from `Tools/Lint` with its own preset), `Tools/Style/TestGolden.py`, `Toolchains.py selftest`, `Check.py --selftest`, the unit tests of the Android, OpenHarmony and window-size scripts, and the unit tests of the VS Code extension in `Tools/CodeFormat/vscode` when Node, npm and its installed packages are present.
   A host that cannot build codeformat skips its tests, skips `TestGolden.py` when `clang-format` is not on `PATH`, and skips `lint_tests` without `cmake` or `ThirdParty/doctest`; the step names what it skipped and runs the rest.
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
The log of every step is in `build/check-logs/<preset>-<step>.log`; a failed step also prints its last 25 lines.

Limits that protect the machine:

- Every test runs under a 1 GB per-process commit cap on the Windows presets ([TestMemoryCap.py](../Tools/TestMemoryCap.py) as the CTest launcher); a test that commits more fails and is named.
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
- `WARN`: for `format` (files differ from the formatter's output) and for `tidy` (findings).
- `n/a`:
  the step does not apply, for example tests of a cross build or a manifest on Linux or zig.

The note column says whether the glTF sample-model test ran.
To run it, clone [glTF-Sample-Assets](https://github.com/KhronosGroup/glTF-Sample-Assets) and add the row `gltf_samples<TAB><its Models folder>` to the untracked file `deps.local.tsv`.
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

Most engine modules have a test program, named `engine_<module>_tests` (for example `engine_core_tests`); PrismLab's own are under `Source/*/Tests` and `Tests/`.
Eight lint scripts run in CTest too, as `prismlab_check_layers`, `prismlab_check_integration`, `prismlab_check_reflected_types`, `prismlab_check_lint_caps`, `prismlab_check_notices`, `prismlab_check_test_trailer`, `prismlab_check_include_caps` and `prismlab_check_natvis_coverage`.

A test program can run on its own, which is the fastest way to step through one test.
Every unit test program uses [doctest](https://github.com/doctest/doctest) ([Source/Test](Modules/Test.md)): `-tc=<name>` runs one test case and `-ltc` lists them.
The GPU test programs have their own `main` and take `--backend <name>`.
`metagen_tests` and `codeformat_tests` (tools) are doctest programs too.
`METAGEN_UPDATE_GOLDEN=1` makes the metagen golden tests rewrite their files, and `CODEFORMAT_CORPUS` adds files to the codeformat incremental-lex check.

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
WSL and the Android presets may skip GPU tests.

To see validation messages, set `PRISMLAB_VULKAN_VALIDATION=1`; `prismlab_render_device_limits_vulkan_validation` runs with it and fails on any message.

## Golden images

A golden is a stored, reviewed output that a test compares with.

| Golden files | Test | Compared | Update |
|---|---|---|---|
| `Source/Render/Tests/Golden/*.png` | `prismlab_render_*golden*` | statistically: mean channel difference at most 1.0 of 255, at most 0.5 % of the pixels off by more than 12 | `prismlab_render --viewer-golden <file> --write`, or the matching option of each golden ([RUNNING.md](RUNNING.md#prismlab_render)) |
| `Source/Render/Tests/Golden/msdf_text_zoom_*.png` | `prismlab_render_text_golden_*` | against a CPU reference and the stored image | `prismlab_render_text_gpu_tests --write` |
| `Source/Material/Tests/Golden/*.ir`, `*.hlsl`, `copper.mtlx` | `prismlab_material_tests` | text, exactly | run `prismlab_material_tests` by hand with `MATERIAL_UPDATE_GOLDEN=1` (refused under CTest) |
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

Benchmarks are programs, not CTest entries (except the short smoke runs `prismlab_render_stress_bench` and `prismlab_render_viewer_bench`).
Measure in Release with nothing else running, in the Visual Studio environment (a developer prompt, or `Tools\vsdev.cmd` before each command):

```powershell
cmake --preset msvc
cmake --build --preset msvc-release --target jobs_bench
build/msvc/bin/Release/jobs_bench.exe
```

| Area | Programs | Results and how to run them |
|---|---|---|
| Memory | `prismlab_material_allocator_bench` | [Benchmarks/Core.md](Benchmarks/Core.md) |
| Job system | `jobs_bench`, `engine_jobs_burst_bench`, `engine_jobs_frame_bench` | [Benchmarks/Jobs.md](Benchmarks/Jobs.md) |
| Scene | `prismlab_scene_propagation_bench` (with `ENGINE_SCENE_BENCH=ON`; `--repeat`, `--sizes` and `--workers` options) | [Benchmarks/Scene.md](Benchmarks/Scene.md) |
| Material compiler | `prismlab_material_bench`, `prismlab_material_dxc_bench` | [Benchmarks/Material.md](Benchmarks/Material.md) |
| Renderer | `prismlab_render --scene stress --bench --instances N --frames 200` | [Benchmarks/Render.md](Benchmarks/Render.md) |
| Model viewer | `prismlab_render --viewer grid --bench --instances 5000 --frames 600` | [the Render module page](Modules/Render.md) |
| Other engine and editor benchmarks | `engine_core_container_bench`, `engine_core_log_bench`, `engine_core_simd_math_bench`, `engine_core_string_id_bench`, `engine_graph_bench`, `engine_graph_dod_parallel_bench`, `engine_reflect_bench_table` (with `ENGINE_REFLECT_BENCH=ON`), `prismlab_frame_graph_panel_bench`, `prismlab_render_dod_parallel_bench`, `prismlab_viewer_prepare_bench` | run the program; the module pages under [Modules](Modules/Core.md) and the pages above quote the numbers they have |
| metagen | `metagen_bench` | [Metagen/BENCHMARKS.md](Metagen/BENCHMARKS.md) |
| codeformat | `codeformat_bench` | [CodeFormat/BENCHMARKS.md](CodeFormat/BENCHMARKS.md) |

How to read the result pages:

- Each page names the machine, compiler, configuration and date of its measurements, many also the commit.
  Numbers from another machine are only comparable in ratio.
- A row is the median or the best of several runs; the page says which.
  Medians describe a typical frame, the best run the cost without noise.
- Tables with a thread count show scaling:
  compare a row across thread counts, not across tables measured on different days.
- Where the numbers chose a default, the page says so (the job system's page opens with a summary of its default queue, wake and wait types).
  A later measurement that changes a number then shows which default to revisit.

## Manual testing

[MANUAL_TESTING.md](MANUAL_TESTING.md) is a 30-minute tour of everything that needs eyes:
each scene, the interaction demos, MaterialX, Android and Linux, with pictures to compare with.
[PLATFORM_STATUS.md](PLATFORM_STATUS.md) records what has run on which platform.
