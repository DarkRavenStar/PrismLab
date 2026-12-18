# PrismLab Code Formatter (VS Code extension)

One global extension for the shared C++ style (PrismLab and any other project with a `.codeformat` file); it sits beside clangd (clangd stays the IntelliSense engine).
The inner names are lowercase: extension id `codeformat.codeformat-cpp`, `codeformat.exe`, `.codeformat`, settings `codeformat.*`.
Style rules: the shared coding standard, in `Docs/Style/`.

## Parts

Each part has a switch; a change takes effect after **Developer: Reload Window**.

| Part | Setting (default `true`) | What it covers |
|---|---|---|
| Format | `codeformat.parts.format` (the older `codeformat.format.enabled` = `false` also turns it off) | (d) Format Document and Format Selection; format on save is VS Code's own `editor.formatOnSave` with this extension as the C++ formatter |
| Initializers | `codeformat.parts.initializers` | (a) completion, (b) inlay hint, (c) sort command and sort on save, (e) meta-tag completion and hover |
| Syntax | `codeformat.parts.syntax` | (f) own-line layout colours (also `codeformat.syntax.layoutTokens`), (g) guide links; the TextMate grammar colours (meta tags, own-line `<`) are static and stay on |
| Lint | `codeformat.parts.lint` | (h) an information mark (source `codeformat`) on each range that Format Document would change, on open, on save and shortly after an edit |

## Features

| Feature | What you get | How it works |
|---|---|---|
| (a) Designated-initializer completion | Type `.` inside `{ ... }`: the fields of the struct in declaration order; only fields after the last one already used are normal, earlier or already-set fields are dimmed (strikethrough) and sort last. Spec: `designated_initializer_plugin.cpp` | Type of the `{` from clangd (`textDocument/ast`), fields from `clang -Xclang -ast-dump=json` |
| (b) Type inlay hint | `Texture{ .width = 2 }`-style hint: the struct type is shown before an anonymous `{` call argument (`f(0, ` **Texture** `{ ... })`) | clangd `textDocument/ast` per `{` argument |
| (c) Sort | Command **PrismLab Code Formatter: Sort Designated Initializer** sorts the list under the cursor into declaration order, keeping comments with their elements; setting `codeformat.sortDesignatedOnSave` does it for the whole file on save | Same field order; refuses on positional elements, unknown or repeated fields, comments between value and comma, and when the order of two elements with side effects (calls, assignment, `++`) would change |
| (d) Formatting | Format Document / Format Selection run **clang-format, then codeformat** (`(` on its own line, trailing commas) | `clang-format --assume-filename` per request; one persistent `codeformat --server` process |
| (e) Meta tags | `//[[meta::property[.EditorOnly = true, .Slider(0.0f, 1.0f, 0.1f)]]]` lines: the text inside `[[ ]]` gets C++ colouring (a TextMate injection), typing `.` completes the unused fields of the real meta struct in declaration order, hovering a field shows its type | Tag `meta::property` is the struct `<codeformat.meta.namespace>::Property`; its fields come from clang's AST dump (`codeformat.meta.schemaHeader` is passed as `-include` when the file does not include it). Design and schema: see below |

### Own-line layouts (f)

The shared C++ style puts `(` on its own line for wrapped calls and for declarations whose parameter spans lines, and `<` on its own line for wrapped template arguments.
A TextMate grammar reads one line at a time, so with better-cpp-syntax (and the built-in grammar) the name before such a line is coloured as a variable, and the types inside the template arguments as variables too.
Two parts fix it (2026-11-25):

- `syntaxes/layout.injection.json`: a `<` alone on its line opens a template-argument range that reuses better-cpp-syntax's own `template_call_context`, so `std::array<int, 4>` and the rest inside get their one-line colours.
- `src/layouttokens.ts`: a semantic-token provider that looks at the next code line: a name before a `(` line is a `function` (with `declaration` and parameter/type tokens for the parameters of a declaration), a name before a `<` line is a `type`.
  Setting `codeformat.syntax.layoutTokens`: `auto` (default) provides them only when clangd and the C/C++ extension's IntelliSense are both off, because VS Code uses the first provider that answers and theirs are richer; `on`, `off`.
  Unit test: `test/unit/layouttokens.test.ts`.
  Manual check: open `test/fixtures/layout_colours.cpp`; each own-line block must look like the one-line lines 8 and 9 (before and after: `Docs/CodeFormat/Examples/layout_colours_before_after.png` in the repository, measured: `CallDefaultLambdaB` #9CDCFE before, #DCDCAA after; `function`, `tuple`, `array` #9CDCFE or white before, #4EC9B0 after).

### Guide links (g)

A path in a C or C++ comment (`// Guide: Docs/Learn/01-dod-tables-and-handles.md`) and a Markdown link whose relative target ends in a line fragment such as `#L40` become clickable when the file exists, relative to the file's folder or the workspace folder.
Source `src/doclinks.ts` , unit test `test/unit/doclinks.test.ts`, fixtures `test/fixtures/guide_links.*`.

### Lint (h)

Runs the Format Document pipeline in the background (nothing is written) and marks what it would change, so a file that is not in the shared style shows in the Problems panel.
Only in projects with a `.codeformat` file; intent patterns (I1 to I7 of the shared style) are left alone by the formatter, so they are never marked.

### Meta tags (e)

- Colouring: `syntaxes/meta-tag.injection.json` injects the C++ grammar between `[[meta::name` and `]]` inside a `//` comment; other comments are untouched. Tested by tokenizing with the installed VS Code's own `vscode-textmate` (`test/unit/metatag.test.ts`, skipped without VS Code).
- Completion and hover: fields come from the real struct, so they can never drift from the code. Completion lists only fields not yet written in the tag, in declaration order; hover shows `type name`. Tag names (`meta::` completion) and argument checking are not built: they need the tag list from metagen.
- clangd and the tag lines: clangd attaches the comment lines above a declaration to its hover documentation, so each `//[[meta::...]]` line appears there (verified against clangd: the tags are joined with the ordinary comment text in one paragraph). `codeformat.hover.metaTags` = `hide` removes them from clangd's hover text (through the clangd extension's hover middleware); command **PrismLab Code Formatter: Show or Hide //[[meta::...]] Tags in Hover** flips it. Default `show`. The strip function is unit-tested; the live middleware path is not covered by a host test yet.

