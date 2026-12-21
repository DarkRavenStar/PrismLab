# codeformat

This page is for anyone who changes the formatter or wants to know exactly what each pass does.
Using it in a project and in VS Code is in [README.md](README.md).

codeformat is a small, fast formatter for what `clang-format` cannot do.
It lexes C++ into structure-of-arrays tokens (kind, offset, length, line).
It annotates brackets once, lets each pass append edits, and applies all edits in one emit pass.
It serves the style rules in `Docs/Style/README.md`, such as `(` placement and trailing commas.
The clang-format half is described in [Style options](README.md#style-options-of-this-repository).

Contents: [passes](#passes-v1), [build](#build), [usage](#usage), [VS Code](#vs-code), [tests](#tests), [persistent server](#persistent-server---server), [adding a pass](#adding-a-pass), [the layout passes and `.codeformat`](#the-coding-standards-layout-passes-and-codeformat), [limits](#limits).

## Passes (v1)

These two passes are on by default.

- `paren-own-line`:
  long call layout: `name(` + arguments on the following lines + `)` first on its line becomes `name` / `(` on its own line at the indentation of `)` / arguments / `)`.
  Skipped for control keywords (`if`, `for`, `while`, ...), for definitions with a body (after the `)` and its qualifiers `const`, `noexcept`, `override`, `final`, `volatile`, a `-> type` or a requires-clause comes a `{`, a `:` constructor initializer or an `= ...` other than `= 0`, `= default`, `= delete`; a declaration ending in `;`, `= 0;`, `= default;` or `= delete;` moves like `);`), and when `(` is followed by a comment on its line.
- `trailing-comma`:
  Adds `,` after the last element of a braced list or enum body whose `}` is on its own line; a trailing `// comment` stays after the comma.
  Skipped when a comma exists or the list is empty or on one line.
  Braces are classified by a heuristic (no parser): a function-like macro whose body ends in `}` can be mistaken for a list.

Both passes are idempotent, so a second run changes nothing.
They leave comments, strings, raw strings, character literals and preprocessor lines untouched, including `\` continuations.

## Build

```powershell
cd Tools\CodeFormat\Formatter
cmake --preset msvc ; cmake --build --preset msvc --config Release          # build\msvc\Release\codeformat.exe
cmake --preset clang-cl ; cmake --build --preset clang-cl --config Release  # build\clang-cl\Release\codeformat.exe
```

## Usage

```text
codeformat [options] <files...>          one file: result on stdout; several: need -i or --check
codeformat [options] --stdin [--assume-filename=NAME]    text from stdin, result on stdout (editors)
  -i                    rewrite files in place (changed files only)
  --check               print names of files that would change, exit 1 if any (stdin: exit code only)
  --lines=A:B           edit only lines A..B (1-based, inclusive, 1 <= A <= B); repeat for several ranges
  --passes=a,b          only these passes (default: the passes `.codeformat` turns on; without one, `paren-own-line` and `trailing-comma`); see --list-passes
  --clang-format[=EXE]  run clang-format first, then codeformat (the order that works, see below)
  --jobs=N              worker threads for several files (default: hardware threads)
  --config=FILE         use this .codeformat instead of searching for one
  --no-config           ignore any .codeformat
  --clang-format-style=FILE   the .clang-format for this run
  --report              run each enabled pass on its own after clang-format and print what it would change
  --list-passes         list the passes and exit
  --server              persistent server for editors (see below)
  -h, --help            usage
```

Exit codes: 0 nothing to do or done, 1 `--check` found changes, 2 error.

`-i` writes the new text to a temporary file beside the target and renames it over the target.
A read-only file stays as it is, and further hard links to a rewritten file keep the old text.
With `--clang-format`, `--lines` is passed to clang-format as well, one run per range, and the codeformat passes follow the lines it moved.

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

## VS Code

The extension in `Tools/CodeFormat/vscode` runs both programs on save ([TOOLS.md](../TOOLS.md#the-vs-code-extension)).
The repository's tasks *prismlab: format active file*, *prismlab: format all (check)* and *prismlab: format all* run `Tools/Format.py`.
To format on demand in another project, add a task there that runs `codeformat -i --clang-format "${file}"` (`codeformat` on PATH, or its full path).

## Tests

```powershell
build\msvc\Release\codeformat_tests.exe                      # golden in/out pairs, idempotence, truncated-input robustness
python -I Tests\TestCLI.py build\msvc\Release\codeformat.exe   # exit codes, stdin, --lines, -i, clang-format order
python -IB ..\..\Format.py --selftest                       # shared driver format/check results (no binary needed)
ctest --preset msvc                                          # golden tests and the benchmark on an empty file
```

Golden cases are `Tests/Golden/NAME.in.cpp` and `NAME.out.cpp`, with an optional `NAME.args` containing `passes a,b`, `lines A:B` and/or `column_limit N`.
Cases:

- `paren_basic` and `comma_basic`: each pass
- `tricky`:
  macros, raw strings, comments, lambdas, nested calls, templates, digit separators
- `range_*`
- `only_comma`
- `crlf`
- `move_anon_*`: the anonymous-namespace move, and the blocks that must stay
- `bom`, `block_keywords`: braces that must not be taken for lists
- `indent_comment`, `comment_backslash`: indent detection and a comment that must stay where it is

## Persistent server (`--server`)

`codeformat --server` keeps documents between requests.
The protocol (bytes, header line then payload) is documented above `RunServer` in `Src/Main.cpp`.
It reads the `.codeformat` above the folder it is started in.
A header it cannot read is answered with `E` and ends the process.
`F` formats a whole text once.
`O` / `C` / `G` open a document, apply a byte-offset edit and return the edits for a line range.
Only the damaged tokens are re-lexed, and the file is not annotated.
A one-line edit in a 238 KB document took about 27 us in process on 2026-11-01 (28 hardware threads, Windows 11, Release build), see [BENCHMARKS.md](BENCHMARKS.md).

## Adding a pass

1. Write `void PassX(const SourceText&, const TokenTable&, const StructureQuery&, TokenRange, EditTable&, const FormatOptions&)` in `Src/Passes.cpp`.
   It only appends edits (`edits.Add(offset, removeBytes, line, text)`) and never changes text.
2. Declare it in `Src/CodeFormat.h`.
   Add a `bool x = true;` to `FormatOptions`.
   Add a row to `RADIX_PASS_COUNT` in `Src/CodeFormat.cpp` with name, summary, member pointer and function.
   `--passes` and `--list-passes` pick it up.
3. Add `Tests/Golden/x.in.cpp` / `x.out.cpp`.
   Use `x.args` with `passes x` to test it alone.
   Include a case that must not change, such as comments, strings or macros.
4. Keep it idempotent:
   after the edit, the condition that triggered it must be false.
5. Rebuild, run the tests, add an entry to the pass list above.

## The coding standard's layout passes and `.codeformat`

More passes implement what clang-format cannot express in `Docs/Style/CodingStandard.h/.cpp`.
They are off unless a `.codeformat` file or `--passes` switches them on.

- `brace-own-line`:
  `X x = {` / `return {` followed by a multi-line list: the `{` moves to its own line (one-line lists stay)
- `expand-initializer`:
  a one-line designated initializer with `ExpandInitializer: MinFields` (default 3; 0 expands every one) or more fields, or with a nested list, becomes one field per line (`ExpandInitializer: NestedLists: true`, R6, also expands any list that has a braced list as an element, inner lists stay on one line, and splits a list that is multi-line already but packs several `{ ... }` elements on one line, so every `{ ... }` has its own line; a list with a comment or a plain element is left as it is) with a trailing comma; an N x N list of plain values (`ExpandInitializer: MatrixSize`, default 4; below 2 there are no matrices) becomes one row per line; a list holding such a list expands too; lists with comments or template angle brackets are left alone
- `wrapped-list`:
  a braced initializer list whose `{` and `}` are on different lines (after `=`, `return`, `T name{`, a call argument, a member initializer, or inside another list) becomes `{` on its own line at the statement's indentation, one element per line one indent in with a trailing comma, and `}` plus its `;`, `,` or `)` on its own line; a list written on one line stays as it is (the `expand-initializer` rules still apply to it); a nested wrapped list is laid out in the next round.
  Lists with a comment, a preprocessor line, a `;` or template angle brackets inside are left alone.
  Key `WrappedList`
- `blank-between-blocks`:
  a blank line after the closing brace of an `if`/`for`/`while`/`switch`/`try` block when another statement follows in the same scope
- `move-anonymous-namespace`:
  a `namespace { ... }` inside a named namespace moves, with its leading comment lines, in front of the outermost named namespace (dedented to file scope; lines inside a raw string or block comment keep their blanks); the block stays when a preprocessor line lies between it and that namespace, a conditional crosses its braces, the file has `using namespace` inside a named namespace, or the block uses an unqualified name the file declares in a named namespace before it; names declared only in headers are not seen, the compiler reports those; off by default;
  `Tools/Check.py` runs it in `--check` mode and only reports
- `requires-brace-own-line`:
  the body of a multi-line requires-expression: `requires(const T& value) {` becomes `requires(const T& value)` / `{` at the same indentation.
  A requires-clause (after `)` or `>`) stays; a body written on one line is expanded too (R1: `{` own line, one statement per line, `}` own line, the `;` after it kept; a body with a comment stays).
  Key `RequiresBraceOwnLine`.
- `template-args-own-line`:
  R5: a wrapped template argument list becomes `Name` / `<` / one argument per line / `>`, like a call, with `<` and `>` two indents in and the arguments three.
  Also `= Name<...>;` that clang-format broke after the `=`: the name joins the `=` line (`using Lookup = std::tuple`) and the arguments go one per line.
  The `<` moves only when the `>` is first on its line at the indentation of the `<` line, so a comparison that wraps is left alone.
  Key `TemplateArgsOwnLine`.
- `blank-line-groups`:
  a blank line after a multi-line statement that ends in `);`, `};` or `}();` (wrapped call, lambda definition, multi-line initializer) when another statement follows in the same block.
  Never removes a blank line, adds none before `}`, and skips class and namespace scope and type definitions.
  Key `BlankLineGroups: AroundMultiLineStatements`.
- `constructor-empty-body`:
  R2: a constructor with an initializer list and an empty body: two or more initializers give `{` and `}` on lines of their own at the constructor's indentation, exactly one gives ` {}` on the initializer's line.
  A body with anything inside (a comment too) stays.
  Key `ConstructorEmptyBody`.
- `token-paste-spaces`:
  R9: exactly one space on each side of `##` in a preprocessor line (not in strings, character literals or comments, not in `#include`;
  `#` stringify untouched; a `##` at the start or end of a continuation line keeps its line break).
  Key `TokenPasteSpaces`.
- `blank-after-file-header`:
  the comment lines at the very top of a file followed directly by `#pragma once`: a blank line goes between them.
  Key `BlankAfterFileHeader`.
- `blank-between-meta-properties`:
  a `META_PROPERTY(...)` that follows a member (`;`) on the next line gets a blank line above it (and above the comment lines that belong to it); the first pair of a struct stays.
  Key `BlankBetweenMetaProperties`.
- `blank-between-declarations`:
  headers only (`.h`, `.hpp`, `.hh`, `.hxx`, `.inl`, `.hlsli`): two function declarations (`Name(...) qualifiers;`, `= 0`, `= default`, `= delete`, a trailing return type) on consecutive lines at namespace, class or file scope get a blank line between them, above the second one's leading comment.
  Definitions, data members, aliases, macro calls, access labels and preprocessor lines break the run.
  Key `BlankBetweenDeclarations`.
- `blank-before-final-return`:
  a `return ...;` that is the last statement of a block and has another statement before it gets a blank line above it (and above its leading comments).
  Not for the first statement of a block, a `case` label, a braceless body, or a return after a control block when `blank-between-blocks` is on.
  Key `BlankBeforeFinalReturn`.
- `blank-before-blocks`:
  an `if`/`for`/`while`/`switch`/`try`/`do` that starts a line after a statement ending in `;` gets a blank line above it (and above its leading comments).
  Not after `{`, a `case`/`default` label, `else`, a block's `}` (that is `blank-between-blocks`), or a preprocessor line, and not for the `while` of a do-while.
  Key `BlankBeforeBlocks`.
- `trailing-comment-above`:
  R10: a statement whose trailing `//` comment makes it longer than `ColumnLimit` (default 120, with `TabWidth` default 4 for measuring): the comment moves to its own line above the statement and a wrapped statement joins back onto one line when it fits.
  Not for `/* */` comments, comments inside the statement, statements with braces other than a braced list of plain values (`{ 0.0f, 1.0f }`: no nested list, no designator; those lists join and the comment moves above), the body of a braceless `if` / `else` / `for` / `while` (the comment stays trailing: above the body it would cut the head from its body, above the head it would join them; the full pipeline never meets this case because clang-format's `InsertBraces` has already added the braces and the comment moves above the statement inside them), or a statement that is too long even without the comment.
  Key `TrailingCommentAbove`.
- `assignment-rhs-own-line`:
  a right-hand side that wraps at an operator (`+`, `&&`, `?`, ...) starts on the line after `=`, one indent in.
  A call, list or lambda that opens on the `=` line stays.
  Key `AssignmentRhsOwnLine`.

Each file uses the nearest `.codeformat` at or above its own folder, or the one given with `--config=FILE`.
`--stdin` looks above `--assume-filename`, and `--server` above the folder it is started in.
`--no-config` ignores it.

How the file is read:

- It is a small YAML subset: `#` comments, `Key: scalar`, one nested key level, and flow lists.
- The rules are written one per key beside `.clang-format`; see the [template .codeformat](../../Tools/CodeFormat/Templates/.codeformat).
- A key the file leaves out keeps its default: `ParenOwnLine` and `TrailingComma` stay on, every other pass stays off.
  The old form is the other way round: a pass missing from `passes =` is off.
- The reader is strict:
  an unknown key, a repeated key, a bad value or a tab in the indentation stops the run with exit code 2 and the line number.
  A UTF-8 byte order mark at the start is ignored.
- `ClangFormat` and `Version` are checked but not used: clang-format finds its `.clang-format` the usual way (or `--clang-format-style=FILE`).

Keys with their own rules:

- `ParenOwnLine` is `Calls`, `CallsAndDeclarations`, or `Off`.
  `Calls` moves `(` only for calls: a wrapped declaration keeps `Name(`, unless one of its parameters itself spans lines (a lambda default argument), then it is laid out like a call.
  `CallsAndDeclarations` keeps the older behaviour for both.
- `ParenOwnLineMinArguments: 5` (R7; PrismLab uses 0, so every wrapped list qualifies) limits either mode to lists with at least that many top-level arguments or parameters that span lines AND are past `ColumnLimit`.
  Joined onto the `Name(` line (with the rest of the `)` line, trailing comments left out) they would not fit; shorter lists, and lists the author broke that would fit, keep their layout.
  A list with a comment inside never fits.
  Template argument commas do not count.
  A definition with a body (`)` followed by `{`) is never moved.
  Absent or 0 keeps the old rule.
- `ExpandInitializer` holds `MinFields` and `MatrixSize`; giving either switches the pass on.
  `Enabled: false` in that section switches it off whichever line comes first.
- `ColumnLimit` (default 120) and `TabWidth` (default 4) measure lines for `TrailingCommentAbove` and for `ParenOwnLineMinArguments`.
- `Exclude: [ "ThirdParty", "build" ]` lists path segments.
  A file whose path below the `.codeformat` folder contains one of them as whole segments (a `A/B` entry must match as a run) is never changed.
  This holds from the command line (`-i`, `--check`, `--stdin` with `--assume-filename`) and from `--server` (the text comes back unchanged, range requests give no edits).
  One entry may be written without brackets.

### KeepAuthorBreaks and OneOperandPerLine (I3 to I6)

clang-format joins or moves line breaks the author chose on purpose.
With `KeepAuthorBreaks: true` the pipeline notes, in the original text, each construct laid out line by line and puts those breaks back after clang-format and the passes have run:

- an operator chain broken after the operator, with one operand or several per line (every break at the end of a line is kept, the operators inside a line stay joined; a single break counts) (operators from `OneOperandPerLine`, for example `[ "&&", "||", "+" ]`, and always the `|` of a ranges pipeline),
- a method chain with one `.Call()` / `->Call()` per line,
- a ternary with one arm per line (every `:` at the end of its line, or every `:` at the start of one),
- a braced list of plain values written over several lines (R8: no nested braces, brackets or comments; the author's rows and a closing `}` on its own line or after the last value are kept, continuation lines one indent in),
- a lambda written on one line (clang-format would expand it; the author's spacing inside is kept, and so is the call around it when the lambda is the call's only argument, as in `std::views::filter([](int item) { ... })`).

Constructs are matched by their token sequence, never by line number.
Anything not recorded is never touched; a construct with a comment inside is not recorded; the same tokens laid out two different ways in one file are ignored.
A chain is restored only where the token before and after it match too, so the same tokens inside another statement stay as formatted; a lambda written as a block counts as a second layout of the same tokens.
A chain the author did not write one operand per line gets clang-format's balanced fill with the operator at the end, as the style decides.
`OneOperandPerLine` therefore only has an effect together with `KeepAuthorBreaks: true`.
It is applied after the last clang-format round, so it needs the original text: the command line does this by itself.
`--server` takes the original text as an optional fifth number on the `F` header (`F <nameLen> <textLen> <first> <last> <origLen>`, `origLen` more bytes follow the text); without it the server cannot keep breaks.
Range runs (`--lines`) do not restore breaks.
Older `key = value` files (`passes`, `expand_min_fields`, `matrix_size`) still work as they always did and print an upgrade hint: an empty `passes =` means no pass, a line without `=`, an unknown key or an unknown pass name only warns or is skipped, and an unreadable `.codeformat` found by searching is skipped.
Command-line options are read after the file and win.

With `--clang-format` the pair clang-format + codeformat repeats until nothing changes.
The passes produce text that clang-format would lay out again.
There are at most `MaxRounds` rounds (default 4), and only when one of these passes is on and the text changed.
The VS Code extension does the same, with `MaxRounds` and the original text for `KeepAuthorBreaks` taken from the same `.codeformat` through the server (`P` request).
`--clang-format-style=FILE` picks the `.clang-format` for that run.
`--report` runs each enabled pass on its own after clang-format.
It exits with code 2 when a file cannot be read or clang-format fails.
For each pass it prints the files, edits and distinct lines it would change.
Run it on a copy of the files to see how many lines the passes would change.

## Limits

- Heuristic brace and call detection without a parser or preprocessor (the same text is formatted whatever `#if` branch is active).
- Edits of different passes that would overlap are resolved by skipping the later one.
  A whole-file run repeats the passes (at most 4 times) until none is skipped; a range run applies it the next time.
- Range mode filters edits by line but still lexes the whole file.
  See [BENCHMARKS.md](BENCHMARKS.md).
