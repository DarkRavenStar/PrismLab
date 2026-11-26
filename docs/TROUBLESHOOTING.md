# Troubleshooting

Problems people hit when building, running and testing PrismLab, with the cause and the fix.
First, two commands that answer most questions:

```powershell
python -I tools/toolchains.py list     # every preset: found, or why not
python -I tools/deps.py status         # every submodule: present, at its pin, clean
```

The log of every step of a check run is in `build/check-logs/<preset>-<step>.log`.

## Getting the source

| Symptom | Cause | Fix |
|---|---|---|
| CMake cannot find `thirdparty/sdl/CMakeLists.txt` (or imgui, doctest, mimalloc) | the clone was made without `--recursive` | `git submodule update --init`, or `python -I tools/deps.py init` |
| `deps.py status` reports a dependency off its pin or dirty | a submodule was moved or edited | `git submodule update` to return to the pin |

## Configure and build

| Symptom | Cause | Fix |
|---|---|---|
| `cl` or `clang-cl` not found, or the MSVC standard headers are missing | the shell has no Visual Studio environment | use a Visual Studio developer prompt, put `tools\vsdev.cmd` before the command (`tools\vsdev.cmd cmake --preset msvc`), or `python -I tools/toolchains.py run msvc -- <command>` |
| `ninja not found` from `toolchains.py` | Ninja is not on `PATH` | install Ninja and put it on `PATH` (the Visual Studio prompt's copy is not seen by the scripts before they load that prompt) |
| a check cell reads `MISSING` | that preset's toolchain is not installed or not found | install it, or set its variable (`MINGW_ROOT`, `LLVM_ROOT`, `ZIG_ROOT`, `ANDROID_NDK_HOME`, `OHOS_SDK_NATIVE`, see [BUILDING.md](BUILDING.md#environment-variables)); or `--allow-missing <preset>` |
| `LNK1236` "corrupt or invalid COFF sections", or other odd link errors after a Visual Studio update | one build folder holds objects of two MSVC versions | delete `build/msvc` (and `build/vs-install.txt` to let the scripts pick the Visual Studio again), then build again |
| `msvc` fails to link `prismlab_render_material_gpu_tests.exe` or another test | an earlier run of that program is still alive and holds the file | end that process (`tasklist` shows it), then build again |
| an Android or OpenHarmony configure stops asking for `METAGEN_EXECUTABLE` | a cross build needs a `metagen` built for this machine | build through `python -I tools/toolchains.py run <preset> -- ...` or `check.py`, which set `PRISMLAB_HOST_METAGEN` |
| `linux-gcc` or `linux-clang` is `MISSING` on Windows | no WSL distribution has the compiler, `cmake` and `ninja` | install them in a distribution; `PRISMLAB_WSL_DISTRO` picks one |
| warnings stop the build | every preset builds with warnings as errors | fix the warning; for a local experiment only, configure with `-DENGINE_WARNINGS_AS_ERRORS=OFF` |
| the disk fills up | each preset's build folder takes several gigabytes | `check.py --clean-after` deletes each preset's folder once it passed; delete `build/<preset>` folders you no longer need |
| the smoke step says `prismlab_editor` was not built | a stale build folder configured with the apps off | delete that `build/<preset>` folder and run again |

## Shaders and the GPU

| Symptom | Cause | Fix |
|---|---|---|
| the build prints that DXC was not found and shaders were skipped; GPU tests SKIP | no DXC | install the Vulkan SDK (sets `VULKAN_SDK`), or set `PRISMLAB_DXC` to `dxc` |
| `test` reads `PASS+<n>SKIP` | GPU tests could not run: no suitable adapter or no compiled shaders | install DXC; run on a machine with a Vulkan 1.3 or Direct3D 12 GPU; the skipped names are listed above the table |
| `--compilers all` fails on skipped GPU tests | `--require gpu,dxc` is on by default with `all`, so a skip on Windows is a failure | fix the GPU or DXC, or pass `--require none` to accept skips |
| the `spirv` step is `SKIP` | `spirv-val` not found | install the Vulkan SDK |
| a golden-image test fails | the picture differs beyond the tolerance | open the rendered image saved next to the golden and compare; update the golden only after looking ([TESTING.md](TESTING.md#golden-images)) |
| a native Vulkan test fails but its SDL GPU twin passes | a backend or feature-tier problem | run it alone with `PRISMLAB_VULKAN_VALIDATION=1`; try `--disable-tier <tier>` to find the tier |

## Tests

| Symptom | Cause | Fix |
|---|---|---|
| a test fails and is named in a `memory cap` block | it committed more than the 1 GB per-process cap | find the allocation that grew; the cap protects the machine during parallel test runs |
| a step fails after a long silence | it ran past its time limit and was ended | the log shows where it stopped; a test stuck on a dialog or a deadlock is the usual cause |
| the `windows` step fails | a build or test process opened a visible window | the step lists the process and its command line; tests must render offscreen (`--screenshot`, `--smoke`, dummy video driver) |
| the `format` step is `WARN` | files differ from the formatter's output | `codeformat -i --clang-format <file>` ([TOOLS.md](TOOLS.md#codeformat-the-formatter)); it fails only with `--enforce-format` |
| the `lint` step fails | a link to a higher layer, a bypassed shared system, a stale member name in a comment, or an unreflected `*Settings` struct | the last lines of the step name the file and rule |
| `material` golden tests refuse `MATERIAL_UPDATE_GOLDEN=1` | updates are refused under CTest on purpose | run `prismlab_material_tests` by hand with the variable set, then review the diff |

## Running

| Symptom | Cause | Fix |
|---|---|---|
| the editor opens with a broken or squashed panel layout | an old `imgui.ini` | `--reset-layout`, or View > Reset panel layout |
| `--profile` prints that the build has no Tracy | the build was configured with `ENGINE_PROFILER=native` or `off` | reconfigure with `-DENGINE_PROFILER=tracy` |
| a headless run needs a display | `--renderer` was given, which needs a real window | leave `--renderer` out for headless runs |
| the Inspector says reflection is not built in | the Android build, where `metagen` cannot run on the target | expected: the hand-written inspector is used there |

## IntelliSense and editors

| Symptom | Cause | Fix |
|---|---|---|
| clangd shows "Unknown type name 'u8'" or "undeclared identifier 'core'" in every header | clangd found no compile database: `.clangd` points at `build/window`, or clangd started before the database existed | configure `window` (or point `CompilationDatabase` in `.clangd` at your preset's folder), then run **clangd: Restart language server**; reopening files does not help |
| Format Document undoes the open-parenthesis-on-its-own-line layout | `clang-format` ran alone | use the Code Formatter extension, which runs `clang-format` then `codeformat` ([TOOLS.md](TOOLS.md#the-vs-code-extension)) |
