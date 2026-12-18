# CodeFormat (shared formatter and VS Code extension)

PrismLab's C and C++ formatter, project-agnostic and opt-in.
Pipeline: clang-format first, then `codeformat` (`(` on its own line, trailing commas, optional layout passes).
Ported from PrismLab's `Tools/codeformat` and `Tools/vscode/prismlab-cpp`.
The formatter and extension are tracked in PrismLab under `Tools/CodeFormat`.
Names: the folder, repository, runner and docs are `CodeFormat`; the program `codeformat.exe`, the marker `.codeformat`, the extension `codeformat-cpp` and the `codeformat.*` settings stay lowercase.

## Contents

- Layout
- Enable it for a project
- What happens without the marker
- Settings
- Runner
- Tests
- Include order
- Differences from PrismLab

## Layout

| Folder | What |
|---|---|
| `formatter/` | the C++ formatter (`README.md` there: passes, CLI, how to add a pass), CMake presets, golden tests; it builds against the header-only helpers of [`Tools/Common`](../../Tools/Common) (`FileIO.h`, `ParallelFor.h`, `CppScan.h`, `SIMDScan.h`, shared with metagen and prismlab_lint), added as `../../Common` unless a `tools_common` target exists |
| `vscode/` | the extension `codeformat-cpp` (format provider, designated-initializer helpers, meta-tag colouring) |
| `templates/` | `.codeformat` (the rules, YAML), `.clang-format` (PrismLab style), `include-groups.clang-format.snippet` |
| `CodeFormat.py`, `CodeFormat.bat` | build / init / format / check / install |
| `Docs/` | `MANUAL_TEST.md`, `Examples/` (before/after picture of the layout colours) |

## Enable it for a project

1. Once per machine: `CodeFormat.bat build`, then `CodeFormat.bat install` (installs `vscode/dist/codeformat-cpp.vsix`; reload VS Code).
2. Put the `bin` folder of this checkout on PATH (or set `codeformat.codeformatPath` in the user settings to the `bin/codeformat.exe` of this checkout), and for C++ set `"[cpp]": { "editor.defaultFormatter": "codeformat.codeformat-cpp", "editor.formatOnSave": true }`.
3. Per project: `CodeFormat.bat init <project folder>` creates `.codeformat` (the marker and the rules) and a `.clang-format` if there is none; edit both to taste and commit them.
4. Ctrl+S now runs clang-format then codeformat for files under that folder.

`.codeformat` is the file codeformat itself reads (YAML: one key per rule, `ParenOwnLine`, `ExpandInitializer`, `MaxRounds`, ...; the keys and passes are in `formatter/README.md`; the old `passes = ...` form still works for one release).
One file therefore both switches the project on and holds the rules (a separate `.codeformat.json` would be a second source of truth).
The nearest `.codeformat` above a file wins, so a subfolder can have its own; saving a `.codeformat` restarts the formatter process.

## What happens without the marker

A file with no `.codeformat` above it is left alone (no edits), unless `codeformat.formatOutsideProjects` is on: then it gets plain clang-format.
The designated-initializer completion, hints, sort and meta-tag helpers also run only for opted-in files.
Projects that do not want the extension as formatter keep their own `editor.defaultFormatter`.
Limit: if the extension is the default formatter, `codeformat.format.enabled` = false removes it from the provider list.

## Settings

New names `codeformat.*` (`clangFormatPath`, `codeformatPath`, `clangdPath`, `clangPath`, `compileCommandsDir`, `format.enabled`, `completion.mode`, `inlayHints.enabled`, `sortDesignatedOnSave`, `hover.metaTags`, `meta.schemaHeader`, `meta.namespace`).
The old `prismlabCpp.*` names are read as a fallback when the new one is not set (`vscode/Src/config.ts`).
Commands: `codeformat.formatDocument`, `codeformat.sortDesignatedInitializer`, `codeformat.toggleMetaTagsInHover` (old `prismlabCpp.*` command ids are gone).

## Runner

From the repository root (from elsewhere, give the path to `CodeFormat.bat`):

```powershell
.\CodeFormat.bat format src\a.cpp include\
.\CodeFormat.bat check src\
```

`check` exits 1 and names the files that would change (usable in CI); folders skip `.git`, `build`, `third_party`, `node_modules`.

## Tests

Steps and expected results: [Docs/MANUAL_TEST.md](MANUAL_TEST.md).
The formatter golden tests and `test_cli.py` run offline (`formatter/Tests/Proposed/.clang-format` makes the layout-pass test independent of PrismLab); the extension unit tests that need the program are skipped unless `CODEFORMAT_EXE` is set.
`npm run test:host` starts a VS Code window, which takes the screen while it runs.

## Include order

clang-format's `IncludeBlocks: Regroup` + `IncludeCategories` keeps six include groups ordered on save (`templates/include-groups.clang-format.snippet`, tried on a shuffled sample), but cannot change `<core/X.h>` into `"core/X.h"`.
So ordering needs no extra tool once the snippet is in `.clang-format`; convert the quote style once, separately.

## Differences from PrismLab

- Names: `prismlab-cpp` / `prismlabCpp` became `codeformat-cpp` / `codeformat`; publisher `codeformat`.
- Opt-in marker and per-folder server; plain clang-format fallback only when `codeformat.formatOutsideProjects` is on (default off).
- The PrismLab host suite runs as `npm run test:host:prismlab`, with `CODEFORMAT_HOST_REPO` naming the PrismLab checkout instead of `PRISMLAB_ROOT`.
- `.clang-format` template has `NamespaceIndentation: All` (PrismLab style); use `None` if your project does not indent namespaces.
