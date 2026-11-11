# codeformat

A small, fast formatter for what `clang-format` cannot do.
It lexes C++ into structure-of-arrays tokens (kind, offset, length, line).
It annotates brackets once, lets each pass append edits, and applies all edits in one emit pass.
It serves the style rules in `docs/style/README.md`, such as `(` placement and trailing commas.
The clang-format half is in [../style/README.md](../style/README.md).

## Passes (v1)

| Pass | What it does |
|---|---|
| `paren-own-line` | long call layout: `name(` + arguments on the following lines + `)` first on its line becomes `name` / `(` on its own line at the indentation of `)` / arguments / `)`. Skipped for control keywords (`if`, `for`, `while`, ...), for definitions and declarations whose `)` is followed by `{`, `:`, `->`, `= ...`, `const`, `noexcept`, `override`, `final`, and when `(` is followed by a comment on its line. |
| `trailing-comma` | Adds `,` after the last element of a braced list or enum body whose `}` is on its own line; a trailing `// comment` stays after the comma. Skipped when a comma exists or the list is empty or on one line. Braces are classified by a heuristic (no parser): a function-like macro whose body ends in `}` can be mistaken for a list. |

Both passes are idempotent, so a second run changes nothing.
They leave comments, strings, raw strings, character literals and preprocessor lines untouched, including `\` continuations.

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
`--check --clang-format` compares the original with the result of that pipeline.
A file in its final form (`(` on its own line) therefore reports clean, although `clang-format --dry-run` alone would flag it.
`codeformat --check` without `--clang-format` only checks codeformat's own passes and is also clean on final-form files.
Do not run clang-format alone on files in final form.
Format-on-save with clang-format only would undo long call layout.
The VS Code extension runs both.

## VS Code (folder-level tasks, until the extension exists)

Open the `tools` folder in VS Code and use *Terminal > Run Task* with the tasks in the `tools` workspace folder:
`codeformat: build (msvc)`, `codeformat: test`, `codeformat: bench`, `codeformat: format current file`, `codeformat: check folder`.
To format on demand in another project, add a task there that runs `codeformat -i --clang-format "${file}"` (`codeformat` on PATH, or its full path).

## Tests

```powershell
build\msvc\Release\codeformat_tests.exe tests\golden            # golden in/out pairs, idempotence, truncated-input robustness
python -I tests\test_cli.py build\msvc\Release\codeformat.exe   # exit codes, stdin, --lines, -i, clang-format order
ctest --preset msvc
```

Golden cases are `tests/golden/NAME.in.cpp` and `NAME.out.cpp`, with an optional `NAME.args` containing `passes a,b` and/or `lines A:B`.
Cases:

- `paren_basic` and `comma_basic`: each pass
- `tricky`: macros, raw strings, comments, lambdas, nested calls, templates, digit separators
- `range_*`
- `only_comma`
- `crlf`

## Commented copies (`annotate`, file header)

```powershell
codeformat annotate --root <prismlab checkout> [--notes docs/notes] [--out docs/annotated] [--check] [files...]
```

It writes fully commented copies of source files to `docs/annotated/<path>`.
The input is the source plus a sidecar notes file `docs/notes/<path>.notes`.
With no file arguments every notes file is processed.
A notes file has two kinds of entry:

- `@file`: the text goes after the file's leading `//` header.
- `@at <text> [#N]`: the text goes above the Nth line containing `<text>`, with that line's indentation.

Text lines are indented two spaces.
`#` lines are ignored.
Added lines start with `//> `, so stripping them returns the source byte for byte.
The tool refuses to write a copy that differs in any other way.
A note whose anchor no longer exists is an error, so notes cannot rot silently.
`--check` exits 1 when a copy is missing or out of date (CI / `check.py`).
The tool also writes `docs/annotated/sources.cmake`, which lists the copies that are translation units.
A project can add it to its build.
A copy that drifted or a note that broke the code then fails the build.
Examples: `source/app/Version.cpp` and `source/editor/Theme.cpp`.
Both copies compile as `prismlab_documented` (msvc).

## Persistent server (`--server`)

`codeformat --server` keeps documents between requests.
The protocol (bytes, header line then payload) is documented above `RunServer` in `src/Main.cpp`.
`F` formats a whole text once.
`O` / `C` / `G` open a document, apply a byte-offset edit and return the edits for a line range.
Only the damaged tokens are re-lexed, and the file is not annotated.
A one-line edit in a 238 KB document takes about 27 us in process, see [BENCHMARKS.md](BENCHMARKS.md).

## Adding a pass

1. Write `void PassX(const SourceText&, const TokenTable&, const StructureTable&, EditTable&)` in `src/Passes.cpp`.
   It only appends edits (`edits.Add(offset, removeBytes, line, text)`) and never changes text.
2. Declare it in `src/CodeFormat.h`.
   Add a `bool x = true;` to `FormatOptions`.
   Add a row to `RADIX_PASS_COUNT` in `src/CodeFormat.cpp` with name, summary, member pointer and function.
   `--passes` and `--list-passes` pick it up.
3. Add `tests/golden/x.in.cpp` / `x.out.cpp`.
   Use `x.args` with `passes x` to test it alone.
   Include a case that must not change, such as comments, strings or macros.
4. Keep it idempotent: after the edit, the condition that triggered it must be false.
5. Rebuild, run the tests, add a row to the table above.

## The coding standard's layout passes and `.codeformat`

Three more passes implement what clang-format cannot express in `docs/style/CodingStandard.h/.cpp`.
They are off unless a `.codeformat` file or `--passes` switches them on.

| Pass | Does |
|---|---|
| `brace-own-line` | `X x = {` / `return {` followed by a multi-line list: the `{` moves to its own line (one-line lists stay) |
| `expand-initializer` | a one-line designated initializer with `expand_min_fields` (default 3) or more fields, or with a nested list, becomes one field per line with a trailing comma; an N x N list of plain values (`matrix_size`, default 4) becomes one row per line; a list holding such a list expands too; lists with comments or template angle brackets are left alone |
| `blank-between-blocks` | a blank line after the closing brace of an `if`/`for`/`while`/`switch`/`try` block when another statement follows in the same scope |

`.codeformat` is found in the nearest parent folder of the current folder, or through `--config=FILE`.
`--no-config` ignores it.
It holds `key = value` lines and `#` comments.
Keys: `passes` (comma list), `expand_min_fields`, `matrix_size`. Command-line options are read after the file and win.
Template with all rules: [../style/standard/.codeformat](../style/standard/.codeformat).

With `--clang-format` the pair clang-format + codeformat repeats until nothing changes.
The passes produce text that clang-format would lay out again.
There are at most four rounds, and only when one of these passes is on and the text changed.
The VS Code extension does the same.
`--clang-format-style=FILE` picks the `.clang-format` for that run.
`--report` runs each enabled pass on its own after clang-format.
For each pass it prints the files, edits and distinct lines it would change.
Run it on a copy of the files to see how many lines the passes would change.

## Limits

- Heuristic brace and call detection without a parser or preprocessor (the same text is formatted whatever `#if` branch is active).
- Edits of different passes that would overlap are resolved by skipping the later one.
  The next run applies it.
- Range mode filters edits by line but still lexes the whole file.
  See [BENCHMARKS.md](BENCHMARKS.md).
