# tools

Developer tools of the PrismLab repository.

## Programs

- `metagen`: code generator for reflection and tables ([README](metagen/README.md)).
- `codeformat`: C++ formatter and formatting server ([README](codeformat/README.md)).
- `vscode/prismlab-cpp`: VS Code extension with designated-initializer helpers and formatting ([README](vscode/prismlab-cpp/README.md)).
- `style`: the coding standard the formatter follows.

## Scripts

Run from the repository root, for example `python -I tools/check.py --compilers window`.

- `check.py`: configure, build, test, smoke run and manifest check per compiler, plus the format check; prints a matrix.
- `toolchains.py`: finds the compilers and CMake presets that `check.py` uses.
- `deps.py`: manages the pinned third-party submodules listed in `deps.tsv`.
- `android.py`: builds, installs and runs the Android project.
- `compile_shaders.py`: compiles the HLSL shaders to DXIL and SPIR-V.
- `scenes.py`: runs the editor headless on every demo scene and checks the screenshots.
- `vsdev.cmd`: loads the Visual Studio build environment for the current shell.
