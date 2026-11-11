# PrismLab C++ (VS Code extension)


Helpers for the PrismLab code style that sit beside clangd (clangd stays the IntelliSense engine).
Style rules: `docs/style/README.md` (long call layout, brace spacing, field order).

## Features

| Feature | What you get | How it works |
|---|---|---|
| (a) Designated-initializer completion | Type `.` inside `{ ... }`: the fields of the struct in declaration order; only fields after the last one already used are normal, earlier or already-set fields are dimmed (strikethrough) and sort last. Spec: `designated_initializer_plugin.cpp` | Type of the `{` from clangd (`textDocument/ast`), fields from `clang -Xclang -ast-dump=json` |
| (b) Type inlay hint | `Texture{ .width = 2 }`-style hint: the struct type is shown before an anonymous `{` call argument (`f(0, ` **Texture** `{ ... })`) | clangd `textDocument/ast` per `{` argument |
| (c) Sort | Command **PrismLab: Sort Designated Initializer** sorts the list under the cursor into declaration order, keeping comments with their elements; setting `prismlabCpp.sortDesignatedOnSave` does it for the whole file on save | Same field order; refuses on positional elements, unknown or repeated fields, comments between value and comma, and when the order of two elements with side effects (calls, assignment, `++`) would change |
| (d) Formatting | Format Document / Format Selection run **clang-format, then codeformat** (`(` on its own line, trailing commas) | `clang-format --assume-filename` per request; one persistent `codeformat --server` process |
| (e) Meta tags | `//[[meta::property[.EditorOnly = true, .Slider(0.0f, 1.0f, 0.1f)]]]` lines: the text inside `[[ ]]` gets C++ colouring (a TextMate injection), typing `.` completes the unused fields of the real meta struct in declaration order, hovering a field shows its type | Tag `meta::property` is the struct `<prismlabCpp.meta.namespace>::Property`; its fields come from clang's AST dump (`prismlabCpp.meta.schemaHeader` is passed as `-include` when the file does not include it). Design and schema: see below |

### Meta tags (e)

- Colouring: `syntaxes/meta-tag.injection.json` colours a `//[[meta::name[.Designator = value, ...]]]` comment.
  - It colours the namespace `meta::`, the tag name, each designator and the values.
  - Designators use the scope `variable.other.property.designator`.
  - Values (strings, numbers, `true`, calls) are coloured through the C++ grammar.
  - Other comments are untouched.
  - The test tokenizes with the installed VS Code's own `vscode-textmate` (`test/unit/metatag.test.ts`) and is skipped without VS Code.
- Function name with the open parenthesis on its own line: `syntaxes/call-name.injection.json` colours `createTexture` in `Texture t = createTexture` followed by a line holding only `(`.
  - A TextMate grammar sees one line at a time, so it cannot look at the next line.
  - The name is recognised by what comes before it: `=`, `return`, `,`, `(`, `?`, `:`, `obj.` / `obj->`.
  - It is also recognised when it stands alone on its line.
  - In both cases it must end the line.
  - Keywords and ALL_CAPS names alone on a line are skipped.
  - Without this rule the cpp grammar colours the name as a plain variable.
  - With clangd's semantic highlighting on, clangd's colour wins and the rule is redundant.
  - The same test file covers it.
  - A call with `(` on the same line is the cpp grammar's own rule.
- Completion and hover: fields come from the real struct, so they can never drift from the code.
  - Completion lists only fields not yet written in the tag, in declaration order.
  - Hover shows `type name`.
  - Tag names (`meta::` completion) and argument checking are not built, because they need the tag list from metagen.
- clangd and the tag lines: clangd attaches the comment lines above a declaration to its hover documentation, so each `//[[meta::...]]` line appears there.
  - The tags are joined with the ordinary comment text in one paragraph.
  - `prismlabCpp.hover.metaTags` = `hide` removes them from clangd's hover text, through the clangd extension's hover middleware.
  - The command **PrismLab: Show or Hide //[[meta::...]] Tags in Hover** flips the setting.
  - The default is `show`.
  - The strip function is unit-tested.
  - The live middleware path is not covered by a host test yet.

