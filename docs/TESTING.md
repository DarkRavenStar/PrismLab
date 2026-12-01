# Testing PrismLab

One script builds and tests everything: [tools/check.py](../tools/check.py).
Below it is CTest, which runs the unit tests, the GPU tests and the golden-image comparisons of each preset.
This page explains both, how golden images are kept up to date, the sanitizer runs and the benchmarks.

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

```powershell
python -I tools/check.py --fast                 # while working: msvc only (linux-gcc off Windows), without the Release build and the standalone engine step
python -I tools/check.py                        # the default compiler: window (MinGW GCC) on Windows, linux-gcc elsewhere
python -I tools/check.py --compilers msvc,clang # a list of presets
python -I tools/check.py --compilers all        # every preset: run this before a commit
```

`check.bat` in the repository root runs the same script with the same flags.
With only Visual Studio installed, use `--fast` or `--compilers msvc`: the default `window` preset needs MinGW GCC and otherwise reports `MISSING`.

For each selected preset it runs five steps:

| Step | What it does |
|---|---|
| `configure` | `cmake --preset <preset>`; cross presets build a host `metagen` first |
| `build` | `cmake --build --preset <preset>` |
| `test` | `ctest --preset <preset> -j <up to 8> --timeout 600`; a preset run through WSL also fails when one of its programs leaves a crash dump in `%TEMP%/wsl-crashes`, which is then reported and deleted ([wsl_crash_dumps.py](../tools/wsl_crash_dumps.py)) |
| `smoke` | `prismlab_editor --smoke`, which must print `smoke ok: 3 frames`; cross presets instead check that the material library holds the generated node catalogue |
| `manifest` | every Windows program has an embedded `asInvoker` manifest and no name Windows takes for an installer (`setup`, `install`, `update`, `patch`, `upgrade`) |

With `msvc` selected (not with `--fast`) a second row, `msvc-rel`, configures and builds Release.

Then, once per run:

| Step | What it does |
|---|---|
| `format` | `clang-format`, then [codeformat](../tools/CodeFormat/formatter/README.md), in check mode over `Engine`, `Source`, `tests`, `tools/metagen` and `docs/style` (the formatter's own sources in the `tools/CodeFormat` submodule follow that repository's style and are built and tested, not format-checked); differences are a WARN unless `--enforce-format` is given; SKIP when codeformat cannot be built (neither MSVC nor GCC), when it was built with GCC and `clang-format` is not on `PATH`, or with `--format-clang-only` and no `clang-format` |
| `lint` | [check_layers.py](../tools/check_layers.py) (no link to a higher layer), [check_integration.py](../tools/check_integration.py) (no bypass of the shared job system or registry), [check_comment_identifiers.py](../tools/check_comment_identifiers.py) (member names in comments exist), [check_reflected_types.py](../tools/check_reflected_types.py) (`*Settings`, `*Desc`, `*Stats`, `*Options` structs are reflected), the selftests of `include_order.py`, `window_watch.py` and `wsl_crash_dumps.py`, `include_order.py --check`, and [check_doc_links.py](../tools/check_doc_links.py) (the links of the learning guides) |
| `tools` | the codeformat golden tests and `test_cli.py`, `tools/style/test_golden.py`, `toolchains.py selftest`, `check.py --selftest`, and the unit tests of the VS Code extension in `tools/CodeFormat/vscode` when Node, npm and its installed packages are present; a host with neither MSVC nor GCC to build codeformat skips its tests (and `test_golden.py` when `clang-format` is not on PATH), names them and runs the rest |
| `spirv` | `spirv-val` on every SPIR-V blob of the built presets; SKIP without the Vulkan SDK |
| `engine` | the engine built and tested on its own with MSVC (only when `msvc` is selected, not with `--fast`) |
| `windows` | fails when any build or test process opened a visible window: every check runs in the background |

### Flags

