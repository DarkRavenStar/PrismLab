# Layout rules of the coding standard

[CodingStandard.h](../../../docs/style/CodingStandard.h) and [CodingStandard.cpp](../../../docs/style/CodingStandard.cpp) show the layout this configuration produces.
This folder holds the formatter configuration that produces it: [.clang-format](.clang-format) and [.codeformat](.codeformat).
The root `.clang-format` (a copy of [../.clang-format](../.clang-format)) is the current layout; this folder holds the older 4-space one.
The files here differ from it in many options; some are listed below.

## clang-format options

| Option | Root file | This folder | Effect |
|---|---|---|---|
| `SeparateDefinitionBlocks` | default (`Leave`) | `Always` | one blank line between function definitions |
| `BreakBeforeBinaryOperators` | `None` | `NonAssignment` | long conditions break before `&&` and `\|\|` |

Both files share these settings:

- enums never on one line (`AllowShortEnumsOnASingleLine: false`)
- Allman braces
- 120 columns
- `Cpp11BracedListStyle: false`
- leading-comma constructor initializers
- pointers aligned left
- designated-initializer blocks and matrix rows kept by their trailing commas

`FixNamespaceComments` writes `}  // namespace x` with two spaces before the comment.

## Layout that needs codeformat

clang-format cannot produce these.
The [codeformat](../../CodeFormat/formatter/README.md) keys in [.codeformat](.codeformat) switch on the passes that do.

| Key | Layout | What clang-format does instead |
|---|---|---|
| `ParenOwnLine: CallsAndDeclarations` | `(` on its own line for a multi-line call | puts `(` at the end of the name line |
| `TrailingComma: true` | a comma after the last element of a multi-line braced list | keeps an existing comma, never adds one |
| `BraceOwnLine: true` | `{` on its own line after `=` and after `return` when the list spans several lines; one-line lists stay | joins to `= {` and `return {` |
| `BlankBetweenBlocks: true` | one blank line after the closing `}` of an `if`/`for`/`while`/`switch`/`try` block when another statement follows in the same scope (not before `else`, `case`, a closing brace or a preprocessor line) | keeps whatever blank lines exist |
| `ExpandInitializer` (`MinFields: 3`, `MatrixSize: 4`) | a designated initializer with 3 or more fields, or a nested one, is always multi-line; an N x N list of plain values (`MatrixSize`) is written one row per line | keeps it on one line if it fits |

Golden tests: `layout_brace`, `layout_blank` and `layout_expand` in [../../CodeFormat/formatter/tests](../../CodeFormat/formatter/tests).
A rule for one operand per line in long conditions is not implemented.
clang-format fills lines instead.

## Running

```powershell
clang-format -i --style=file:tools/style/standard/.clang-format <file>
codeformat --config=tools/style/standard/.codeformat -i <file>   # without --config: the .codeformat at or above the current folder
```

`codeformat --clang-format` runs both in a loop until the text stops changing.
