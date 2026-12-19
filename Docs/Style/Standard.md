# Layout rules of the coding standard

This page is for anyone who wants to know which formatter options produce the layout of the coding standard, and which layout needs `codeformat` because clang-format cannot do it.
The rules themselves are in [README.md](README.md).

[CodingStandard.h](CodingStandard.h) and [CodingStandard.cpp](CodingStandard.cpp) show the layout this configuration produces.
The folder `Tools/Style/Standard` holds the formatter configuration that produces it: [.clang-format](../../Tools/Style/Standard/.clang-format) and [.codeformat](../../Tools/Style/Standard/.codeformat).
The root `.clang-format` (a copy of [Tools/Style/.clang-format](../../Tools/Style/.clang-format)) is the current layout; `Tools/Style/Standard` holds the older one, indented with spaces.
The files there differ from the root ones in many options; some are listed below.

## clang-format options

| Option | Root file | `Tools/Style/Standard` | Effect |
|---|---|---|---|
| `SeparateDefinitionBlocks` | default (`Leave`) | `Always` | one blank line between function definitions |
| `BreakBeforeBinaryOperators` | `None` | `NonAssignment` | long conditions break before `&&` and `\|\|` |

The root configuration uses a 128-column limit; `Tools/Style/Standard` uses 120 columns.

Both files share these settings:

- enums never on one line (`AllowShortEnumsOnASingleLine: false`)
- Allman braces
- `Cpp11BracedListStyle: false`
- leading-comma constructor initializers
- pointers aligned left
- designated-initializer blocks and matrix rows kept by their trailing commas

In `Tools/Style/Standard`, `FixNamespaceComments` is on and writes `}  // namespace x` with two spaces before the comment; the root file turns it off.

## Layout that needs codeformat

clang-format cannot produce these.
The [codeformat](../CodeFormat/Formatter.md) keys in [.codeformat](../../Tools/Style/Standard/.codeformat) switch on the passes that do.

| Key | Layout | What clang-format does instead |
|---|---|---|
| `ParenOwnLine: CallsAndDeclarations` | `(` on its own line for a multi-line call | puts `(` at the end of the name line |
| `TrailingComma: true` | a comma after the last element of a multi-line braced list | keeps an existing comma, never adds one |
| `BraceOwnLine: true` | `{` on its own line after `=` and after `return` when the list spans several lines; one-line lists stay | joins to `= {` and `return {` |
| `BlankBetweenBlocks: true` | one blank line after the closing `}` of an `if`/`for`/`while`/`switch`/`try` block when another statement follows in the same scope (not before `else`, `case`, a closing brace or a preprocessor line) | keeps whatever blank lines exist |
| `ExpandInitializer` (`MinFields: 3`, `MatrixSize: 4`) | a designated initializer with 3 or more fields, or a nested one, is always multi-line; an N x N list of plain values (`MatrixSize`) is written one row per line | keeps it on one line if it fits |

Golden tests: `layout_brace`, `layout_blank` and `layout_expand` in [Tools/CodeFormat/Formatter/Tests](../../Tools/CodeFormat/Formatter/Tests).
This configuration does not enable the `OneOperandPerLine` and `KeepAuthorBreaks` options.

## Running

```powershell
clang-format -i --style=file:Tools/Style/Standard/.clang-format <file>
codeformat --config=Tools/Style/Standard/.codeformat -i <file>   # without --config: the .codeformat at or above each source file
```

`codeformat --clang-format` runs both in a loop until the text stops changing.
