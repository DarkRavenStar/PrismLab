# tools

Developer tools of the PrismLab repository.

## Programs

- `metagen`: code generator for reflection and tables ([README](metagen/README.md)).
- `codeformat`: C++ formatter and formatting server ([README](CodeFormat/formatter/README.md)).
- `CodeFormat/vscode`: the formatter's VS Code extension, with designated-initializer helpers and formatting ([README](CodeFormat/vscode/README.md)).
- `style`: the coding standard the formatter follows.

## Scripts

Run from the repository root, for example `python -I tools/check.py --compilers window`.

- `rename_members.py`: renames struct data members and every use from a TSV map (`rename_members_xyzw_rgba.tsv`: `m_X` to `x` and so on), including natvis, metagen goldens and reflected names.
  `python -I tools/rename_members.py --map tools/rename_members_xyzw_rgba.tsv --dry-run` prints counts, ambiguous files and a sample diff; `--apply` rewrites; `--selftest` checks the tool.
  Names that other structs declare too are renamed only in files that mention a mapped type and no other declarer; the rest are listed, not changed. The header of the script has the rules.
- `include_order.py` (`include_order.bat`): the include rule `[header.incl.order]` of `docs/style/CodingStandard.h`: quotes project, third-party and tools/common headers and sorts every include run into six groups (own header, standard, other angled, third party, same folder, project).
  `--dry-run` prints what would change (default), `--check` exits 1 when a file would change (a `check.py` lint step), `--apply` rewrites the files, `--selftest` checks the rules and that `.clang-format` `IncludeCategories` give the same groups.
  A quoted include that a same-named file next to the includer would shadow stays angled and is listed; `*.systems.inl`, `*.access.inl` and `*.category.inl` includes keep their position. The header of the script has the rules and exit codes.
- `test_matrix.py` (`test_matrix.bat`) with `matrix.tsv`: the option matrix.
  Each row of `matrix.tsv` sets several CMake options (allocator mode, heap, profiler, SIMD fallback, entity store layers, precompiled header, job queues, job method variants, scene backend, build type); the script configures, builds and tests the tree again for it in `build/matrix/<name>`.
  It writes only under `build/`, so run it in a folder you build in: `python -I tools/test_matrix.py all`.
  A full matrix run takes long and uses the whole machine, so start it from your own build runner.
  `list` prints the rows, `run NAME` runs one, `--dry-run` prints the commands without running them, `--selftest` checks the script.
  A new combination is one more line in `matrix.tsv`; the header of the script has the exit codes.
- `check.py`: configure, build, test, smoke run and manifest check per compiler, plus the format, lint, tools, SPIR-V, engine and window checks.
  A Linux test step that leaves a WSL crash dump in `%TEMP%/wsl-crashes` fails (`wsl_crash_dumps.py`, below).
  It prints a matrix of the results.
  - The format check builds `tools/CodeFormat` once, into `tools/CodeFormat/formatter/build/msvc`.
    `--clean-after` keeps that build.
    Files that differ are a WARN line.
    `--enforce-format` makes them fail the run.
  - Iterate with `python -I tools/check.py --fast` (one compiler, msvc on Windows, without the Release build and the standalone engine step), run `--compilers all` once before committing.
  - `--clean-after` deletes each preset's build folder once all its steps passed (for a nearly full disk).
  - A row `gltf_samples<TAB><Models folder of a glTF-Sample-Assets clone>` in the untracked `deps.local.tsv` makes the glTF sample-model test run.
    The note column says `gltf samples: exercised` or `not exercised`.
    A machine without such a row reports `not exercised`.
  - Prints the seconds of every step.
  - Reports free disk space: one line at the start and one above the total, and a `disk:` line at the end of every compiler step log with the free space before and after that step.
    It is a report only; no step fails because of it.
  - `ctest` runs with `-j`.
    Tests that use a GPU device share the `gpu` resource lock, so they run one at a time.
  - Ends with a `windows` step that fails when a build or test child process opened a visible window.
    The checks are background-only.
    `--skip windows` turns the step off.
  - `--selftest` checks the script's own judgements (merged step results, SKIP, partial passes) and builds nothing; the `tools` step runs it.
  - A `tools` step that passed while some of its parts could not run reads `PASS+<n>SKIP`; the line above the table names them.
  - A requested compiler or toolchain that is not installed fails the run (cell `MISSING`).
    `--allow-missing a,b` lets the named presets be absent (they print `SKIP`).
  - A skipped test (exit code 77, for example a GPU test without an adapter) is not a pass: the cell reads `PASS+<n>SKIP` and the skipped names are listed.
    `--require gpu` turns a skipped GPU test on a Windows preset into a failure; `--require dxc` makes a missing DXC fail the shader step.
    Both are on by default with `--compilers all`; `--require none` turns them off.
  - Every test runs under a 1 GB per-process commit cap (`test_memory_cap.py`, set as `CMAKE_TEST_LAUNCHER` on the Windows presets).
    A test that commits more fails and is named in a `memory cap` block.
  - Every step has a time limit (`STEP_TIMEOUT_SECONDS`); a step that runs over is killed with its process tree and fails.
  - A `tools` step runs the codeformat unit tests, `test_cli.py` and `style/test_golden.py`, and the unit tests of the VS Code extension in `CodeFormat/vscode` when Node and its installed packages are present (otherwise the reason is printed).
    Without MSVC to build codeformat its tests are skipped and named, and the other parts still run.
  - `--sanitizers` also runs `sanitize.py`.
