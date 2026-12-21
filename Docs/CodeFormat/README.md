# CodeFormat (shared formatter and VS Code extension)

This page is for anyone who wants to format C and C++ with PrismLab's formatter, in this repository or in another project.
It explains how to switch a project on, which settings exist, how to run the formatter from a script or CI, and what each style option of this repository does.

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
- [Style options of this repository](#style-options-of-this-repository)
- [Layout of the folder](#layout-of-the-folder)

## Enable it for a project

1. Once per machine, from `Tools/CodeFormat`: run `CodeFormat.bat build`, then `CodeFormat.bat --install-extension`.
   The second command installs `vscode/dist/codeformat-cpp.vsix`; reload VS Code afterwards.
2. Make `codeformat.exe` findable.
   Put `Tools/bin` on `PATH`, or set `codeformat.codeformatPath` in the user settings to `Tools/bin/codeformat.exe`.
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
`CodeFormat.bat` calls `Tools/Format.py`, the shared formatter driver used by `Tools/Check.py`; the `build`, `init`, `format`, `check` and `install` subcommands remain available, alongside `--file`, `--staged`, `--all`, `--check` and `--install-extension`.

```powershell
.\CodeFormat.bat format src\a.cpp include\
.\CodeFormat.bat check src\
```

- `format` rewrites the files in place; a folder is searched for C and C++ files.
- `check` writes nothing, lists the files that would change and exits 1 if there are any, so CI can use it.
- Folders skip `.git`, `build`, `third_party`, `node_modules`, `out` and `dist`.
- Files without a `.codeformat` above them get plain clang-format, the same fallback as the extension.

## Tests

Steps and expected results for the extension: [the manual test](../MANUAL_TESTING.md#formatter-and-vs-code-extension).

- The formatter golden tests and `TestCLI.py` run offline.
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

## Style options of this repository

This part is for anyone who changes PrismLab's formatter configuration or wants to know what each option does.
Summary: the `.clang-format` and `.codeformat` at the repository root are the source of truth (one copy each); run order is `clang-format`, then `codeformat`.
The root `.clang-format` is the machine-readable half of the code style in [Docs/Style/README.md](../Style/README.md).
It targets clang-format 19.1.5.
`codeformat` (settings in `.codeformat`, a YAML file that reads like `.clang-format`) adds what clang-format cannot do.
Its keys are listed in the [formatter README](Formatter.md).
Run order: `clang-format`, then `codeformat`.
The older layout of the coding standard (namespace indentation, blank lines between definitions) is described under [the older layout](#the-older-layout-toolsstylestandard).
These two files, at the repository root, are the source of truth; edit them there.

### Root clang-format options

| Option | Effect |
|---|---|
| `UseTab: ForContinuationAndIndentation`, `IndentWidth: 4`, `TabWidth: 4` | tabs of width 4, a wrapped line continues one tab in |
| `LineEnding: LF`, `InsertNewlineAtEOF` | LF endings, final newline (`.gitattributes` and `.editorconfig` agree) |
| `BreakBeforeBraces: Custom` + `BraceWrapping` (incl. `AfterExternBlock`, `BeforeLambdaBody`), `InsertBraces: true` | Allman braces, always braces, `extern "C"` too |
| `IndentExternBlock: Indent`, `NamespaceIndentation: All`, `FixNamespaceComments: true` | contents of `extern "C"` and of namespaces are indented, the closing namespace comment is fixed |
| `AllowShortFunctionsOnASingleLine: Empty`, `SplitEmptyFunction/Record: false` | an empty body is `{}`, a non-empty body is never on one line |
| `AlignConsecutive*: None`, `AlignArrayOfStructures: None` | fields not column-aligned |
| `BreakConstructorInitializers: BeforeComma`, `PackConstructorInitializers: Never` | leading-comma initializers |
| `ColumnLimit: 128` | column limit |
| `QualifierAlignment: Custom`, `QualifierOrder` | `friend inline static constexpr const volatile restrict`, then the type: `static constexpr const T` |
| `AllowShortCaseLabelsOnASingleLine: true` | `case X: return y;` stays on one line |
| `PointerAlignment: Left`, `ReferenceAlignment: Pointer` | `T* p`, `T& r` |
| `AlignAfterOpenBracket: BlockIndent`, `BinPackArguments/Parameters: false`, `AllowAll*OnNextLine: false` | `name(` / one argument per line / `)`; codeformat pass `paren-own-line` can then put the `(` on its own line |
| `AlignOperands: DontAlign`, `BreakBeforeBinaryOperators: None` | a long chain ends each line with the operator and continues one tab in |
| `Cpp11BracedListStyle: false` | `{ 1, 2, 3 }` |
| `AllowShortEnumsOnASingleLine: false` | one enum value per line |
| `IncludeBlocks: Regroup`, `IncludeCategories`, `SortIncludes` | six include groups: own header, std, other `<>`, third party `""`, same folder `""`, project `""` (`Tools/IncludeOrder.py` does the angle-to-quote part) |
| `ReflowComments: false`, `AlignTrailingComments: Leave` | comments are never touched |
| `IndentCaseLabels: true`, `AccessModifierOffset: -4`, `BreakTemplateDeclarations: Yes`, `BreakAfterAttributes: Never`, `RequiresClausePosition: OwnLine`, `IndentRequiresClause: true` | layout details of the project style |

### What codeformat adds

clang-format cannot do these; codeformat does, as set in `.codeformat`.
Each key is explained in the [formatter documentation](Formatter.md).

| Key | Layout |
|---|---|
| `ParenOwnLine`, `ParenOwnLineMinArguments: 0` | `(` on its own line for a multi-line call, declaration or macro |
| `TrailingComma` | a comma after the last element of a multi-line braced list |
| `BraceOwnLine` | `{` of a multi-line initializer after `=` or `return` on its own line |
| `WrappedList` | a braced initializer list that spans several lines is laid out as `{` on its own line, one element per line with a trailing comma, and `}` on its own line |
| `ExpandInitializer` | a one-line designated initializer with three or more fields, a one-line list that holds a braced list and a 4 x 4 matrix are expanded |
| `RequiresBraceOwnLine` | the braces of a requires-expression on their own lines |
| `ConstructorEmptyBody` | an empty constructor body after two or more initializers is `{` / `}` on own lines; after one initializer ` {}` |
| `TemplateArgsOwnLine` | a wrapped template argument list is `name` / `<` / one argument per line / `>` |
| `KeepAuthorBreaks`, `OneOperandPerLine` | the line breaks the author chose in chains, ternaries, method chains, one-line lambdas and plain-value lists are kept (whole-file runs only) |
| `TokenPasteSpaces` | one space on each side of `##` |
| `TrailingCommentAbove` | a trailing comment that makes a line longer than 128 columns moves above its statement |
| `BlankLineGroups`, `BlankBetweenBlocks` | a blank line after a multi-line statement and after an `if` / `for` / `while` / `switch` / `try` block when another statement follows |
| `BlankAfterFileHeader` | a blank line between the header comment at the top of a header and `#pragma once` |
| `BlankBetweenMetaProperties` | a blank line between two `META_PROPERTY(...)` + member pairs |
| `BlankBetweenDeclarations` | a blank line between adjacent function declarations in a header |
| `BlankBeforeFinalReturn` | a blank line above the `return` that ends a block of two or more statements |
| `BlankBeforeBlocks` | a blank line above an `if` / `for` / `while` / `switch` / `try` / `do` that follows a statement in the same block |

### What nothing enforces

Neither tool enforces these (some are left to the author on purpose):

- member prefix, function naming, field order, file header (checked in review)
- `struct Tag {};` on one line (clang-format splits the brace)
- where a wrapped right-hand side starts (`AssignmentRhsOwnLine: false`)

### Test of the style files

```powershell
python -I Tools/Style/TestGolden.py            # formats Tools/Style/Examples/*.cpp, compares to Tools/Style/Expected/*.cpp, dry-run --Werror on Expected/
python -I Tools/Style/TestGolden.py --update   # regenerate Expected/ after a deliberate config change; review the diff
```

### The older layout: Tools/Style/Standard

Which formatter options produce the layout of the coding standard, and which layout needs `codeformat` because clang-format cannot do it.
The rules themselves are in [README.md](../Style/README.md).
[CodingStandard.h](../Style/CodingStandard.h) and [CodingStandard.cpp](../Style/CodingStandard.cpp) show the layout this configuration produces.
The folder `Tools/Style/Standard` holds the formatter configuration that produces it: [.clang-format](../../Tools/Style/Standard/.clang-format) and [.codeformat](../../Tools/Style/Standard/.codeformat).
The root [.clang-format](../../.clang-format) is the current layout; `Tools/Style/Standard` holds the older one, indented with spaces.
[CodingStandard.h](../Style/CodingStandard.h) and [CodingStandard.cpp](../Style/CodingStandard.cpp) are written in the older layout (four spaces, `clang-format off`), but the text of each rule states what the root files and the repository do.
The files there differ from the root ones in many options; some are listed below.

#### clang-format options that differ

| Option | Root file | `Tools/Style/Standard` | Effect |
|---|---|---|---|
| `BreakBeforeBinaryOperators` | `None` | `NonAssignment` | a long condition ends each line with `&&` or `\|\|` (root and the repository) or breaks before them (`Tools/Style/Standard`) |
| `UseTab` | `ForContinuationAndIndentation` | `Never` | tabs (root) or four spaces |
| `AllowShortFunctionsOnASingleLine`, `SplitEmptyFunction`, `SplitEmptyRecord` | `Empty`, `false`, `false` | `None`, `true`, `true` | an empty body shares its line as `{}` (root) or is split over two lines; a non-empty body is never on one line in either |
| `AllowShortCaseLabelsOnASingleLine` | `true` | `false` | `case X: return y;` stays on one line (root) or is split |
| `BreakStringLiterals` | `false` | `true` | the root file never splits or joins a string literal; the author splits a long one into adjacent literals |
| `SpacesBeforeTrailingComments` | `1` | `2` | one space before a trailing comment (root) or two |

The root configuration uses a 128-column limit; `Tools/Style/Standard` uses 120 columns.

Both files share these settings:

- enums never on one line (`AllowShortEnumsOnASingleLine: false`)
- case labels indented one level inside the `switch` (`IndentCaseLabels: true`)
- one blank line between definitions (`SeparateDefinitionBlocks: Always`)
- Allman braces
- `Cpp11BracedListStyle: false`
- leading-comma constructor initializers
- pointers aligned left
- designated-initializer blocks and matrix rows kept by their trailing commas

`FixNamespaceComments` is on in both files; `Tools/Style/Standard` writes `}  // namespace x` with two spaces before the comment, the root file with one (the spacing is `SpacesBeforeTrailingComments`).

#### Layout that needs codeformat

clang-format cannot produce these.
The [codeformat](Formatter.md) keys in [.codeformat](../../Tools/Style/Standard/.codeformat) switch on the passes that do.

| Key | Layout | What clang-format does instead |
|---|---|---|
| `ParenOwnLine: CallsAndDeclarations` | `(` on its own line for a multi-line call | puts `(` at the end of the name line |
| `TrailingComma: true` | a comma after the last element of a multi-line braced list | keeps an existing comma, never adds one |
| `BraceOwnLine: true` | `{` on its own line after `=` and after `return` when the list spans several lines; one-line lists stay | joins to `= {` and `return {` |
| `BlankBetweenBlocks: true` | one blank line after the closing `}` of an `if`/`for`/`while`/`switch`/`try` block when another statement follows in the same scope (not before `else`, `case`, a closing brace or a preprocessor line) | keeps whatever blank lines exist |
| `ExpandInitializer` (`MinFields: 3`, `MatrixSize: 4`) | a designated initializer with 3 or more fields, or a nested one, is always multi-line; an N x N list of plain values (`MatrixSize`) is written one row per line | keeps it on one line if it fits |

Golden tests: `layout_brace`, `layout_blank` and `layout_expand` in [Tools/CodeFormat/Formatter/Tests](../../Tools/CodeFormat/Formatter/Tests).
This configuration does not enable the `OneOperandPerLine` and `KeepAuthorBreaks` options.

#### Running the older layout

```powershell
clang-format -i --style=file:Tools/Style/Standard/.clang-format <file>
codeformat --config=Tools/Style/Standard/.codeformat -i <file>   # without --config: the .codeformat at or above each source file
```

`codeformat --clang-format` runs both in a loop until the text stops changing.

## Layout of the folder

| Folder or file | What |
|---|---|
| `Formatter/` | The C++ formatter ([documentation](Formatter.md): passes, CLI, how to add a pass), CMake presets and golden tests. It builds against the header-only helpers of [`Tools/Common`](../../Tools/Common) (`FileIO.h`, `ParallelFor.h`, `CppScan.h`, `SIMDScan.h`, shared with metagen and prismlab_lint), added as `../../Common` unless a `tools_common` target exists. |
| `vscode/` | The extension `codeformat-cpp` (format provider, designated-initializer helpers, meta-tag colouring). |
| `Templates/` | `.codeformat` (the rules, YAML), `.clang-format` (PrismLab style), `include-groups.clang-format.snippet`. |
| `../Format.py`, `CodeFormat.bat` | Shared build / init / format / check / install driver; `--selftest` checks tool results without starting tools. |
| [Docs/CodeFormat](.) | Formatter documentation. |
