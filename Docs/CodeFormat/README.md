# CodeFormat (shared formatter and VS Code extension)

This page is for anyone who wants to format C and C++ with PrismLab's formatter, in this repository or in another project.
It explains how to switch a project on, which settings exist and how to run the formatter from a script or CI.

The pipeline is:
clang-format first, then `codeformat` (`(` on its own line, trailing commas, optional layout passes).
Any project can opt in with one `.codeformat` file.
The formatter and the extension are tracked in PrismLab under `Tools/CodeFormat`.

Names:
the folder, repository, runner and docs are `CodeFormat`; the program `codeformat.exe`, the marker `.codeformat`, the extension `codeformat-cpp` and the `codeformat.*` settings stay lowercase.

Contents:

- [Enable it for a project](#enable-it-for-a-project)
- [What happens without the marker](#what-happens-without-the-marker)
- [Runner](#runner)
- [Tests](#tests)
- [Include order](#include-order)
- [Differences from the PrismLab setup](#differences-from-the-prismlab-setup)
- [Settings](#settings)
- [Layout of the folder](#layout-of-the-folder)

## Enable it for a project

1. Once per machine, from `Tools/CodeFormat`: run `CodeFormat.bat build`, then `CodeFormat.bat install`.
   The second command installs `vscode/dist/codeformat-cpp.vsix`; reload VS Code afterwards.
2. Make `codeformat.exe` findable.
   Put the `bin` folder of `Tools/CodeFormat` on `PATH`, or set `codeformat.codeformatPath` in the user settings to that `bin/codeformat.exe`.
3. For C++, select the extension as the formatter and turn on format on save: `"[cpp]": { "editor.defaultFormatter": "codeformat.codeformat-cpp", "editor.formatOnSave": true }`.
4. Per project, run `CodeFormat.bat init <project folder>`.
   It creates `.codeformat` (the marker and the rules) and a `.clang-format` if there is none; an existing file is kept.
   Edit both to taste and commit them.
5. Saving a C++ file under that folder now runs clang-format and then codeformat.

`.codeformat` is the file codeformat itself reads.
It is YAML with one key per rule (`ParenOwnLine`, `ExpandInitializer`, `MaxRounds`, ...); the keys and passes are in [Formatter.md](Formatter.md), and the older `passes = ...` form is still read.
One file therefore both switches the project on and holds the rules, so there is no second source of truth.
The nearest `.codeformat` above a file wins, so a subfolder can have its own.
Saving a `.codeformat` restarts the formatter process.

## What happens without the marker

A file with no `.codeformat` above it is left alone (no edits), unless `codeformat.formatOutsideProjects` is on.
Then it gets plain clang-format.

The designated-initializer completion, hints, sort and meta-tag helpers also run only for opted-in files.
A project that does not want the extension as its formatter keeps its own `editor.defaultFormatter`.
If the extension is the default formatter, setting `codeformat.format.enabled` to `false` removes it from the provider list.

## Runner

Run it from `Tools/CodeFormat` (from elsewhere, give the path to `CodeFormat.bat`).
`CodeFormat.bat` calls `CodeFormat.py`, which has five subcommands: `build`, `init`, `format`, `check` and `install`.

```powershell
.\CodeFormat.bat format src\a.cpp include\
.\CodeFormat.bat check src\
```

- `format` rewrites the files in place; a folder is searched for C and C++ files.
- `check` writes nothing, lists the files that would change and exits 1 if there are any, so CI can use it.
- Folders skip `.git`, `build`, `third_party`, `node_modules`, `out` and `dist`.
- Files without a `.codeformat` above them get plain clang-format, the same fallback as the extension.

## Tests

Steps and expected results for the extension: [MANUAL_TEST.md](MANUAL_TEST.md).

- The formatter golden tests and `test_cli.py` run offline.
  `Formatter/Tests/Proposed/.clang-format` makes the layout-pass test independent of PrismLab.
- The extension unit tests that need the program are skipped unless `CODEFORMAT_EXE` is set.
- `npm run test:host` starts a VS Code window, which takes the screen while it runs.

## Include order

clang-format's `IncludeBlocks: Regroup` and `IncludeCategories` keep six include groups ordered on save.
The snippet is `Templates/include-groups.clang-format.snippet`; it was tried on a shuffled sample.
It cannot change `<core/X.h>` into `"core/X.h"`.

So ordering needs no extra tool once the snippet is in `.clang-format`.
Convert the quote style once, separately.

## Differences from the PrismLab setup

- Opt-in marker and per-folder server; plain clang-format fallback only when `codeformat.formatOutsideProjects` is on (default off).
- The `.clang-format` template has `NamespaceIndentation: All` (PrismLab style); use `None` if your project does not indent namespaces.

## Settings

All settings are `codeformat.*`.
The parts, the path settings and the meta-tag settings are described in the [extension README](../../Tools/CodeFormat/vscode/README.md).

| Setting | Meaning |
|---|---|
| `parts.format`, `parts.initializers`, `parts.syntax`, `parts.lint` | Switch one part of the extension on or off (default on). |
| `formatOutsideProjects` | Plain clang-format for files without a `.codeformat` above them (default off). |
| `format.enabled` | Register the formatting provider; same switch as `parts.format`. |
| `clangFormatPath`, `codeformatPath`, `clangdPath`, `clangPath` | Executables to use (empty: search `PATH`). |
| `compileCommandsDir` | Folder with `compile_commands.json` or `compile_flags.txt`. |
| `completion.mode`, `inlayHints.enabled`, `sortDesignatedOnSave` | Designated-initializer helpers. |
| `hover.metaTags`, `meta.schemaHeader`, `meta.namespace` | Meta-tag helpers. |
| `syntax.layoutTokens` | Colours for own-line `(` and `<` layouts. |

Commands: `codeformat.formatDocument`, `codeformat.sortDesignatedInitializer` and `codeformat.toggleMetaTagsInHover`.
The old `prismlabCpp.*` command ids no longer exist.

## Layout of the folder

| Folder or file | What |
|---|---|
| `Formatter/` | The C++ formatter ([documentation](Formatter.md): passes, CLI, how to add a pass), CMake presets and golden tests. It builds against the header-only helpers of [`Tools/Common`](../../Tools/Common) (`FileIO.h`, `ParallelFor.h`, `CppScan.h`, `SIMDScan.h`, shared with metagen and prismlab_lint), added as `../../Common` unless a `tools_common` target exists. |
| `vscode/` | The extension `codeformat-cpp` (format provider, designated-initializer helpers, meta-tag colouring). |
| `Templates/` | `.codeformat` (the rules, YAML), `.clang-format` (PrismLab style), `include-groups.clang-format.snippet`. |
| `CodeFormat.py`, `CodeFormat.bat` | build / init / format / check / install. |
| [Docs/CodeFormat](.) | Formatter documentation and `MANUAL_TEST.md`. |
