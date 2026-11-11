# tools

Developer tools of the PrismLab repository.

## Programs

- `metagen`: code generator for reflection and tables ([README](metagen/README.md)).
- `codeformat`: C++ formatter and formatting server ([README](codeformat/README.md)).
- `vscode/prismlab-cpp`: VS Code extension with designated-initializer helpers and formatting ([README](vscode/prismlab-cpp/README.md)).
- `style`: the coding standard the formatter follows.

## Scripts

Run from the repository root, for example `python -I tools/check.py --compilers window`.

- `check.py`: configure, build, test, smoke run and manifest check per compiler, plus the format check.
  It prints a matrix of the results.
  - The format check builds `tools/codeformat` once, into `tools/codeformat/build/msvc`.
    `--clean-after` keeps that build.
    Files that differ are a WARN line.
    `--enforce-format` makes them fail the run.
  - Iterate with `python -I tools/check.py --fast` (one compiler, msvc on Windows, plus the format check), run `--compilers all` once before committing.
  - `--clean-after` deletes each preset's build folder once all its steps passed (for a nearly full disk).
  - A row `gltf_samples<TAB><Models folder of a glTF-Sample-Assets clone>` in the untracked `deps.local.tsv` makes the glTF sample-model test run.
    The note column says `gltf samples: exercised` or `not exercised`.
    CI and other machines have no such row.
  - Prints the seconds of every step.
  - `ctest` runs with `-j`.
    Tests that use a GPU device share the `gpu` resource lock, so they run one at a time.
  - Ends with a `windows` step that fails when a build or test child process opened a visible window.
    The checks are background-only.
    `--skip windows` turns the step off.
- `window_watch.py`: read-only watcher that logs every window that becomes visible, with its process and command line.
  `python -I tools/window_watch.py -- <command>` watches while a command runs.
  It never sends input or touches a window.
- `toolchains.py`: finds the compilers and CMake presets that `check.py` uses.
- `deps.py`: manages the pinned third-party submodules listed in `deps.tsv`.
- `android.py`: builds, installs and runs the Android project.
- `compile_shaders.py`: compiles the HLSL shaders to DXIL and SPIR-V.
- `scene_screenshots.py`: runs the editor headless on every demo scene and checks the screenshots.
- `vsdev.cmd`: loads the Visual Studio build environment for the current shell.
- `symbolize_crash.py`: turns a crash report from `engine::platform` into function names.
  It applies to Linux, Android and HarmonyOS.
  It uses kept unstripped files matched by build id.
  `--selftest` checks the parser.