Everything fails closed: if the type or the fields cannot be determined (no clangd, no clang, macro that hides the braces, template not instantiated), nothing is offered and nothing is changed.
Braced lists written inside a macro argument list (`MAKE(.a = 1)`) are not lists to the scanner and are left alone.

## Requirements

- clangd and clang: the setting (`codeformat.clangdPath` / `clangPath`) if set, else `PATH`; if neither finds it you get an error message that names the setting. Nothing else is searched.
- clang-format 19 (same order; `codeformat.clangFormatPath`).
- `codeformat` built from `Tools/CodeFormat/Formatter`, on `PATH` or set in `codeformat.codeformatPath`. The four path settings are global and can be overridden per workspace or folder (scope machine-overridable).
- Compile flags: `compile_commands.json` or `compile_flags.txt` in a parent folder of the file (or `codeformat.compileCommandsDir`); default `-std=c++20`.

The extension starts its own clangd for AST queries (indexing off, one process per window) so it works without the clangd extension; it does not replace it.
With the clangd extension active, clangd also offers its own designator entry per field (ranked by fuzzy score). The extension uses clangd's public API (`getApi(1).languageClient`) and wraps its completion middleware: inside a designated initializer it resolved, clangd's entries that name one of the struct's fields are dropped, so each field appears once, in declaration order, out-of-order ones dimmed. Everywhere else clangd's answer is untouched. `codeformat.completion.mode`: `on` (default) or `off` (then clangd's entries stay). If a clangd extension update changes the middleware shape, the hook does nothing and the duplicates return; the host test would fail.

## Command line: reorder-initializers (codemod)

```powershell
node out\src\cli.js reorder-initializers [--struct gfx::Texture [--fields a,b,c]] [--check | --dry-run] [-q] <files or folders>
```

Rewrites every designated initializer found under the given paths into declaration order (all structs, or only `--struct`; `--fields` gives the new order explicitly, e.g. after changing a struct, or from metagen output).
The type of each `{` comes from clangd, the field order from clang's JSON AST; unresolvable lists are skipped silently, unsafe ones (side effects that would change order, positional elements, comments between value and comma) are listed as `file:line: refused (...)` and left alone.
`--check` changes nothing and exits 1 when a file would change; a second run changes nothing.
Run it from a folder that has the compile database (or pass `--compile-commands-dir`), after the struct change.

## Excluded folders (`Exclude:`)

`Exclude: [ "ThirdParty", "build", "Golden", "Malformed" ]` in the nearest `.codeformat` lists path segments. A file whose path below the `.codeformat` folder contains one of them (whole segments, so `ThirdParty/foo/bar.cpp` and `Source/ThirdParty/x.cpp` match, `ThirdPartyX/x.cpp` does not) never gets the project's rules: no codeformat passes, no designated-initializer helpers, no sort on save, no lint marks.
Format Document and format on save on such a file make no edits at all, unless a `.clang-format` exists below the excluded folder (for example `ThirdParty/lib/.clang-format`): then plain clang-format with that style formats it. Source `src/exclude.ts`, test `test/unit/exclude.test.ts`.

## Build, test, package

```powershell
cd Tools/CodeFormat/vscode
npm ci --ignore-scripts           # dev dependencies only: typescript, @types/*, @vscode/vsce, @vscode/test-electron
npm run compile
npm run test:unit        # node:test, real clang and clangd on test/fixtures
npm run test:host        # starts the installed VS Code with the extension and runs test/host/suite.ts
npm run package          # dist\codeformat-cpp.vsix
```

`test:host` uses the installed VS Code: `VSCODE_EXE` if set, else the one beside the `code` launcher on PATH; nothing is downloaded. The tests that use codeformat read `CODEFORMAT_EXE` or PATH and are skipped without it.

## Install

```powershell
code --install-extension dist\codeformat-cpp.vsix
```

Then reload VS Code.
To use it for formatting, select it as the default formatter for C++ (`"[cpp]": { "editor.defaultFormatter": "codeformat.codeformat-cpp" }`).
Uninstall: `code --uninstall-extension codeformat.codeformat-cpp`.

## Layout

| File | Purpose |
|---|---|
| `src/cppscan.ts` | tiny C++ scanner (strings, comments, raw strings, directives) |
| `src/initlist.ts` | list parsing, type guess from text, sort planning, side-effect check (no vscode dependency) |
| `src/resolver.ts` | clangd client, clang AST dump, compile flags, field cache |
| `src/format.ts` | clang-format + persistent codeformat client |
| `src/extension.ts` | providers and commands |
| `test/unit`, `test/host`, `test/fixtures` | unit tests, extension-host tests, real C++ fixtures (templates, aliases, namespaces, nested aggregates, cross-header, macros) |

## Limits

- The field cache lives 60 s and is cleared on save; edit a struct and wait or save before expecting the new order.
- The first request starts clangd and clang (about 0.3-2 s); later ones reuse the process and the cache.
- Aggregates with base classes list only their own fields; anonymous unions are not expanded.