- `test_memory_cap.py`: runs one command inside a Windows Job Object that caps its commit; `python -I tools/test_memory_cap.py --limit-mb 1024 -- <command>`.
- `sanitize.py` (`sanitize.bat`): builds the presets `msvc-asan`, `linux-clang-asan-ubsan` and `linux-clang-tsan` (flags in `cmake/Sanitizers.cmake`) and runs `ctest -L stress` and `ctest -L fuzz`.
  Tests are labelled with `engine_add_tests(... LABELS stress|fuzz)`.
  No test is excluded; until the fiber stack-switch annotations exist, a sanitizer build runs `SUSPEND_FIBER` waits as `HELP`.
  It is slow and not part of `--compilers all`.
- `window_watch.py`: read-only watcher that logs every window that becomes visible, with its process and command line.
  Windows of processes that descend from the watching process (and the WSLg bridge after a descendant `wsl.exe`) count as culprits; ancestors (the terminal, the desktop app) and unrelated processes never do.
  `--selftest` checks that on a synthetic process table.
  `python -I tools/window_watch.py -- <command>` watches while a command runs.
  It never sends input or touches a window.
- `wsl_crash_dumps.py`: what `check.py` uses to judge the dumps WSL writes to `%TEMP%/wsl-crashes` while a Linux test step or the sanitizer step runs.
  A new dump of a program under that step's build folder fails the step, is reported with program, signal and size, and is deleted; files from before the step and files of other programs are kept.
  `--selftest` checks that on synthetic files, without WSL (also a `lint` step of `check.py`).
- `toolchains.py`: finds the compilers and CMake presets that `check.py` uses.
  After each MSVC-family configure `check.py` compares `CMAKE_LINKER`, `CMAKE_AR` and the compiler in `CMakeCache.txt` with the Visual Studio pinned in `build/vs-install.txt`; a tool from another install deletes `build/<preset>` and configures once more (logged in the step output), and the summary note shows the MSVC version used.
  `python -I tools/toolchains.py selftest` checks that comparison on synthetic cache text (also a `tools` step of `check.py`).
- `deps.py`: manages the pinned third-party submodules listed in `deps.tsv`.
- `android.py`: builds, installs and runs the Android project.
- `compile_shaders.py`: compiles the HLSL shaders to DXIL and SPIR-V.
  DXC is found in one order by Python (`tool_common.find_vulkan_tool`) and C++ (`material::FindDxc`, `Source/Material/ShaderService.cpp`): an explicit path (`--dxc`, or the `ShaderService` description), the `PRISMLAB_DXC` environment variable (the only DXC variable), `$VULKAN_SDK/Bin`, then PATH; there is no built-in `C:/VulkanSDK` default.
  A missing DXC fails (exit 2) unless `--allow-missing` is given; the CMake build passes it unless `PRISMLAB_REQUIRE_DXC` is ON (`check.py --require dxc` sets it).
- `scene_screenshots.py`: runs the editor headless on every demo scene and checks the screenshots.
- `vsdev.cmd`: loads the Visual Studio build environment and runs the command given after it.
- `check_doc_links.py`: checks the learning guides in `docs/learn`: every link resolves, a link on a code name still finds the name at its line, every `// Guide:` comment in the code names an existing guide; `python -I tools/check_doc_links.py`.
- `symbolize_crash.py`: turns a crash report from `engine::platform` into function names.
  It applies to Linux, Android and HarmonyOS.
  It uses kept unstripped files matched by build id.
  `--selftest` checks the parser.
