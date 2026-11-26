# Layout rules of the coding standard

[CodingStandard.h](../../../docs/style/CodingStandard.h) and [CodingStandard.cpp](../../../docs/style/CodingStandard.cpp) show the layout the project uses.
This folder holds the formatter configuration that produces it: [.clang-format](.clang-format) and [.codeformat](.codeformat).
The root `.clang-format` ([../.clang-format](../.clang-format)) is the older layout.
The files here differ from it in three options.

## clang-format options

| Option | Root file | This folder | Effect |
|---|---|---|---|
| `NamespaceIndentation` | `None` | `All` | everything inside a namespace is indented |
| `SeparateDefinitionBlocks` | default (`Leave`) | `Always` | one blank line between function definitions |
| `BreakBeforeBinaryOperators` | `None` | `NonAssignment` | long conditions break before `&&` and `\|\|` |

Both files share these settings:

- enums never on one line (`AllowShortEnumsOnASingleLine: false`)
- Allman braces
- 4 spaces
- 120 columns
- `Cpp11BracedListStyle: false`
- leading-comma constructor initializers
- pointers aligned left
- designated-initializer blocks and matrix rows kept by their trailing commas

`FixNamespaceComments` writes `}  // namespace x` with two spaces before the comment.

## Layout that needs codeformat

clang-format cannot produce these.
The [codeformat](../../CodeFormat/formatter/README.md) passes in [.codeformat](.codeformat) do.

| Pass | Layout | What clang-format does instead |
|---|---|---|
| `paren-own-line` | `(` on its own line for a multi-line call | puts `(` at the end of the name line |
| `trailing-comma` | a comma after the last element of a multi-line braced list | keeps an existing comma, never adds one |
| `brace-own-line` | `{` on its own line after `=` and after `return` when the list spans several lines; one-line lists stay | joins to `= {` and `return {` |
| `blank-between-blocks` | one blank line after the closing `}` of an `if`/`for`/`while`/`switch`/`try` block when another statement follows in the same scope (not before `else`, `case`, a closing brace or a preprocessor line) | keeps whatever blank lines exist |
| `expand-initializer` | a designated initializer with 3 or more fields, or a nested one, is always multi-line; an N x N list of plain values (`matrix_size = 4`) is written one row per line | keeps it on one line if it fits |

Golden tests: `layout_brace`, `layout_blank` and `layout_expand` in [../../CodeFormat/formatter/tests](../../CodeFormat/formatter/tests).
A rule for one operand per line in long conditions is not implemented.
clang-format fills lines instead.

## Running

```powershell
clang-format -i --style=file:tools/style/standard/.clang-format <file>
codeformat --config=tools/style/standard/.codeformat -i <file>   # without --config: the .codeformat at or above the current folder
```

`codeformat --clang-format` runs both in a loop until the text stops changing.
