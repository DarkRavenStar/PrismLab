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
| (f) Guide links | `// Guide: docs/learn/command-buffer.md` in a C++ comment, and a Markdown link whose target ends in `#L40` in a guide, become clickable (Ctrl+click); the second form opens that line | A document link provider; only paths of files that exist are linked. See "Guide links" below |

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

### Guide links (f)

Learning guides under `docs/learn/` and the code they explain point at each other with plain relative paths.

- In a C or C++ comment: `// Guide: docs/learn/command-buffer.md`, or `// Code: ../../engine/entities/CommandBuffer.h#L40`.
  The path is looked up next to the file first, then from the workspace folder.
  A path that starts with `./` or `../` is only looked up next to the file.
  A path to a file that does not exist is not underlined.
- In a Markdown guide: a link whose target is `../../engine/entities/CommandBuffer.h#L40` opens the file at line 40.
  A link without `#L` is left to the built-in Markdown support.
- The same text works without the extension:
  - on GitHub, the guide's own links open the file at the line (`#L40` is GitHub's own syntax);
  - in VS Code without the extension, Ctrl+P and the path opens a file, and Ctrl+G jumps to the line.
- The finder is `src/doclinks.ts` (no VS Code dependency, tested in `test/unit/doclinks.test.ts`); `test/host/suite.ts` checks the real provider.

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
npm ci --ignore-scripts  # exact versions from package-lock.json, no install scripts run (see "Supply chain" below)
npm run compile
npm run test:unit        # node:test, real clang and clangd on test/fixtures
npm test                 # the unit tests only (background, no window)
npm run test:host        # (opens a visible VS Code window and takes the focus, so it does nothing unless PRISMLAB_ALLOW_WINDOW=1 is set) starts the installed VS Code with the extension and runs test/host/suite.ts
npm run test:host:prismlab   # the PrismLab workspace with the clangd extension active: the designated-initializer fixture and an engine header
npm run package          # dist\prismlab-cpp.vsix (vsce; dist/ and node_modules/ stay untracked)
```

`test:host` uses the installed VS Code: `VSCODE_EXE` if set, else the one beside the `code` launcher on PATH.
Nothing is downloaded.
`SUITE=prismlab` also needs `PRISMLAB_ROOT` (the prismlab checkout).
The tests that use codeformat read `CODEFORMAT_EXE` or PATH and are skipped without it.

## Supply chain (npm)

Only five development packages are used; nothing from npm ships inside the `.vsix` (`vsce package --no-dependencies`).
All versions are exact in `package.json`, and `package-lock.json` (committed) pins the whole tree of 154 packages with their integrity hashes.

| Package | Version | Source | Unpacked size | Used for |
|---|---|---|---|---|
| `typescript` | 7.0.2 | registry.npmjs.org | 2.5 MB (plus the platform compiler package) | compile `src` and `test` |
| `@types/node` | 22.20.5 | registry.npmjs.org | 2.4 MB | Node typings |
| `@types/vscode` | 1.90.0 | registry.npmjs.org | 0.7 MB | VS Code API typings (matches `engines.vscode`) |
| `@vscode/test-electron` | 3.1.0 | registry.npmjs.org | 0.1 MB | starts the installed VS Code for the host tests (downloads nothing: the tests use the installed one) |
| `@vscode/vsce` | 4.1.0 | registry.npmjs.org | 0.2 MB | packages the `.vsix` |

The installed tree is about 103 MB in `node_modules/` (untracked).
Checks run on 2026-11-20, to repeat after any dependency change:

```powershell
npm ci --ignore-scripts      # no install script runs
npm audit                    # 0 high, 0 critical; 2 moderate, see below
npm audit signatures         # 154 packages with verified registry signatures, 7 with verified provenance attestations
npm query ":attr(scripts, [postinstall]),:attr(scripts, [install]),:attr(scripts, [preinstall])"   # install scripts that were skipped
```

- Install scripts: only `@vscode/vsce-sign` 2.1.0 has one.
  It unpacks a native signing helper that `vsce publish` and `vsce verify-signature` use; `vsce package` does not.
  It was skipped and is not needed.
- Audit: the two moderate findings are one advisory, a denial of service in `minimatch` 7.0.0 - 11.0.0 ([GHSA-g3hv-75wg-m249](https://github.com/advisories/GHSA-g3hv-75wg-m249)), reached through `@vscode/vsce`.
  `vsce` only runs on our own file list during packaging, never on untrusted input, so the risk is nil here.
  The automatic fix is a downgrade of `vsce` to 3.9.1; it is not applied.
  Re-check when a newer `vsce` is released.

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
| `src/doclinks.ts` | finds guide paths in comments and Markdown links with a line fragment (no vscode dependency) |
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