| Flag | Effect |
|---|---|
| `--fast` | one compiler (`msvc` on Windows, `linux-gcc` elsewhere), no Release build and no standalone engine step |
| `--compilers a,b` / `all` | the presets to run; `ohos` is short for `ohos-arm64`; `all` is every preset in `tools/toolchains.py` except the sanitizer ones |
| `--config Release` | Release, for `msvc` only; every other preset has a Debug build and test preset only (default `Debug`) |
| `--skip a,b` | skip once-per-run steps by name: `format`, `lint`, `tools`, `spirv`, `engine`, `windows`, `sanitizers`, `release`, `tidy` |
| `--tidy` | also run the clang-tidy step |
| `--require gpu,dxc` | a skipped GPU test on a Windows preset fails, and a missing DXC fails the shader step; on by default with `--compilers all`; `--require none` turns it off |
| `--allow-missing a,b` | these presets may be absent (SKIP); any other requested preset that is not installed fails as `MISSING` |
| `--enforce-format` | formatting differences fail the run |
| `--format-clang-only` | check formatting with `clang-format` alone |
| `--clean-after` | delete each preset's build folder once all its steps passed (its SPIR-V blobs are validated first), for a nearly full disk; not together with `--tidy` |
| `--sanitizers` | also run [sanitize.py](#sanitizers) (slow) |
| `-v` | print the output of every step |

The exit code is the number of failed steps, so 0 means everything passed.
The log of every step is in `build/check-logs/<preset>-<step>.log`; a failed step also prints its last 25 lines.

Limits that protect the machine:

- Every test runs under a 1 GB per-process commit cap on the Windows presets ([test_memory_cap.py](../tools/test_memory_cap.py) as the CTest launcher); a test that commits more fails and is named.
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

| Cell | Meaning |
|---|---|
| `PASS` | the step passed |
| `PASS+<n>SKIP` | it passed, but n tests skipped (exit code 77, for example a GPU test without a suitable adapter), or for the `tools` step n of its parts did not run (for example no compiler to build codeformat); what was skipped is listed above the table |
| `FAIL` | the step failed; its log names the cause |
| `MISSING` | the preset's toolchain is not installed ([BUILDING.md](BUILDING.md#prerequisites)); counts as a failure unless named in `--allow-missing` |
| `SKIP` | not run, with the reason printed |
| `WARN` | only for `format`: files differ from the formatter's output |
| `n/a` | the step does not apply: tests of a cross build, a manifest on Linux or zig |

The note column says whether the glTF sample-model test ran.
To run it, clone [glTF-Sample-Assets](https://github.com/KhronosGroup/glTF-Sample-Assets) and add the row `gltf_samples<TAB><its Models folder>` to the untracked file `deps.local.tsv`.
A second table prints the seconds of every step.

## CTest

Inside a configured build folder the usual CTest commands work:

```powershell
ctest --preset msvc                           # everything
ctest --preset msvc -R entities                    # tests whose name matches a regular expression
ctest --preset msvc -L stress                 # by label: stress (lock-free and threaded code) or fuzz (damaged input)
ctest --preset msvc -N                        # list the tests without running them
ctest --preset msvc -R prismlab_render_ --output-on-failure -V
```

Every engine module has a test program (`engine_<module>_tests`); PrismLab's own are under `Source/*/Tests` and `tests/`.
Three lint scripts run in CTest too, as `prismlab_check_layers`, `prismlab_check_integration` and `prismlab_check_reflected_types`.

A test program can run on its own, which is the fastest way to step through one test.
Every unit test program uses [doctest](https://github.com/doctest/doctest) ([Engine/Test](../Engine/Test/README.md)): `-tc=<name>` runs one test case and `-ltc` lists them; the GPU test programs have their own `main` and take `--backend <name>`.
`metagen_tests` and `codeformat_tests` (tools) are doctest programs too; `METAGEN_UPDATE_GOLDEN=1` makes the metagen golden tests rewrite their files, `CODEFORMAT_CORPUS` adds files to the codeformat incremental-lex check.

`entities` also has compile-fail tests: small programs that must not compile, each checked against the expected compiler message.

## GPU tests

The GPU tests render offscreen and read the picture back.
Each one is registered once per backend, with the backend in its name:

| Suffix | Backend |
|---|---|
| `_direct3d12` | SDL GPU on Direct3D 12 |
| `_sdlgpu-vulkan` | SDL GPU on Vulkan |
| `_vulkan` | the native Vulkan 1.3 backend (`prismlab_editor_screenshot_gpu_vulkan` is SDL GPU) |

The preview golden, GPU culling and occlusion tests also run with each feature tier turned off (`_vulkan_without_<tier>`), and some viewer pictures with all tiers off, so those fallback paths are tested on a GPU that has the feature.

A GPU test exits with 77 when it cannot run: no such device, or no compiled shaders (no DXC at build time).
CTest reports that as skipped, and the check table as `PASS+<n>SKIP`.
With `--require gpu` (the default of `--compilers all`) a skipped GPU test on a Windows preset fails the run, so a broken GPU path cannot hide behind a skip.
WSL and the Android presets may skip GPU tests.

To see validation messages, set `PRISMLAB_VULKAN_VALIDATION=1`; `prismlab_render_device_limits_vulkan_validation` runs with it and fails on any message.

## Golden images

A golden is a stored, reviewed output that a test compares with.

| Golden files | Test | Compared | Update |
|---|---|---|---|
| `Source/Render/Tests/Golden/*.png` | `prismlab_render_*golden*` | statistically: mean channel difference at most 1.0 of 255, at most 0.5 % of the pixels off by more than 12 | `prismlab_render --viewer-golden <file> --write` (the matching option of each golden; see [RUNNING.md](RUNNING.md#prismlab_render)) |
| `Source/Render/Tests/Golden/msdf_text_zoom_*.png` | `prismlab_render_text_golden_*` | against a CPU reference and the stored image | `prismlab_render_text_gpu_tests --write` |
| `Source/Material/Tests/Golden/*.ir`, `*.hlsl`, `copper.mtlx` | `prismlab_material_tests` | text, exactly | run `prismlab_material_tests` by hand with `MATERIAL_UPDATE_GOLDEN=1` (refused under CTest) |
| `tools/CodeFormat/formatter/tests/golden/*.in.cpp`, `*.out.cpp` | the `tools` step | text, exactly | edit the `.out.cpp` by hand |

The image comparison is statistical because Direct3D 12 and Vulkan round differently at triangle edges; one stored image serves every backend.
A failed comparison saves the rendered picture next to the golden, and `--actual-dir DIR` saves it for passing runs too.
Always look at the new picture and the diff before committing an updated golden.

## Sanitizers

```powershell
python -I tools/sanitize.py
```

It builds the presets `msvc-asan`, `linux-clang-asan-ubsan` and `linux-clang-tsan` and runs `ctest -L "stress|fuzz"` in each.
It is slow, so it is never part of `--compilers all`; `check.py --sanitizers` runs it as an extra step.
The flags are in [cmake/Sanitizers.cmake](../cmake/Sanitizers.cmake).

## Benchmarks

Benchmarks are programs, not CTest entries (except the short smoke runs `prismlab_render_stress_bench` and `prismlab_render_viewer_bench`).
Measure in Release with nothing else running, in the Visual Studio environment (a developer prompt, or `tools\vsdev.cmd` before each command):

```powershell
cmake --preset msvc
cmake --build --preset msvc-release --target jobs_bench
build/msvc/bin/Release/jobs_bench.exe
```

| Area | Programs | Results and how to run them |
|---|---|---|
| Memory | `prismlab_material_allocator_bench` | [Engine/Core/BENCHMARKS.md](../Engine/Core/BENCHMARKS.md) |
| Job system | `jobs_bench`, `engine_jobs_burst_bench`, `engine_jobs_frame_bench` | [Engine/Jobs/BENCHMARKS.md](../Engine/Jobs/BENCHMARKS.md) |
| entity store | `engine_entities_bench`, `engine_entities_create_bench`, `engine_entities_iter_bench`, `engine_entities_schedule_bench`, `prismlab_scene_entities_bench` (the `engine_entities_*` ones need `-DENGINE_ENTITIES_BENCH=ON`) | [Engine/Entities/BENCHMARKS.md](../Engine/Entities/BENCHMARKS.md) |
| Scene | `prismlab_scene_propagation_bench` (`--backend both` for DOD against entity store) | [Source/Scene/BENCHMARKS.md](../Source/Scene/BENCHMARKS.md) |
| Material compiler | `prismlab_material_bench`, `prismlab_material_dxc_bench` | [Source/Material/BENCHMARKS.md](../Source/Material/BENCHMARKS.md) |
| Renderer | `prismlab_render --scene stress --bench --instances N --frames 200` | [Source/Render/BENCHMARKS.md](../Source/Render/BENCHMARKS.md) |
| Model viewer | `prismlab_render --viewer grid --bench --instances 5000 --frames 600` | [Source/Render/README.md](../Source/Render/README.md) |
| metagen | `metagen_bench` | [tools/metagen/BENCHMARKS.md](../tools/metagen/BENCHMARKS.md) |
| codeformat | `codeformat_bench` | [tools/CodeFormat/formatter/BENCHMARKS.md](../tools/CodeFormat/formatter/BENCHMARKS.md) |

How to read the result pages:

- Each page names the machine, compiler, configuration and date of its measurements, many also the commit; numbers from another machine are only comparable in ratio.
- A row is the median or the best of several runs; the page says which.
  Medians describe a typical frame, the best run the cost without noise.
- Tables with a thread count show scaling: compare a row across thread counts, not across tables measured on different days.
- Where the numbers chose a default, the page says so (the job system's page opens with a summary of its default queue, wake and wait types), so a later measurement that changes a number shows which default to revisit.

## Manual testing

[MANUAL_TESTING.md](MANUAL_TESTING.md) is a 30-minute tour of everything that needs eyes: each scene, the interaction demos, MaterialX, Android and Linux, with pictures to compare with.
[PLATFORM_STATUS.md](PLATFORM_STATUS.md) records what has run on which platform.
