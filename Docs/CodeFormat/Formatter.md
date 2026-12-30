# codeformat

codeformat is a small, fast formatter for what `clang-format` cannot do.
It lexes C++ into structure-of-arrays tokens (kind, offset, length, line).
It annotates brackets once, lets each pass append edits, and applies all edits in one emit pass.
It serves the style rules in [Docs/Style/README.md](../Style/README.md), such as `(` placement and trailing commas.
The clang-format options are described in [Style options](README.md#style-options-of-this-repository).
How to use both tools in a project and in VS Code is in [README.md](README.md).

Contents: [passes](#passes-v1), [build](#build), [usage](#usage), [VS Code](#vs-code), [tests](#tests), [persistent server](#persistent-server---server), [adding a pass](#adding-a-pass), [the layout passes and `.codeformat`](#the-coding-standards-layout-passes-and-codeformat), [limits](#limits).

## Passes (v1)

These two passes are on by default.

- `paren-own-line`:
  long call layout: `name(` + arguments on the following lines + `)` first on its line becomes `name` / `(` on its own line at the indentation of `)` / arguments / `)`.
  Skipped for control keywords (`if`, `for`, `while`, ...) and when `(` is followed by a comment on its line.
  A definition with a body moves only with `ParenOwnLine: All`.
  It is a definition when a `{`, a `:` constructor initializer or an `= ...` other than `= 0`, `= default`, `= delete` comes after the `)` and its qualifiers.
  Qualifiers are `const`, `noexcept`, `override`, `final`, `volatile`, a `-> type` or a requires-clause.
  A declaration ending in `;`, `= 0;`, `= default;` or `= delete;` moves like `);`.
- `trailing-comma`:
  Adds `,` after the last element of a braced list or enum body whose `}` is on its own line; a trailing `// comment` stays after the comma.
  Skipped when a comma exists or the list is empty or on one line.
  Braces are classified by a heuristic (no parser): a function-like macro whose body ends in `}` can be mistaken for a list.

Both passes are idempotent, so a second run changes nothing.
They leave comments, strings, raw strings, character literals and preprocessor lines untouched, including `\` continuations.

## Build

```powershell
cd Tools\CodeFormat\Formatter
cmake --preset msvc ; cmake --build --preset msvc --config Release          # Build\MSVC\Release\CodeFormat.exe
cmake --preset clang-cl ; cmake --build --preset clang-cl --config Release  # Build\ClangCL\Release\CodeFormat.exe
```

## Usage

```text
CodeFormat [options] <files...>          one file: result on stdout; several: need -i or --check
CodeFormat [options] --stdin [--assume-filename=NAME]    text from stdin, result on stdout (editors)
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
CodeFormat.exe -i --clang-format src\a.cpp src\b.cpp                  # format files the project way
CodeFormat.exe --check --clang-format (git ls-files "*.cpp" "*.h")    # CI check: names the files that differ
Get-Content a.cpp | CodeFormat.exe --stdin --lines=40:60 --assume-filename=a.cpp   # on-type / range formatting
CodeFormat.exe --passes=trailing-comma -i a.cpp
```

### Order with clang-format

clang-format puts `(` back on the name's line, so it undoes `paren-own-line`.
The pipeline is therefore always **clang-format, then codeformat**, which `--clang-format` does in one call.
`--check --clang-format` compares the original with the result of that pipeline.
A file in its final form (`(` on its own line) therefore reports clean, although `clang-format --dry-run` alone would flag it.
`CodeFormat --check` without `--clang-format` only checks codeformat's own passes and is also clean on final-form files.
Do not run clang-format alone on files in final form.
Format-on-save with clang-format only would undo long call layout.
The VS Code extension runs both.

## VS Code

The extension in [Tools/CodeFormat/VSCode](../../Tools/CodeFormat/VSCode) runs both programs on save ([TOOLS.md](../TOOLS.md#the-vs-code-extension)).
The repository's tasks *prismlab: format active file*, *prismlab: format all (check)* and *prismlab: format all* run [Tools/Format.py](../../Tools/Format.py).
To format on demand in another project, add a task there that runs `CodeFormat -i --clang-format "${file}"` (`CodeFormat` on PATH, or its full path).

## Tests

```powershell
Build\MSVC\Release\CodeFormatTests.exe                      # golden in/out pairs, idempotence, truncated-input robustness
python -I Tests\TestCLI.py Build\MSVC\Release\CodeFormat.exe   # exit codes, stdin, --lines, -i, clang-format order
python -IB ..\..\Format.py --selftest                       # shared driver format/check results (no binary needed)
ctest --preset msvc                                          # golden tests and the benchmark on an empty file
```

Golden cases are `Tests/Golden/NAME.in.cpp` and `NAME.out.cpp`, with an optional `NAME.args` containing `passes a,b`, `lines A:B` and/or `column_limit N`.

## Persistent server (`--server`)

`CodeFormat --server` keeps documents between requests.
The protocol (bytes, header line then payload) is documented above `RunServer` in `Src/Main.cpp`.
It reads the `.codeformat` above the folder it is started in.
A header it cannot read is answered with `E` and ends the process.
`F` formats a whole text once.
`O` / `C` / `G` open a document, apply a byte-offset edit and return the edits for a line range.
Only the damaged tokens are re-lexed, and the file is not annotated.
A one-line edit in a 238 KB document takes about 27 us in process ([BENCHMARKS.md](BENCHMARKS.md)).

## Adding a pass

1. Write `void PassX(const SourceText&, const TokenTable&, const StructureQuery&, TokenRange, EditTable&, const FormatOptions&)` in `Src/Passes.cpp`.
   It only appends edits (`edits.Add(offset, removeBytes, line, text)`) and never changes text.
2. Declare it in `Src/CodeFormat.h`.
   Add a `bool x = true;` to `FormatOptions`.
   Add a row to `PASS_TABLE` in `Src/CodeFormat.cpp` with name, summary, member pointer and function.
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
  a one-line designated initializer with `ExpandInitializer: MinFields` (default 3; 0 expands every one) or more fields, or with a nested list, becomes one field per line with a trailing comma.
  An N x N list of plain values (`ExpandInitializer: MatrixSize`, default 4; below 2 there are no matrices) becomes one row per line; a list holding such a list expands too.
  `ExpandInitializer: NestedLists: true` also expands any list that has a braced list as an element; the inner lists stay on one line.
  With it, a list that is multi-line already but packs several `{ ... }` elements on one line is split so that every `{ ... }` has its own line, unless it holds a comment or a plain element.
  Lists with comments or template angle brackets are left alone.
- `wrapped-list`:
  a braced initializer list whose `{` and `}` are on different lines becomes `{` on its own line at the statement's indentation, one element per line one indent in with a trailing comma, and `}` plus its `;`, `,` or `)` on its own line.
  This covers lists after `=`, `return` and `T name{`, call arguments, member initializers and lists inside another list; a nested wrapped list is laid out in the next round.
  A list written on one line stays as it is, except where `expand-initializer` applies.
  Lists with a comment, a preprocessor line, a `;` or template angle brackets inside are left alone.
  Key `WrappedList`.
- `blank-between-blocks`:
  a blank line after the closing brace of an `if`/`for`/`while`/`switch`/`try` block when another statement follows in the same scope
- `move-anonymous-namespace`:
  a `namespace { ... }` inside a named namespace moves, with its leading comment lines, in front of the outermost named namespace.
  It is dedented to file scope; lines inside a raw string or block comment keep their blanks.
  The block stays when a preprocessor line lies between it and that namespace, a conditional crosses its braces, the file has `using namespace` inside a named namespace, or the block uses an unqualified name the file declares in a named namespace before it.
  Names declared only in headers are not seen; the compiler reports those.
  The lint step of [Tools/Check.py](../../Tools/Check.py) runs it in check mode and fails when more files need it than `max_allowed` in [Tools/LintRules.toml](../../Tools/LintRules.toml).
- `requires-brace-own-line`:
  The body of a multi-line requires-expression: `requires(const T& value) {` becomes `requires(const T& value)` / `{` at the same indentation.
  A body written on one line is expanded too: `{` and `}` on their own lines, one statement per line, the `;` after it kept.
  A body with a comment stays, and so does a requires-clause (after `)` or `>`).
  Key `RequiresBraceOwnLine`.
- `template-args-own-line`:
  A wrapped template argument list becomes `Name` / `<` / one argument per line / `>`, like a call, with `<` and `>` two indents in and the arguments three.
  Also `= Name<...>;` that clang-format broke after the `=`: the name joins the `=` line (`using Lookup = std::tuple`) and the arguments go one per line.
  The `<` moves only when the `>` is first on its line at the indentation of the `<` line, so a comparison that wraps is left alone.
  Key `TemplateArgsOwnLine`.
- `blank-line-groups`:
  A blank line after a multi-line statement that ends in `);`, `};` or `}();` (wrapped call, lambda definition, multi-line initializer) when another statement follows in the same block.
  Never removes a blank line, adds none before `}`, and skips class and namespace scope and type definitions.
  Key `BlankLineGroups: AroundMultiLineStatements`.
- `constructor-empty-body`:
  A constructor with an initializer list and an empty body: two or more initializers give `{` and `}` on lines of their own at the constructor's indentation, exactly one gives ` {}` on the initializer's line.
  A body with anything inside (a comment too) stays.
  Key `ConstructorEmptyBody`.
- `token-paste-spaces`:
  Exactly one space on each side of `##` in a preprocessor line (not in strings, character literals or comments, not in `#include`;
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
  A statement whose trailing `//` comment makes it longer than `ColumnLimit` (default 120, with `TabWidth` default 4 for measuring): the comment moves to its own line above the statement and a wrapped statement joins back onto one line when it fits.
  Not for `/* */` comments, comments inside the statement, or a statement that is too long even without the comment.
  Statements with braces are skipped too, except a braced list of plain values such as `{ 0.0f, 1.0f }` (no nested list, no designator): it joins and the comment moves above.
  On the body of a braceless `if` / `else` / `for` / `while` the comment stays trailing, because above the body it would cut the head from its body.
  The full pipeline never meets that case: clang-format's `InsertBraces` has already added the braces, and the comment moves above the statement inside them.
  Key `TrailingCommentAbove`.
- `assignment-rhs-own-line`:
  A right-hand side that wraps at an operator (`+`, `&&`, `?`, ...) starts on the line after `=`, one indent in.
  A call, list or lambda that opens on the `=` line stays.
  Key `AssignmentRhsOwnLine`.

Each file uses the nearest `.codeformat` at or above its own folder, or the one given with `--config=FILE`.
`--stdin` looks above `--assume-filename`, and `--server` above the folder it is started in.
`--no-config` ignores it.

How the file is read:

- It is a small YAML subset: `#` comments, `Key: scalar`, one nested key level, and flow lists.
- The rules are written one per key beside `.clang-format`; see the [template .codeformat](../../Tools/CodeFormat/Templates/.codeformat).
- A key the file leaves out keeps its default: `ParenOwnLine` and `TrailingComma` stay on, every other pass stays off.
  In a legacy `key = value` file it is the other way round: a pass missing from `passes =` is off.
- The reader is strict:
  an unknown key, a repeated key, a bad value or a tab in the indentation stops the run with exit code 2 and the line number.
  A UTF-8 byte order mark at the start is ignored.
- `ClangFormat` and `Version` are checked but not used: clang-format finds its `.clang-format` the usual way (or `--clang-format-style=FILE`).

Keys with their own rules:

- `ParenOwnLine` is `Calls`, `CallsAndDeclarations`, `All`, or `Off`.
  `Calls` moves `(` only for calls: a wrapped declaration keeps `Name(`, unless one of its parameters itself spans lines (a lambda default argument), then it is laid out like a call.
  `CallsAndDeclarations` moves `(` for both calls and declarations.
  `All` moves it also for definitions, which are functions with a body, and for `static_assert`; PrismLab uses this mode.
- `ParenOwnLineMinArguments: 5` limits every mode to lists with at least that many top-level arguments or parameters that span lines AND are past `ColumnLimit`.
  Joined onto the `Name(` line (with the rest of the `)` line, trailing comments left out) they would not fit; shorter lists, and lists the author broke that would fit, keep their layout.
  A list with a comment inside never fits.
  Template argument commas do not count.
  Absent or 0: every wrapped list qualifies.
- `ExpandInitializer` holds `MinFields` and `MatrixSize`; giving either switches the pass on.
  `Enabled: false` in that section switches it off whichever line comes first.
- `ColumnLimit` (default 120) and `TabWidth` (default 4) measure lines for `TrailingCommentAbove` and for `ParenOwnLineMinArguments`.
- `Exclude: [ "ThirdParty", "build" ]` lists path segments.
  A file whose path below the `.codeformat` folder contains one of them as whole segments (a `A/B` entry must match as a run) is never changed.
  This holds from the command line (`-i`, `--check`, `--stdin` with `--assume-filename`) and from `--server` (the text comes back unchanged, range requests give no edits).
  One entry may be written without brackets.

### FinalLayout

With `FinalLayout: true` the pipeline ends with one more step, after clang-format, the passes and `KeepAuthorBreaks`.
It gives each construct that spans several lines one fixed layout:

- **Calls:** the name, `(`, one argument per line, `)`; a single `{ }` argument is laid out the same way.
- **Braced lists:** `{`, one element per line with a trailing comma, `}`. Rows with several plain values keep their rows.
- **Field values:** the value of `.m_Name =` stays on that line when it fits `ColumnLimit`.
- **Conditions:** when one `&&` or `||` ends a line, every one on that bracket level does.
- **Ternaries:** `?` and `:` lead their lines in the same column; in a chain, only every `:` does.
- **Comments:** a `//` comment that opens a block stands level with the code below it.

A construct on one line stays on one line.
The step changes only whitespace and adds trailing commas.
It runs on whole files only, not on `--lines` ranges.

### KeepAuthorBreaks and OneOperandPerLine

clang-format joins or moves line breaks the author chose.
With `KeepAuthorBreaks: true` the pipeline notes, in the original text, each construct laid out line by line and puts those breaks back after clang-format and the passes have run:

- an operator chain broken after the operator, with one operand or several per line.
  The operators are those of `OneOperandPerLine`, for example `[ "&&", "||", "+" ]`, and always the `|` of a ranges pipeline.
  Every break at the end of a line is kept, a single one too; the operators inside a line stay joined.
- a method chain with one `.Call()` / `->Call()` per line.
- a ternary with one arm per line (every `:` at the end of its line, or every `:` at the start of one).
- a braced list of plain values written over several lines (no nested braces, brackets or comments).
  The author's rows are kept, and so is a closing `}` on its own line or after the last value; continuation lines are one indent in.
- a lambda written on one line, which clang-format would expand.
  The author's spacing inside is kept, and so is the call around it when the lambda is the call's only argument, as in `std::views::filter([](int item) { ... })`.

Constructs are matched by their token sequence, never by line number.
Anything not recorded is never touched; a construct with a comment inside is not recorded; the same tokens laid out two different ways in one file are ignored.
A chain is restored only where the token before and after it match too, so the same tokens inside another statement stay as formatted.
A lambda written as a block counts as a second layout of the same tokens.
A chain the author did not write one operand per line gets clang-format's balanced fill with the operator at the end, as the style decides.
`OneOperandPerLine` therefore only has an effect together with `KeepAuthorBreaks: true`.
It is applied after the last clang-format round, so it needs the original text: the command line does this by itself.
`--server` takes the original text as an optional fifth number on the `F` header (`F <nameLen> <textLen> <first> <last> <origLen>`, `origLen` more bytes follow the text); without it the server cannot keep breaks.
Range runs (`--lines`) do not restore breaks.
Legacy `key = value` files (`passes`, `expand_min_fields`, `matrix_size`) are still read and print an upgrade hint.
In them an empty `passes =` means no pass, and a line without `=`, an unknown key or an unknown pass name only warns or is skipped.
An unreadable `.codeformat` found by searching is skipped.
Command-line options are read after the file and win.

With `--clang-format` the pair clang-format + codeformat repeats until nothing changes.
The passes produce text that clang-format would lay out again.
There are at most `MaxRounds` rounds (default 4), and only when one of these passes is on and the text changed.
The VS Code extension does the same, with `MaxRounds` and the original text for `KeepAuthorBreaks` taken from the same `.codeformat` through the server (`P` request).
`--clang-format-style=FILE` picks the `.clang-format` for that run.
`--report` runs each enabled pass on its own after clang-format.
It exits with code 2 when a file cannot be read or clang-format fails.
For each pass it prints the files, edits and distinct lines it would change.

## Limits

- Heuristic brace and call detection without a parser or preprocessor (the same text is formatted whatever `#if` branch is active).
- Edits of different passes that would overlap are resolved by skipping the later one.
  A whole-file run repeats the passes (at most 4 times) until none is skipped; a range run applies it the next time.
- Range mode filters edits by line but still lexes the whole file.
  See [BENCHMARKS.md](BENCHMARKS.md).
