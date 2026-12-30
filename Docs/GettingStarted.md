# Getting started

The editor archives for Windows and Linux hold the editor, the samples, the command line tool and the programs for developers.
The tools archives for Windows and Linux hold programs for developers; if you have one of those, only the last section applies to you.

## Build it yourself instead

This page is about the finished programs.
To build PrismLab from its source code, download or clone the repository and run [Setup.bat](../Setup.bat) on Windows or [./Setup.sh](../Setup.sh) on Ubuntu 24.04.
It shows what is missing, asks before it installs anything, then builds the editor and starts it.
[Docs/BUILDING.md](BUILDING.md) in the repository explains every step and every other way to build.

## Start

Unzip the editor archive and double-click `PrismLabEditor.exe`.
The editor needs nothing else installed; keep the DLLs next to the program.

On Ubuntu 24.04, unpack the archive and start the editor in a terminal:

```bash
tar -xzf PrismLabEditor-Linux-x64.tar.gz
cd PrismLabEditor-Linux-x64
./PrismLabEditor
```

It needs a graphics driver with Vulkan 1.3; `README.txt` in the archive names the package.

The programs are not signed, so Windows may show **Windows protected your PC** the first time.
Choose **More info**, then **Run anyway**.
Do this only for an archive from the [Releases page of PrismLab](https://github.com/DarkRavenStar/PrismLab/releases); `README.txt` in the archive shows how to compare its checksum.
If Smart App Control is on in Windows 11, it can block the program without offering that choice.

The first window opens a copper checker material as a node graph, with a live preview of it in the Viewport panel.
Click a node to see its inputs in the Inspector on the right.

Choose **Help > Tours** for lessons inside the editor, or watch [PrismLab in a minute and a half](https://www.youtube.com/watch?v=BqUfY28Vo1M).
[Docs/Videos.md](Videos.md) lists all the videos.

## Open a sample

Choose **File > Open document...** and select a `.prismdoc` file in the `Samples` folder beside the editor.
The file dialog may not start in that folder; browse to the folder you unzipped.
The samples are material graphs; change a value or a link and the preview follows.
To keep a change, use **File > Save document as...** and give the file a new name (**Save document** writes over the file you opened).

- `PbrMaterial.prismdoc`: the copper checker material that the editor starts with.
- `BrushedCopper.prismdoc`:
  a fine grey checker pattern mixed into a copper colour on a nearly fully metallic surface.
- `CarPaint.prismdoc`: a glossy, metallic blue car paint with low roughness.
- `EnergyCore.prismdoc`:
  a dark metal with a cyan glow brighter than the screen's white (its emission goes up to 6).
  The Viewport shows it as a flat cyan disc.
  To see exposure and bloom, open the **Model Viewer** panel, choose **Open material graph**, and use its **Exposure** slider and **Bloom** checkbox.
- `MatteCeramic.prismdoc`:
  a cream-coloured, non-metal surface with roughness 0.55 (the roughest of the six), so its highlight is soft.
- `AnodizedMetal.prismdoc`:
  a blue-grey, almost fully metallic surface (metalness 0.92) whose colour is mixed with a grey checker pattern; six nodes.

## Load your own model

The **Model Viewer** panel is a tab in the bottom row of the window, the row that starts with **Log**.
If the tab is hidden, use the arrows at the right end of the row.
Pick a model in its **Model** list (`.gltf` and `.glb` files) and a lighting image in its **Environment** list (`.hdr` and `.exr` files).
Type another folder into **Model folder** or **Environment folder** to list the files there; this also resets the picks to the built-in sphere and sky.
Both folders start in the `Assets` folder next to the editor (four models, two environments).
To start elsewhere, set `PRISMLAB_MODELS` and `PRISMLAB_ENVIRONMENTS` before the editor starts, for example in PowerShell from the editor folder: `$env:PRISMLAB_MODELS = '<your models folder>'; .\PrismLabEditor.exe`.
A variable set in a terminal reaches only programs started from that terminal.

## Export

Choose **File > Export MaterialX...** to write the open material graph as a `.mtlx` file.
The command line tool `PrismLabCLI.exe` (in the same folder as the editor) reads a MaterialX file and writes it again as MaterialX, or writes its shader as HLSL text; it cannot open `.prismdoc` files.
To run it, open File Explorer in the editor folder, right-click an empty area, choose **Open in Terminal**, and run `.\PrismLabCLI.exe --help` for its options.

## Where settings and autosaves go

The editor keeps its files in your per-user preferences folder; on Windows this is `%APPDATA%\PrismLab\PrismLab\`, on Linux `~/.local/share/PrismLab/PrismLab/`.
The folder holds `settings.json` (written when you close the editor), the autosaves (**File > Autosave**, every 2 minutes by default, only while there are unsaved changes), the window layout `imgui.ini`, crash reports (`PrismLabEditor-Crash-*.dmp`), the Outliner's `scene.json` and some caches.
The editor writes no log file: the Log panel shows the last 400 messages of the run, including the name of each autosave file.

## Report a fault

Give the version printed by `.\PrismLabCLI.exe --version` (run it in a terminal opened in the editor folder), a screenshot of the Log panel, and the steps that led to the problem.
If the editor crashed, add the newest `PrismLabEditor-Crash-*.dmp` file from the folder above.
Send it to the place you downloaded PrismLab from.

## Install the VS Code extension

This part is for developers who use VS Code; you do not need it to use the editor.
Both Windows archives hold a file named `PrismLab-CodeFormat-<version>.vsix`, and the release page lists it too; the version is in the file name.
From the folder that holds it run `code --install-extension PrismLab-CodeFormat-<version>.vsix` (with that file's real name), then reload VS Code.
The extension formats C++ code in projects that have a `.codeformat` file at their top.
It needs `CodeFormat.exe` and clang-format 19, which are in both Windows archives, each on `PATH`, or set `codeformat.codeformatPath` and `codeformat.clangFormatPath` in the VS Code settings to their full paths.
To format with it, set `"[cpp]": { "editor.defaultFormatter": "codeformat.codeformat-cpp" }` in the VS Code settings.
