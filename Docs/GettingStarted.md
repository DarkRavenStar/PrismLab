# Getting started

This page comes in both downloads.
The editor archive holds the editor, the samples and the command line tool; the tools archive holds the programs for developers, so only the last section applies to it.

## Start

Unzip the editor archive and double-click `prismlab_editor.exe`.
If Windows reports a missing `VCRUNTIME140.dll` or `MSVCP140.dll`, install the Microsoft Visual C++ Redistributable 2015-2022 (x64) from https://aka.ms/vs/17/release/vc_redist.x64.exe.
The first window opens a copper checker material as a node graph, with a live preview of it in the Viewport panel.
Click a node to see its inputs in the Inspector on the right.

## Open a sample

Choose **File > Open document...** and select a `.prismdoc` file in the `Samples` folder beside the editor.
The samples are material graphs; change a value or a link and the preview follows:

- `PbrMaterial.prismdoc`: the copper checker material that the editor starts with.
- `BrushedCopper.prismdoc`:
  a procedural checkerboard blended with a metallic copper colour.
- `CarPaint.prismdoc`: a glossy, metallic blue car paint with low roughness.
- `EnergyCore.prismdoc`:
  a very bright emissive surface, for trying out tone mapping and bloom.
- `MatteCeramic.prismdoc`: a ceramic with a soft, matte shine.
- `AnodizedMetal.prismdoc`:
  a graph of several nodes that blend a scaled pattern into the contrast of an anodized metal.

## Load your own model

The **Model Viewer** panel is a tab at the bottom of the window, beside Log.
Pick a model in its **Model** list; it lists `.gltf` and `.glb` files.
Type another folder into **Model folder** to list the files there; **Environment folder** does the same for `.hdr` and `.exr` environment files.
To start in other folders, set `PRISMLAB_MODELS` (models) and `PRISMLAB_ENVIRONMENTS` (environments) before you start the editor.
If a variable is not set, the list starts in the `Assets` folder next to the editor, which holds a few models and environments.

## Export

Choose **File > Export MaterialX...** to write the open material graph as a `.mtlx` file.
The command line tool `prismlab_cli.exe` (in the same folder as the editor) converts a MaterialX file to MaterialX or writes its shader as HLSL text; it cannot open `.prismdoc` files.
Run `prismlab_cli.exe --help` in a terminal for its options.

## Where settings and autosaves go

The editor keeps its files in your per-user preferences folder; on Windows this is `%APPDATA%\PrismLab\PrismLab\`.
The folder holds `settings.json`, the autosaves (**File > Autosave**, every 2 minutes by default), the window layout `imgui.ini` and crash reports (`prismlab-editor-crash-*.dmp`).
The editor writes no log file: the Log panel shows the last 400 messages of the run, including the name of each autosave file.

## Report a fault

Give the version printed by `prismlab_cli.exe --version` (run it in a terminal opened in the editor folder), a screenshot of the Log panel, and the steps that led to the problem.
If the editor crashed, add the newest `prismlab-editor-crash-*.dmp` file from the folder above.
Send it to the place you downloaded PrismLab from.

## Install the VS Code extension

This part is for developers who use VS Code; you do not need it to use the editor.
The release page lists a file named `PrismLab-CodeFormat-<version>.vsix` beside the zip archives; the version is in the file name.
Download it, and from the folder that holds it run `code --install-extension PrismLab-CodeFormat-<version>.vsix` (with that file's real name), then reload VS Code.
The extension formats C++ code in projects that have a `.codeformat` file.
It needs `codeformat.exe` (in `prismlab-tools-win-x64.zip`) and clang-format 19 on `PATH`, or set `codeformat.codeformatPath` and `codeformat.clangFormatPath` in the VS Code settings to their full paths.
