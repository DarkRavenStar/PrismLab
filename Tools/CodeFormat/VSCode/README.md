# PrismLab Code Formatter (VS Code extension)

This page is for anyone who uses or changes the VS Code extension of the shared C++ style.
It covers what the extension does, what it needs, how to install it and how to build and test it.
The project side (switching a project on with `.codeformat`) is in [Docs/CodeFormat/README.md](../../../Docs/CodeFormat/README.md).

It is one global extension for the shared C++ style (PrismLab and any other project with a `.codeformat` file).
It sits beside clangd; clangd stays the IntelliSense engine.
The program is `CodeFormat.exe`; the other inner names are lowercase: extension id `codeformat.codeformat-cpp`, `.codeformat`, settings `codeformat.*`.
Style rules: the coding standard, in [Docs/Style](../../../Docs/Style/README.md).

Contents: [install](#install), [requirements](#requirements), [parts](#parts), [features](#features), [reorder-initializers](#command-line-reorder-initializers), [excluded folders](#excluded-folders-exclude), [build, test, package](#build-test-package), [source layout](#source-layout), [limits](#limits).

## Install

1. Build the package (see [Build, test, package](#build-test-package)); it is written to `Tools\CodeFormat\VSCode\Dist\codeformat-cpp.vsix`.
2. Run `code --install-extension Dist\codeformat-cpp.vsix` from this folder.
3. Reload VS Code.
4. To use it for formatting, select it as the default formatter for C++: `"[cpp]": { "editor.defaultFormatter": "codeformat.codeformat-cpp" }`.

To remove it: `code --uninstall-extension codeformat.codeformat-cpp`.

## Requirements

- clangd and clang: the setting (`codeformat.clangdPath` / `clangPath`) if set, else `PATH`.
  If neither finds it you get an error message that names the setting.
  Nothing else is searched.
- clang-format 19 (same order; `codeformat.clangFormatPath`).
- `CodeFormat` built from `Tools/CodeFormat/Formatter`, on `PATH` or set in `codeformat.codeformatPath`.
  The four path settings are global and can be overridden per workspace or folder (scope machine-overridable).
- Compile flags: `compile_commands.json` or `compile_flags.txt` in a parent folder of the file (or `codeformat.compileCommandsDir`); default `-std=c++20`.

The extension starts its own clangd for AST queries (indexing off, one process per window), so it works without the clangd extension; it does not replace it.

With the clangd extension active, clangd also offers its own designator entry per field (ranked by fuzzy score).
The extension uses clangd's public API (`getApi(1).languageClient`) and wraps its completion middleware.
Inside a designated initializer it resolved, clangd's entries that name one of the struct's fields are dropped, so each field appears once, in declaration order, out-of-order ones dimmed.
Everywhere else clangd's answer is untouched.

- `codeformat.completion.mode`: `on` (default) or `off` (then clangd's entries stay).
- If a clangd extension update changes the middleware shape, the hook does nothing and the duplicates return; the host test would fail.

## Parts

Each part has a switch (default `true`).
A change takes effect after **Developer: Reload Window**.

- **Format** (`codeformat.parts.format`; the older `codeformat.format.enabled` = `false` also turns it off):
  feature (d), Format Document and Format Selection.
  Format on save is VS Code's own `editor.formatOnSave` with this extension as the C++ formatter.
- **Initializers** (`codeformat.parts.initializers`):
  features (a) completion, (b) inlay hint, (c) sort command and sort on save, and (e) meta-tag completion and hover.
- **Syntax** (`codeformat.parts.syntax`):
  features (f) own-line layout colours (also `codeformat.syntax.layoutTokens`) and (g) guide links.
  The TextMate grammar colours (meta tags, own-line `<`) are static and stay on.
- **Lint** (`codeformat.parts.lint`):
  feature (h), an information mark (source `codeformat`) on each range that Format Document would change, on open, on save and shortly after an edit.
- **Project lint** (`codeformat.lint.executable`, off while empty):
  after every save the extension runs `<program> --file <saved file>` from the workspace folder and shows each `path:line: message` it prints as a warning (source `PrismLabLint`); PrismLab sets it to `Tools/Bin/PrismLabLint.exe` in `.vscode/settings.json`.

## Features

### (a) Designated-initializer completion

Type `.` inside `{ ... }` and you get the fields of the struct in declaration order.
Only fields after the last one already used are normal; earlier or already-set fields are dimmed (strikethrough) and sort last.
How it works: the type of the `{` comes from clangd (`textDocument/ast`), the fields from `clang -Xclang -ast-dump=json`.

### (b) Type inlay hint

The struct type is shown before an anonymous `{` call argument, for example `f(0, ` **Texture** `{ ... })`.
How it works: clangd `textDocument/ast` per `{` argument.

### (c) Sort

- The command **PrismLab Code Formatter:
  Sort Designated Initializer** sorts the list under the cursor into declaration order, keeping comments with their elements.
- The setting `codeformat.sortDesignatedOnSave` does it for the whole file on save.
- It uses the same field order.
  It refuses on positional elements, unknown or repeated fields, comments between value and comma, and when the order of two elements with side effects (calls, assignment, `++`) would change.

### (d) Formatting

Format Document and Format Selection run **clang-format, then codeformat** (`(` on its own line, trailing commas).
How it works: `clang-format --assume-filename` per request, and one persistent `CodeFormat --server` process.

### (e) Meta tags

For `//[[meta::property[.EditorOnly = true, .Slider(0.0f, 1.0f, 0.1f)]]]` lines:

- The text inside `[[ ]]` gets C++ colouring (a TextMate injection).
- Typing `.` completes the unused fields of the real meta struct in declaration order.
- Hovering a field shows its type.

How it works: the tag `meta::property` is the struct `<codeformat.meta.namespace>::Property`.
Its fields come from clang's AST dump (`codeformat.meta.schemaHeader` is passed as `-include` when the file does not include it).

Details:

- Colouring:
  `Syntaxes/MetaTag.injection.json` injects the C++ grammar between `[[meta::name` and `]]` inside a `//` comment; other comments are untouched.
  It is tested by tokenizing with the installed VS Code's own `vscode-textmate` (`Tests/Unit/MetaTag.test.ts`, skipped without VS Code).
- Completion and hover:
  fields come from the real struct, so they can never drift from the code.
  Completion lists only fields not yet written in the tag, in declaration order; hover shows `type name`.
  Tag names (`meta::` completion) and argument checking are not built: they need the tag list from metagen.
- clangd and the tag lines:
  clangd attaches the comment lines above a declaration to its hover documentation, so each `//[[meta::...]]` line appears there (verified against clangd: the tags are joined with the ordinary comment text in one paragraph).
  `codeformat.hover.metaTags` = `hide` removes them from clangd's hover text (through the clangd extension's hover middleware); the default is `show`.
  The command **PrismLab Code Formatter: Show or Hide //[[meta::...]] Tags in Hover** flips it.
  The strip function is unit-tested; the live middleware path is not covered by a host test yet.

### (f) Own-line layouts

The C++ style puts `(` on its own line for wrapped calls and for declarations whose parameter spans lines, and `<` on its own line for wrapped template arguments.
A TextMate grammar reads one line at a time, so with better-cpp-syntax (and the built-in grammar) the name before such a line is coloured as a variable, and the types inside the template arguments as variables too.
Two parts fix it:

- `Syntaxes/Layout.injection.json`:
  a `<` alone on its line opens a template-argument range that reuses better-cpp-syntax's own `template_call_context`, so `std::array<int, 4>` and the rest inside get their one-line colours.
- `Source/LayoutTokens.ts`: a semantic-token provider that looks at the next code line.
  A name before a `(` line is a `function` (with `declaration` and parameter/type tokens for the parameters of a declaration), and a name before a `<` line is a `type`.

Setting `codeformat.syntax.layoutTokens` has three values.
`auto` (default) provides them only when clangd and the C/C++ extension's IntelliSense are both off, because VS Code uses the first provider that answers and theirs are richer.
The others are `on` and `off`.

Tests:

- Unit test: `Tests/Unit/LayoutTokens.test.ts`.
- Manual check:
  open `Tests/Fixtures/LayoutColours.cpp`; each own-line block must look like the one-line lines 8 and 9.
  The picture `Docs/CodeFormat/Examples/LayoutColoursBeforeAfter.png` shows before and after.
  Measured: `CallDefaultLambdaB` #9CDCFE before, #DCDCAA after; `function`, `tuple`, `array` #9CDCFE or white before, #4EC9B0 after.

### (g) Guide links

A path in a C or C++ comment (`// Guide: Docs/Learn/01-DODTablesAndHandles.md`) and a Markdown link whose relative target ends in a line fragment such as `#L40` become clickable when the file exists, relative to the file's folder or the workspace folder.
Source `Source/DocLinks.ts`, unit test `Tests/Unit/DocLinks.test.ts`, fixtures `Tests/Fixtures/GuideLinks.*`.

### (h) Lint

Lint runs the Format Document pipeline in the background (nothing is written) and marks what it would change, so a file that is not in the style shows in the Problems panel.
It works only in projects with a `.codeformat` file.
Intent patterns (author line breaks that carry meaning) are left alone by the formatter, so they are never marked.

### Failing closed

Everything fails closed:
if the type or the fields cannot be determined (no clangd, no clang, a macro that hides the braces, a template not instantiated), nothing is offered and nothing is changed.
Braced lists written inside a macro argument list (`MAKE(.a = 1)`) are not lists to the scanner and are left alone.

## Command line: reorder-initializers

```powershell
node Out\Source\CLI.js reorder-initializers [--struct gfx::Texture [--fields a,b,c]] [--check | --dry-run] [-q] <files or folders>
```

The command rewrites every designated initializer found under the given paths into declaration order.

- It handles all structs, or only `--struct`.
  `--fields` gives the new order explicitly, for example after changing a struct, or from metagen output.
- The type of each `{` comes from clangd, the field order from clang's JSON AST.
- Unresolvable lists are skipped silently.
  Unsafe ones (side effects that would change order, positional elements, comments between value and comma) are listed as `file:line: refused (...)` and left alone.
- `--check` changes nothing and exits 1 when a file would change; `--dry-run` is like `--check` but exits 0; `-q` prints only the summary.
- A second run changes nothing.
- Run it from a folder that has the compile database (or pass `--compile-commands-dir`), after the struct change.

## Excluded folders (`Exclude:`)

`Exclude: [ "ThirdParty", "build", "Build", "Golden", "Malformed" ]` in the nearest `.codeformat` lists path segments.
A file whose path below the `.codeformat` folder contains one of them never gets the project's rules.

- The match is on whole segments: `ThirdParty/foo/bar.cpp` and `Source/ThirdParty/x.cpp` match, `ThirdPartyX/x.cpp` does not.
- Such a file gets no codeformat passes, no designated-initializer helpers, no sort on save and no lint marks.
- Format Document and format on save on it make no edits at all.
  The exception is a `.clang-format` below the excluded folder (for example `ThirdParty/lib/.clang-format`): then plain clang-format with that style formats it.

Source `Source/Exclude.ts`, test `Tests/Unit/Exclude.test.ts`.

## Build, test, package

```powershell
cd Tools/CodeFormat/VSCode
npm ci --ignore-scripts           # dev dependencies only: typescript, @types/*, @vscode/vsce, @vscode/test-electron
npm run compile
npm run test:unit        # node:test, real clang and clangd on Tests/Fixtures
npm run test:host        # starts the installed VS Code with the extension and runs Tests/Host/Suite.ts
npm run package          # Tools\CodeFormat\VSCode\Dist\codeformat-cpp.vsix
```

`test:host` uses the installed VS Code:
`VSCODE_EXE` if set, else the one beside the `code` launcher on PATH; nothing is downloaded.
The tests that use codeformat read `CODEFORMAT_EXE` or PATH and are skipped without it.

## Source layout

| File | Purpose |
|---|---|
| `Source/CppScan.ts` | tiny C++ scanner (strings, comments, raw strings, directives) |
| `Source/InitList.ts` | list parsing, type guess from text, sort planning, side-effect check (no vscode dependency) |
| `Source/Resolver.ts` | clangd client, clang AST dump, compile flags, field cache |
| `Source/Format.ts` | clang-format + persistent codeformat client |
| `Source/Extension.ts` | providers and commands |
| `Tests/Unit`, `Tests/Host`, `Tests/Fixtures` | unit tests, extension-host tests, real C++ fixtures (templates, aliases, namespaces, nested aggregates, cross-header, macros) |

## Limits

- The field cache lives 60 s and is cleared on save; edit a struct and wait or save before expecting the new order.
- The first request starts clangd and clang (about 0.3-2 s); later ones reuse the process and the cache.
- Aggregates with base classes list only their own fields; anonymous unions are not expanded.
