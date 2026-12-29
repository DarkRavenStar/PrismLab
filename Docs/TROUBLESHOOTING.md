# Troubleshooting

Find your message or symptom below; each entry gives the cause and the fix.
Sections: [getting the source](#getting-the-source), [configure and build](#configure-and-build), [shaders and the GPU](#shaders-and-the-gpu), [tests](#tests), [running](#running), [IntelliSense and editors](#intellisense-and-editors).

Start with these two commands:

```powershell
python -I Tools/Toolchains.py list     # every preset: found, or why not
python -I Tools/Deps.py status         # every dependency in Deps.tsv: present, at its pin, clean
```

The log of every step of a check run is in `Build/CheckLogs/<preset>-<step>.log`.

## Getting the source

**CMake cannot find `ThirdParty/sdl/CMakeLists.txt` (or imgui, doctest, mimalloc, glslang).**

- Cause: the clone was made without `--recursive`, or the sources are a ZIP download.
- Fix: `python -I Tools/Deps.py init` (in a clone, `git submodule update --init` does the same).

**`Deps.py status` reports a dependency off its pin or dirty.**

- Cause: a submodule was moved or edited.
- Fix: `git submodule update` returns a moved submodule to the pin.
  For a dirty one, look at `git -C <submodule path> status` and keep or discard your edits first.

## Configure and build

**`cl` or `clang-cl` is not found, or the MSVC standard headers are missing.**

- Cause: the shell has no Visual Studio environment.
- Fix:
  use a Visual Studio developer prompt, or put [`Tools\VSDev.cmd`](../Tools/VSDev.cmd) before the command (`Tools\VSDev.cmd cmake --preset msvc`), or run `python -I Tools/Toolchains.py run msvc -- <command>`.

**`ninja not found` from `Toolchains.py`.**

- Cause: Ninja is not on `PATH`.
- Fix: install Ninja and put it on `PATH`.
  The Visual Studio prompt's copy is not seen by the scripts before they load that prompt.

**A check cell reads `MISSING`.**

- Cause: that preset's toolchain is not installed or not found.
- Fix: install it, or set its variable (`MINGW_ROOT`, `LLVM_ROOT`, `ZIG_ROOT`, `ANDROID_NDK_HOME`, `OHOS_SDK_NATIVE`; [BUILDING.md](BUILDING.md) lists them).
  Or skip the preset with `--allow-missing <preset>`.

**`LNK1236` "corrupt or invalid COFF sections", or other odd link errors after a Visual Studio update.**

- Cause: one build folder holds objects of two MSVC versions.
- Fix:
  delete `Build/MSVC`, and `Build/VSInstall.txt` to let the scripts pick the Visual Studio again, then build again.

**`msvc` fails to link `PrismLabRenderMaterialGPUTests.exe` or another test.**

- Cause:
  an earlier run of that program is still alive and holds the file.
- Fix: end that process (`tasklist` shows it), then build again.

**An Android or OpenHarmony/HarmonyOS configure stops and asks for `METAGEN_EXECUTABLE`.**

- Cause: a cross build needs a `Metagen` built for this machine.
- Fix: build through `python -I Tools/Toolchains.py run <preset> -- ...` or through `Check.py`, which set `PRISMLAB_HOST_METAGEN`.

**`linux-gcc` or `linux-clang` is `MISSING` on Windows.**

- Cause: no WSL distribution has the compiler, `cmake` and `ninja`.
- Fix:
  install them in a distribution; `PRISMLAB_WSL_DISTRO` names the one to try first; another distribution is used if it lacks the tools.

**Warnings stop the build.**

- Cause: every preset builds with warnings as errors.
- Fix: fix the warning.
  For a local experiment only, configure with `-DENGINE_WARNINGS_AS_ERRORS=OFF`.

**The disk fills up.**

- Cause: each preset has its own build folder, and they are large.
- Fix:
  `Check.py --clean-after` deletes each preset's folder once it passed; delete the `Build/<PresetFolder>` folders you no longer need.

**The smoke step says `PrismLabEditor` was not built.**

- Cause: a stale build folder configured with the apps off.
- Fix: delete that `Build/<PresetFolder>` folder and run again.

## Shaders and the GPU

**The build prints that DXC was not found and shaders were skipped, and GPU tests SKIP.**

- Cause: there is no DXC.
- Fix: install the Vulkan SDK (it sets `VULKAN_SDK`), or set `PRISMLAB_DXC` to the path of `dxc`.

**`test` reads `PASS+<n>SKIP`.**

- Cause:
  some tests skipped; GPU tests skip when there is no suitable adapter or no compiled shaders, and a few other tests have their own reasons.
- Fix:
  install DXC, and run on a machine with a Vulkan 1.3 or Direct3D 12 GPU.
  Up to 12 skipped names are listed above the result table; the test log has all of them.

**`--compilers all` fails on skipped GPU tests.**

- Cause:
  `--require gpu,dxc,extension` is on by default with `all`, so a skipped GPU test on Windows is a failure.
- Fix: fix the GPU or DXC, or pass `--require none` to accept skips.

**The `spirv` step is `SKIP`.**

- Cause: `spirv-val` was not found.
- Fix: install the Vulkan SDK.

**A golden-image test fails.**

- Cause: the picture differs beyond the tolerance.
- Fix:
  open the rendered image saved next to the golden and compare.
  Update the golden only after looking; [TESTING.md](TESTING.md) explains how.

**A native Vulkan test fails but its SDL GPU twin passes.**

- Cause: a backend or feature-tier problem.
- Fix: run the test alone with `PRISMLAB_VULKAN_VALIDATION=1`, and try `--disable-tier <tier>` to find the tier.

## Tests

The step names below (`windows`, `format`, `lint`, `spirv`) are steps of [`Tools/Check.py`](../Tools/Check.py) ([TESTING.md](TESTING.md)).

**A test fails and is named in a `memory cap` block.**

- Cause:
  it reached the 1 GB per-process commit cap, or the cap could not be applied and the test was not run; the message says which.
- Fix: find the allocation that grew.
  The cap protects the machine during parallel test runs.

**A step fails after a long silence.**

- Cause: it ran past its time limit and was ended.
- Fix: the log shows where it stopped.
  A test stuck on a dialog, or a deadlock, is the usual cause.

**The `windows` step fails.**

- Cause: a build or test process opened a visible window.
- Fix: the step lists the process and its command line.
  Tests must render offscreen (`--screenshot`, `--smoke`, the dummy video driver).

**The `format` step is `FAIL` or `WARN`.**

- Cause: files differ from the formatter's output.
- Fix: run `python -IB Tools/Format.py --file <file>`; [TOOLS.md](TOOLS.md) describes the formatter.
  The step fails the run by default; `--no-enforce-format` reports it as a warning.

**The `lint` step fails.**

- Cause:
  a broken rule, for example a link to a higher layer, a bypassed shared system, a stale member name in a comment or an unreflected `*Settings` struct.
- Fix: the last lines of the step name the file and the rule.

**`material` golden tests refuse `MATERIAL_UPDATE_GOLDEN=1`.**

- Cause: updates are refused under CTest.
- Fix: run `PrismLabMaterialTests` by hand with the variable set, then review the diff.

## Running

**The editor opens with a broken or squashed panel layout.**

- Cause: an old `imgui.ini`.
- Fix: start with `--reset-layout`, or use View > Reset panel layout.

**`--profile` prints that the build has no Tracy.**

- Cause: the build was configured with `ENGINE_PROFILER=native` or `off`.
- Fix: reconfigure with `-DENGINE_PROFILER=tracy`.

## IntelliSense and editors

**clangd shows "Unknown type name 'u8'" or "undeclared identifier 'core'" in every header.**

- Cause:
  clangd found no `compile_commands.json` in the repository root ([`.clangd`](../.clangd) reads it from there), or it started before the file existed.
- Fix:
  run `python -IB Tools/GenCompileCommands.py` (the task *prismlab: generate compile_commands.json*), then run **clangd: Restart language server**.
  Reopening files does not help.

**Format Document undoes the open-parenthesis-on-its-own-line layout.**

- Cause: `clang-format` ran alone.
- Fix:
  use the Code Formatter extension, which runs `clang-format` and then `CodeFormat`; [TOOLS.md](TOOLS.md) describes it.
