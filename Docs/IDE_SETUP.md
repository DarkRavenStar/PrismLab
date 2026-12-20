# Editor setup: VS Code and Zed

The repository carries ready-made project settings for two code editors, VS Code and Zed.
Open the folder and they already know how to build, run, test, format and debug PrismLab.
Nothing in them is specific to one machine: compilers, SDKs and Visual Studio are found by the Python tools at run time.

Contents: [what both editors share](#what-both-editors-share), [VS Code](#vs-code), [Zed](#zed), [Visual Studio](#visual-studio), [check your setup](#check-your-setup), [troubleshooting](#troubleshooting).

## What both editors share

- **Code intelligence: clangd.**
  Completion, hover, go to definition and diagnostics come from clangd, which reads `compile_commands.json` at the repository root through [`.clangd`](../.clangd).
  Run the task `prismlab: generate compile_commands.json` once after cloning (and after adding source files); it needs no build.
- **Build and run: the Python tools.**
  Every build task calls [`Tools/RunEditor.py`](../Tools/RunEditor.py) or [`Tools/Toolchains.py`](../Tools/Toolchains.py).
  On Windows they find Visual Studio with `vswhere` and load its environment for that one command, so you never need a Visual Studio developer prompt.
  The tasks run the same commands as [BUILDING.md](BUILDING.md); anything a task does, you can type in a terminal.
- **Formatting: clang-format, then codeformat.**
  The repository style is [`.clang-format`](../.clang-format) followed by [`.codeformat`](../.codeformat); [`Tools/Format.py`](../Tools/Format.py) runs both, the same way `Tools/Check.py` checks them.
  See [TOOLS.md](TOOLS.md) for the formatter itself.

## VS Code

### First open

1. Open the repository folder (*File > Open Folder*).
2. Install the recommended extensions.
   VS Code shows a prompt to install the list in [`.vscode/extensions.json`](../.vscode/extensions.json) the first time the folder opens; it never installs them by itself.
   If you dismissed the prompt, run the task `prismlab: install recommended extensions` (*Terminal > Run Task*), or open the Extensions view and search `@recommended`.
   - **clangd** (`llvm-vs-code-extensions.vscode-clangd`): completion, hover and diagnostics.
   - **C/C++** (`ms-vscode.cpptools`): the debuggers (`cppvsdbg` for Visual Studio builds, `cppdbg` with gdb for MinGW builds).
     Its own IntelliSense is turned off in [`.vscode/settings.json`](../.vscode/settings.json) so it does not fight clangd.
   - **CMake Tools** (`ms-vscode.cmake-tools`): the CMake presets in the status bar. Configure on open is off; the tasks configure when they need to.
   - **HLSL Tools** (`TimGJones.hlsltools`): highlighting and navigation in the `.hlsl` shaders.
3. Install the formatter extension.
   It is not on the Marketplace: it is built from [`Tools/CodeFormat/vscode`](../Tools/CodeFormat/vscode).
   Run the task `prismlab: build and install the formatter extension` (needs Node.js and npm).
   It runs `npm ci`, packages `dist/codeformat-cpp.vsix` and installs it with `code --install-extension`.
   Until it is installed, saving a C++ file does not format it; use the task `prismlab: format active file` instead.
4. Run the task `prismlab: generate compile_commands.json`.
   (The task `prismlab: ensure compile_commands.json` also writes it once when the folder opens and the file is missing.)

### Build, run and debug

- **F5** starts `msvc: editor (Debug)`: it builds the `msvc` preset through `Tools/RunEditor.py` and starts the editor in the Visual Studio debugger.
- The other launch configurations, in the *Run and Debug* list:
  - `msvc: editor (Release)`, `msvc: tests (cppvsdbg)`, `msvc: cli --version (cppvsdbg)`;
  - `clang-cl: editor (Debug)`;
  - `window: editor (gdb)`, `window: editor --smoke (gdb)`, `window: tests (gdb)` for the MinGW build (needs `gdb` on `PATH`, or `miDebuggerPath` in your user settings).
- **Ctrl+Shift+B** runs the default build task, `window: build` (MinGW-w64).
- The tasks, by group (*Terminal > Run Task*):
  - Setup: `prismlab: deps init`, `prismlab: toolchains`, `prismlab: generate compile_commands.json`, `prismlab: install recommended extensions`, `prismlab: build and install the formatter extension`.
  - Windows, Visual Studio: `msvc: configure`, `msvc: build`, `msvc: build (release)`, `msvc: test`, `msvc: test (release)`, `clang-cl: build`.
  - Windows, MinGW-w64: `window: configure`, `window: build`, `window: test`, `window: run editor`.
  - Checks: `prismlab: check (window)`, `prismlab: check (all compilers)`, `prismlab: lint`.
  - Formatting: `prismlab: format active file`, `prismlab: format all (check)`, `prismlab: format all`.
  - Android: `android: doctor`, `android: build (x86_64)`, `android: build (arm64-v8a)`, `android: run headless`, `android: render checks`, `android: show emulator`, `android: stop emulator`.

### The files

- [`.vscode/settings.json`](../.vscode/settings.json): clangd on, C/C++ IntelliSense off, the formatter, tabs, and the folders search and file watching skip.
- [`.vscode/tasks.json`](../.vscode/tasks.json): the tasks above.
- [`.vscode/launch.json`](../.vscode/launch.json): the debug configurations above.
- [`.vscode/extensions.json`](../.vscode/extensions.json): the recommended extensions.
- [`.vscode/c_cpp_properties.json`](../.vscode/c_cpp_properties.json): language standards for the C/C++ extension's navigation.

Put machine-specific values (a gdb path, a different clangd) in your user settings, not in these files.

## Zed

### First open

1. Open the repository folder. Zed reads [`.zed/settings.json`](../.zed/settings.json), [`.zed/tasks.json`](../.zed/tasks.json) and [`.zed/debug.json`](../.zed/debug.json).
2. C and C++ support, with clangd, is built into Zed.
   The settings ask Zed to install the `hlsl` extension (`auto_install_extensions`); if it does not appear, install **HLSL** from the extensions page (`zed: extensions`).
3. Run the task `prismlab: generate compile_commands.json` (`task: spawn`).

### Build, run and debug

- `task: spawn`, then `Run Editor`: builds the Release editor through `Tools/RunEditor.py --release --run` and starts it.
- The other tasks:
  - Setup: `prismlab: deps init`, `prismlab: toolchains`, `prismlab: generate compile_commands.json`.
  - Windows, Visual Studio: `prismlab: configure (msvc)`, `prismlab: build (msvc-release)`, `prismlab: run tests (msvc-release)`.
  - Windows, MinGW-w64: `window: configure`, `window: build`, `window: test`.
  - Checks: `prismlab: check (fast)`, `prismlab: check (all compilers)`, `prismlab: lint`.
  - Formatting: `prismlab: format current file`, `prismlab: format all (check)`.
  - Android: `android: doctor`, `android: build (arm64-v8a)`, `android: run headless`.
- Debugging (`debugger: start`): [`.zed/debug.json`](../.zed/debug.json) has `window: editor (gdb)` and `window: tests (gdb)`, which build the MinGW tree first and debug it with Zed's GDB adapter.
  Zed documents no adapter for the Visual Studio debugger, so debug `msvc` and `clang-cl` builds in VS Code or Visual Studio.

### Formatting in Zed

Saving a C++ file formats it with `Tools/bin/codeformat` in its stdin mode, which runs clang-format first and then codeformat, the pipeline of `Tools/Format.py`.
The program is built the first time you run `Tools/Format.py` or `Tools/Check.py`; until then Zed reports that it cannot start the formatter, and the task `prismlab: format current file` does the same job.
Run `prismlab: format all (check)` before you commit.

## Visual Studio

Visual Studio can open the folder as a CMake project (*File > Open > Folder*) and reads [`CMakePresets.json`](../CMakePresets.json).
The repository keeps no Visual Studio-specific settings, and that path is not checked here; VS Code and Zed are the supported editors.

## Check your setup

For each editor:

- [ ] Open the repository folder; clangd shows it indexing, with no "compile_commands.json not found".
- [ ] Open `Source/UI/Theme.cpp`: hover shows a type, go to definition on a `core::` name opens its header, a deliberate typo shows a diagnostic.
- [ ] Run configure, build, test, lint and the format check from the task list; each ends with exit code 0.
- [ ] Format the current file on a messy copy of a `.cpp` file: it changes the file; on a clean file it changes nothing.
- [ ] `.hlsl` files are highlighted.

## Troubleshooting

- **Every `#include` is an error in clangd:** `compile_commands.json` is missing or stale. Run `prismlab: generate compile_commands.json`.
- **Two sets of squiggles or two completion lists:** the C/C++ extension's IntelliSense is on. The workspace turns it off (`"C_Cpp.intelliSenseEngine": "disabled"`); check that your user settings do not turn it back on.
- **Saving does not format C++ in VS Code:** the formatter extension is not installed; run `prismlab: build and install the formatter extension`.
- **F5 or a build task fails before compiling:** run `python -IB Tools/Toolchains.py list` in a terminal to see which compilers were found, then see [TROUBLESHOOTING.md](TROUBLESHOOTING.md).
