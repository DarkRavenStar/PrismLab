# Developer tools

This page is a short guide to the programs and scripts in the [Tools](../../Tools) folder.
It is for a contributor who needs to know what each one does and where its full documentation is.
[TOOLS.md](../TOOLS.md) is the overview; [TESTING.md](../TESTING.md) covers `Check.py` in detail.

## Programs

- `metagen`: code generator for reflection and tables ([README](../Metagen/README.md)).
- `codeformat`: C++ formatter and formatting server ([README](../CodeFormat/Formatter.md)).
- `prismlab_lint`: the C++ engine of the rules in `lint_rules.toml`.
  `Lint.py` launches it and builds it when it is missing or stale ([README](../Lint/README.md)).
- `style`: the coding standard and formatter fixtures ([README](../Style/Setup.md)).

## Scripts

Run them from the repository root, for example `python -I Tools/Check.py --compilers window`.

### Build and test

- `Check.py`:
  configure, build, test, smoke run and manifest check per compiler, plus the format, lint, tools, SPIR-V and window checks.
  It prints a matrix of the results, and a second table with the seconds of every step.
  The flags and steps are in [TESTING.md](../TESTING.md#the-check-script).
  Extra facts:
  - The format check builds `Tools/CodeFormat` once, into `Tools/CodeFormat/Formatter/build/msvc` (`build/gate-gcc` with GCC where there is no MSVC); `--clean-after` keeps that build.
  - Iterate with `python -I Tools/Check.py --fast`; run `--compilers all` once before committing.
  - A row `gltf_samples<TAB><Models folder of a glTF-Sample-Assets clone>` in the untracked `deps.local.tsv` makes the glTF sample-model test run.
    The note column says `gltf samples: exercised` or `not exercised`.
  - It reports free disk space:
    one line at the start and one above the total, and a `disk:` line at the end of every compiler step log.
    This is a report only; no step fails because of it.
  - A skipped test (exit code 77, for example a GPU test without an adapter) is not a pass: the cell reads `PASS+<n>SKIP`.
    `--require gpu`, `--require dxc` and `--require extension` turn the matching skips into failures; all three are on by default with `--compilers all`.
  - A requested compiler that is not installed fails the run (cell `MISSING`); `--allow-missing a,b` lets the named presets be absent.
- `TestMemoryCap.py`:
  runs one command inside a Windows Job Object that caps its commit: `python -I Tools/TestMemoryCap.py --limit-mb 1024 -- <command>`.
  It is the CTest launcher on the Windows presets.
- `Sanitize.py` (`sanitize.bat`): builds the presets `msvc-asan`, `linux-clang-asan-ubsan` and `linux-clang-tsan` (flags in `Cmake/Sanitizers.cmake`) and runs `ctest -L stress` and `ctest -L fuzz`.
  Tests are labelled with `engine_add_tests(... LABELS stress|fuzz)`.
  No test is excluded; only the Windows AddressSanitizer preset (`msvc-asan`) has no fiber backend, so its `SUSPEND_FIBER` waits run as `HELP`; the Linux sanitizer presets run fibers.
  It is slow and not part of `--compilers all`.
- `TestMatrix.py` (`test_matrix.bat`) with `matrix.tsv`: the option matrix.
  Each row of `matrix.tsv` sets several CMake options (allocator mode, heap, profiler, SIMD fallback, reflection batch size, job queues, job method variants, build type).
  The script configures, builds and tests the tree again for it in `build/matrix/<name>`.
  - `list` prints the rows, `run NAME` runs one, `all` runs every row, `--dry-run` prints the commands without running them, `--selftest` checks the script.
  - A full matrix run takes long and uses the whole machine, so start it from your own build runner.
  - A new combination is one more line in `matrix.tsv`; the header of the script has the exit codes.
- `Toolchains.py`: finds the compilers and CMake presets that `Check.py` uses (`list`, `run <preset> -- <command>`, `host-metagen`, `selftest`).
  After each MSVC-family configure, `Check.py` compares `CMAKE_LINKER`, `CMAKE_AR` and the compiler in `CMakeCache.txt` with the Visual Studio pinned in `build/vs-install.txt`.
  A tool from another install deletes `build/<preset>` and configures once more, and the summary note shows the MSVC version used.
- `Deps.py`:
  manages the pinned third-party submodules listed in `deps.tsv` (`status`, `init`, `pin`, `bump`, `link`).
- `Android.py`: builds, installs and runs the Android project.
- `OHOS.py`:
  runs the renderer's capability report and golden checks on an OpenHarmony x86_64 emulator and pulls the images.
- `CompileShaders.py`: compiles the HLSL shaders to DXIL and SPIR-V.
  DXC is found in one order by Python (`tool_common.find_vulkan_tool`) and C++ (`material::FindDXC`, `Source/Material/ShaderService.cpp`): an explicit path (`--dxc`, or the `ShaderService` description), the `PRISMLAB_DXC` environment variable, `$VULKAN_SDK/Bin`, then `PATH`.
  A missing DXC fails (exit 2) unless `--allow-missing` is given; the CMake build passes it unless `PRISMLAB_REQUIRE_DXC` is ON (`Check.py --require dxc` sets it).
- `SceneScreenshots.py`:
  runs the editor headless on every demo scene and checks the screenshots.
- `vsdev.cmd`:
  loads the Visual Studio build environment and runs the command given after it.

### Checks

- `IncludeOrder.py` (`include_order.bat`): the include rule `[header.incl.order]` of `Docs/Style/CodingStandard.h`.
  It quotes project, third-party and `Tools/Common` headers and sorts every include run into six groups (own header, standard, other angled, third party, same folder, project).
  - `--dry-run` prints what would change (the default), `--check` exits 1 when a file would change (a `Check.py` lint step), and `--apply` rewrites the files.
  - `--selftest` checks the rules and that the `IncludeCategories` of `.clang-format` give the same groups.
  - A quoted include that a same-named file next to the includer would shadow stays angled and is listed.
  - The header of the script has the rules and exit codes.
- `CheckDocLinks.py`:
  checks the links of the learning guides in `Docs/Learn` (and `Docs/WALKTHROUGH.md` when that file exists), and the `// Guide:` comments in the code.
  Pass Markdown paths to check other files.
- `WindowWatch.py`:
  a read-only watcher that logs every window that becomes visible, with its process and command line.
  - Windows of processes that descend from the watching process (and the WSLg bridge after a descendant `wsl.exe`) count as culprits.
    Ancestors (the terminal, the desktop app) and unrelated processes never do.
  - `python -I Tools/WindowWatch.py -- <command>` watches while a command runs.
  - `--selftest` checks the rules on a synthetic process table.
  - It never sends input or touches a window.
- `WSLCrashDumps.py`:
  what `Check.py` uses to judge the dumps WSL writes to `%TEMP%/wsl-crashes` while a Linux test step or the sanitizer step runs.
  A new dump of a program under that step's build folder fails the step, is reported with program, signal and size, and is deleted.
  Files from before the step and files of other programs are kept.
  `--selftest` checks this on synthetic files, without WSL.
- `SymbolizeCrash.py`: turns a crash report from `engine::platform` into function names.
  It applies to Linux, Android and HarmonyOS, and uses kept unstripped files matched by build id (`--symbols`, `--symbolizer`).
  `--selftest` checks the parser.
