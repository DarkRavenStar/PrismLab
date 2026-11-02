# codeformat

A small, fast formatter for what `clang-format` cannot do.
It lexes C++ into structure-of-arrays tokens (kind, offset, length, line), annotates brackets once, lets each pass append edits, and applies all edits in one emit pass.
Style rules it serves: `prismlab/docs/style/README.md` (`(` placement, trailing commas); the clang-format half is in [../style/README.md](../style/README.md).

## Passes (v1)

| Pass | What it does |
|---|---|
| `paren-own-line` | `name(` + arguments on the following lines + `)` first on its line becomes `name` / `(` on its own line at the indentation of `)` / arguments / `)`. Skipped for control keywords (`if`, `for`, `while`, ...), for definitions and declarations whose `)` is followed by `{`, `:`, `->`, `= ...`, `const`, `noexcept`, `override`, `final`, and when `(` is followed by a comment on its line. |
| `trailing-comma` | Adds `,` after the last element of a braced list or enum body whose `}` is on its own line; a trailing `// comment` stays after the comma. Skipped when a comma exists or the list is empty or on one line. Braces are classified by a heuristic (no parser): a function-like macro whose body ends in `}` can be mistaken for a list. |

Both passes are idempotent (a second run changes nothing) and leave comments, strings, raw strings, character literals and preprocessor lines (including `\` continuations) untouched.

## Build

```powershell
cd <tools checkout>\codeformat
cmake --preset msvc ; cmake --build --preset msvc          # build\msvc\Release\codeformat.exe
cmake --preset clang-cl ; cmake --build --preset clang-cl  # build\clang-cl\Release\codeformat.exe
```

## Usage

```text
codeformat [options] <files...>          one file: result on stdout; several: need -i or --check
codeformat [options] --stdin [--assume-filename=NAME]    text from stdin, result on stdout (editors)
  -i                    rewrite files in place (changed files only)
  --check               print names of files that would change, exit 1 if any (stdin: exit code only)
  --lines=A:B           edit only lines A..B (1-based, inclusive); repeat for several ranges
  --passes=a,b          only these passes (default: all); see --list-passes
  --clang-format[=EXE]  run clang-format first, then codeformat (the order that works, see below)
  --jobs=N              worker threads for several files (default: hardware threads)
```

Exit codes: 0 nothing to do or done, 1 `--check` found changes, 2 error.

```powershell
codeformat.exe -i --clang-format src\a.cpp src\b.cpp                  # format files the project way
codeformat.exe --check --clang-format (git ls-files "*.cpp" "*.h")    # CI check: names the files that differ
Get-Content a.cpp | codeformat.exe --stdin --lines=40:60 --assume-filename=a.cpp   # on-type / range formatting
codeformat.exe --passes=trailing-comma -i a.cpp
```

### Order with clang-format

clang-format puts `(` back on the name's line, so it undoes `paren-own-line`.
The pipeline is therefore always **clang-format, then codeformat**, which `--clang-format` does in one call.
`--check --clang-format` compares the original with the result of that pipeline, so a file in its final form (`(` on its own line) reports clean, although `clang-format --dry-run` alone would flag it.
`codeformat --check` without `--clang-format` only checks codeformat's own passes and is also clean on final-form files.
Do not run clang-format alone on files in final form (format-on-save with clang-format only would undo long call layout); the VS Code extension will run both.

## VS Code (folder-level tasks, until the extension exists)

Open the `tools` folder in VS Code and use *Terminal > Run Task* with [../.vscode/tasks.json](../.vscode/tasks.json):
`codeformat: build (msvc)`, `codeformat: test`, `codeformat: bench`, `codeformat: format current file`, `codeformat: check folder`.
To format on demand in another project, add a task there that runs `codeformat -i --clang-format "${file}"` (`codeformat` on PATH, or its full path).

## Tests

```powershell
build\msvc\Release\codeformat_tests.exe tests\golden            # golden in/out pairs, idempotence, truncated-input robustness
python -I tests\test_cli.py build\msvc\Release\codeformat.exe   # exit codes, stdin, --lines, -i, clang-format order
ctest --preset msvc
```

Golden cases are `tests/golden/NAME.in.cpp` and `NAME.out.cpp`, with an optional `NAME.args` containing `passes a,b` and/or `lines A:B`.
Cases: `paren_basic` and `comma_basic` (each pass), `tricky` (macros, raw strings, comments, lambdas, nested calls, templates, digit separators), `range_*`, `only_comma`, `crlf`.

## Commented copies (`annotate`)

```powershell
codeformat annotate --root <prismlab checkout> [--notes docs/notes] [--out docs/annotated] [--check] [files...]
```

Writes fully commented copies of source files to `docs/annotated/<path>` from the source plus a sidecar notes file `docs/notes/<path>.notes`; with no file arguments every notes file is processed.
Notes file: `@file` (text goes after the file's leading `//` header) and `@at <text> [#N]` (text goes above the Nth line containing `<text>`, with that line's indentation); text lines are indented two spaces, `#` lines are ignored.
Added lines start with `//> `, so stripping them returns the source byte for byte: the tool refuses to write a copy that differs in any other way, and a note whose anchor no longer exists is an error (notes cannot rot silently).
`--check` exits 1 when a copy is missing or out of date (CI / `check.py`).
The tool also writes `docs/annotated/sources.cmake` (the copies that are translation units); in prismlab `-DPRISMLAB_BUILD_DOCUMENTED=ON` compiles them (`docs/annotated/CMakeLists.txt`), so a copy that drifted or a note that broke the code fails the build.
Proven on `source/app/version.cpp` and `source/editor/theme.cpp` (both compile as `prismlab_documented`, msvc).

## Persistent server (`--server`)

`codeformat --server` keeps documents between requests; protocol (bytes, header line then payload) is documented above `RunServer` in `src/main.cpp`.
`F` formats a whole text once; `O` / `C` / `G` open a document, apply a byte-offset edit (only the damaged tokens are re-lexed) and return the edits for a line range, without annotating the file.
A one-line edit in a 238 KB document takes about 27 us in process, see [BENCHMARKS.md](BENCHMARKS.md).

## Adding a pass

1. Write `void PassX(const Source&, const TokenArray&, const Annotation&, EditArray&)` in `src/passes.cpp`; it only appends edits (`edits.Add(offset, removeBytes, line, text)`), never changes text.
2. Declare it in `src/codeformat.hpp`, add a `bool x = true;` to `Options`, and a row to `PASSES` in `src/codeformat.cpp` (name, summary, member pointer, function). `--passes` and `--list-passes` pick it up.
3. Add `tests/golden/x.in.cpp` / `x.out.cpp` (use `x.args` with `passes x` to test it alone), including a case that must not change (comments, strings, macros).
4. Keep it idempotent: after the edit, the condition that triggered it must be false.
5. Rebuild, run the tests, add a row to the table above.

## The coding standard's layout passes and `.codeformat`

Three more passes implement what clang-format cannot express in `prismlab/docs/style/codingstandard.h/.cpp`; they are off unless a `.codeformat` file (or `--passes`) switches them on.

| Pass | Does |
|---|---|
| `brace-own-line` | `X x = {` / `return {` followed by a multi-line list: the `{` moves to its own line (one-line lists stay) |
| `expand-initializer` | a one-line designated initializer with `expand_min_fields` (default 3) or more fields, or with a nested list, becomes one field per line with a trailing comma; an N x N list of plain values (`matrix_size`, default 4) becomes one row per line; a list holding such a list expands too; lists with comments or template angle brackets are left alone |
| `blank-between-blocks` | a blank line after the closing brace of an `if`/`for`/`while`/`switch`/`try` block when another statement follows in the same scope |

`.codeformat` (nearest parent folder of the current folder, or `--config=FILE`; `--no-config` ignores it): `key = value` lines, `#` comments.
Keys: `passes` (comma list), `expand_min_fields`, `matrix_size`. Command-line options are read after the file and win.
Template with all rules: [../style/proposed/.codeformat](../style/proposed/.codeformat).

With `--clang-format` the pair clang-format + codeformat repeats (at most four rounds, only when one of these passes is on and the text changed) until nothing changes, because the passes produce text that clang-format would lay out again; the VS Code extension does the same.
`--clang-format-style=FILE` picks the `.clang-format` for that run.
`--report` prints, for each enabled pass run on its own after clang-format: files, edits and distinct lines it would change; for a measurement against the files as they are use [../style/wave2.py](../style/wave2.py) (`report`, `check`, `apply`).

## Limits

- Heuristic brace and call detection without a parser or preprocessor (the same text is formatted whatever `#if` branch is active).
- Edits of different passes that would overlap are resolved by skipping the later one; the next run applies it.
- Range mode filters edits by line but still lexes the whole file; see [BENCHMARKS.md](BENCHMARKS.md).