Everything fails closed: if the type or the fields cannot be determined, nothing is offered and nothing is changed.
That covers no clangd, no clang, a macro that hides the braces, and a template that is not instantiated.
Braced lists written inside a macro argument list (`MAKE(.a = 1)`) are not lists to the scanner and are left alone.

## Requirements

- clangd and clang: the setting (`prismlabCpp.clangdPath` / `clangPath`) if set, else `PATH`.
  If neither finds it you get an error message that names the setting.
  Nothing else is searched.
- clang-format 19: looked up in the same order, with the setting `prismlabCpp.clangFormatPath`.
- `codeformat` built from `tools/codeformat`, on `PATH` or set in `prismlabCpp.codeformatPath`. The four path settings are global and can be overridden per workspace or folder (scope machine-overridable).
- Compile flags: `compile_commands.json` or `compile_flags.txt` in a parent folder of the file, or in `prismlabCpp.compileCommandsDir`.
  The default is `-std=c++20`.

The extension starts its own clangd for AST queries, with indexing off and one process per window.
It therefore works without the clangd extension, and it does not replace it.
With the clangd extension active, clangd also offers its own designator entry per field (ranked by fuzzy score).
The extension uses clangd's public API (`getApi(1).languageClient`) and wraps its completion middleware.
Inside a designated initializer it resolved, clangd's entries that name one of the struct's fields are dropped.
Each field then appears once, in declaration order, with out-of-order ones dimmed.
Everywhere else clangd's answer is untouched.
`prismlabCpp.completion.mode` is `on` (default) or `off`.
With `off`, clangd's entries stay.
If a clangd extension update changes the middleware shape, the hook does nothing and the duplicates return.
`npm run test:host:prismlab` would then fail.

## Command line: reorder-initializers (codemod)

```powershell
node out\src\cli.js reorder-initializers [--struct gfx::Texture [--fields a,b,c]] [--check | --dry-run] [-q] <files or folders>
```

Rewrites every designated initializer found under the given paths into declaration order.
It covers all structs, or only `--struct`.
`--fields` gives the new order explicitly, for example after changing a struct or from metagen output.
The type of each `{` comes from clangd, and the field order from clang's JSON AST.
Unresolvable lists are skipped silently.
Unsafe ones are listed as `file:line: refused (...)` and left alone.
Unsafe means side effects that would change order, positional elements, or comments between value and comma.
`--check` changes nothing and exits 1 when a file would change.
A second run changes nothing.
Run it from a folder that has the compile database (or pass `--compile-commands-dir`), after the struct change.

## Build, test, package

```powershell
cd <tools>\vscode\prismlab-cpp
npm install              # dev dependencies only: typescript, @types/*, @vscode/vsce, @vscode/test-electron
npm run compile
npm run test:unit        # node:test, real clang and clangd on test/fixtures
npm test                 # the unit tests only (background, no window)
npm run test:host        # (opens a visible VS Code window and takes the focus, so it does nothing unless PRISMLAB_ALLOW_WINDOW=1 is set) starts the installed VS Code with the extension and runs test/host/suite.ts
npm run test:host:prismlab   # the PrismLab workspace with the clangd extension active: the designated-initializer fixture and an engine header
npm run package          # dist\prismlab-cpp.vsix
```

`test:host` uses the installed VS Code: `VSCODE_EXE` if set, else the one beside the `code` launcher on PATH.
Nothing is downloaded.
`SUITE=prismlab` also needs `PRISMLAB_ROOT` (the prismlab checkout).
The tests that use codeformat read `CODEFORMAT_EXE` or PATH and are skipped without it.

## Install

```powershell
code --install-extension dist\prismlab-cpp.vsix
```

Then reload VS Code.
To use it for formatting, select it as the default formatter for C++ (`"[cpp]": { "editor.defaultFormatter": "prismlab.prismlab-cpp" }`).
Uninstall: `code --uninstall-extension prismlab.prismlab-cpp`.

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

- The field cache lives 60 s and is cleared on save.
  After editing a struct, wait or save before expecting the new order.
- The first request starts clangd and clang, which takes about 0.3-2 s.
  Later requests reuse the process and the cache.
- Aggregates with base classes list only their own fields.
- Anonymous unions are not expanded.
