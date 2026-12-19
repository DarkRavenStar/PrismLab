# Style setup: clang-format and codeformat options

This page is for anyone who changes the formatter configuration or wants to know what each option does.
Summary: `Tools/Style` holds the source of truth for `.clang-format` and `.codeformat`; `python -I Tools/Style/sync.py` copies them to the repository root; run order is `clang-format`, then `codeformat`.

Contents: [options](#options), [what codeformat adds](#what-codeformat-adds), [what nothing enforces](#what-nothing-enforces), [test](#test).

`Tools/Style/.clang-format` is the machine-readable half of the code style in `Docs/Style/README.md`.
It targets clang-format 19.1.5.
`codeformat` (settings in `.codeformat`, a YAML file that reads like `.clang-format`; copied to the root by `sync.py`) adds what clang-format cannot do.
Its keys are listed in the [formatter README](../CodeFormat/Formatter.md).
Run order: `clang-format`, then `codeformat`.
The older layout of the coding standard (namespace indentation, blank lines between definitions) is in [Standard.md](Standard.md).
These two files are the source of truth.
The copies sit at the repository root.
Run `python -I Tools/Style/sync.py` to update them.

## Options

| Option | Effect |
|---|---|
| `UseTab: ForContinuationAndIndentation`, `IndentWidth: 4`, `TabWidth: 4` | tabs of width 4, a wrapped line continues one tab in |
| `LineEnding: LF`, `InsertNewlineAtEOF` | LF endings, final newline (`.gitattributes` and `.editorconfig` agree) |
| `BreakBeforeBraces: Custom` + `BraceWrapping` (incl. `AfterExternBlock`, `BeforeLambdaBody`), `InsertBraces: true` | Allman braces, always braces, `extern "C"` too |
| `IndentExternBlock: Indent`, `NamespaceIndentation: All`, `FixNamespaceComments: false` | contents of `extern "C"` and of namespaces are indented, no closing comment |
| `AllowShortFunctionsOnASingleLine: Empty`, `SplitEmptyFunction/Record: false` | an empty body is `{}`, a non-empty body is never on one line |
| `AlignConsecutive*: None`, `AlignArrayOfStructures: None` | fields not column-aligned |
| `BreakConstructorInitializers: BeforeComma`, `PackConstructorInitializers: Never` | leading-comma initializers |
| `ColumnLimit: 128` | column limit |
| `QualifierAlignment: Custom`, `QualifierOrder` | `friend inline static constexpr const volatile restrict`, then the type: `static constexpr const T` |
| `AllowShortCaseLabelsOnASingleLine: true` | `case X: return y;` stays on one line |
| `PointerAlignment: Left`, `ReferenceAlignment: Pointer` | `T* p`, `T& r` |
| `AlignAfterOpenBracket: BlockIndent`, `BinPackArguments/Parameters: false`, `AllowAll*OnNextLine: false` | `name(` / one argument per line / `)`; codeformat pass `paren-own-line` can then put the `(` on its own line |
| `AlignOperands: DontAlign`, `BreakBeforeBinaryOperators: None` | a long chain ends each line with the operator and continues one tab in |
| `Cpp11BracedListStyle: false` | `{ 1, 2, 3 }` |
| `AllowShortEnumsOnASingleLine: false` | one enum value per line |
| `IncludeBlocks: Regroup`, `IncludeCategories`, `SortIncludes` | six include groups: own header, std, other `<>`, third party `""`, same folder `""`, project `""` (`Tools/include_order.py` does the angle-to-quote part) |
| `ReflowComments: false`, `AlignTrailingComments: Leave` | comments are never touched |
| `IndentCaseLabels: false`, `AccessModifierOffset: -4`, `BreakTemplateDeclarations: Yes`, `BreakAfterAttributes: Never`, `RequiresClausePosition: OwnLine`, `IndentRequiresClause: true` | layout details of the project style |

## What codeformat adds

clang-format cannot do these; codeformat does, as set in `.codeformat`.
Each key is explained in the [formatter documentation](../CodeFormat/Formatter.md).

| Key | Layout |
|---|---|
| `ParenOwnLine`, `ParenOwnLineMinArguments: 0` | `(` on its own line for a multi-line call, declaration or macro |
| `TrailingComma` | a comma after the last element of a multi-line braced list |
| `BraceOwnLine` | `{` of a multi-line initializer after `=` or `return` on its own line |
| `WrappedList` | a braced initializer list that spans several lines is laid out as `{` on its own line, one element per line with a trailing comma, and `}` on its own line |
| `ExpandInitializer` | a one-line designated initializer with three or more fields, a one-line list that holds a braced list and a 4 x 4 matrix are expanded |
| `RequiresBraceOwnLine` | the braces of a requires-expression on their own lines |
| `ConstructorEmptyBody` | an empty constructor body after two or more initializers is `{` / `}` on own lines; after one initializer ` {}` |
| `TemplateArgsOwnLine` | a wrapped template argument list is `name` / `<` / one argument per line / `>` |
| `KeepAuthorBreaks`, `OneOperandPerLine` | the line breaks the author chose in chains, ternaries, method chains, one-line lambdas and plain-value lists are kept (whole-file runs only) |
| `TokenPasteSpaces` | one space on each side of `##` |
| `TrailingCommentAbove` | a trailing comment that makes a line longer than 128 columns moves above its statement |
| `BlankLineGroups`, `BlankBetweenBlocks` | a blank line after a multi-line statement and after an `if` / `for` / `while` / `switch` / `try` block when another statement follows |
| `BlankAfterFileHeader` | a blank line between the header comment at the top of a header and `#pragma once` |
| `BlankBetweenMetaProperties` | a blank line between two `META_PROPERTY(...)` + member pairs |
| `BlankBetweenDeclarations` | a blank line between adjacent function declarations in a header |
| `BlankBeforeFinalReturn` | a blank line above the `return` that ends a block of two or more statements |
| `BlankBeforeBlocks` | a blank line above an `if` / `for` / `while` / `switch` / `try` / `do` that follows a statement in the same block |

## What nothing enforces

Neither tool enforces these (some are left to the author on purpose):

- member prefix, function naming, field order, file header (checked in review)
- `struct Tag {};` on one line (clang-format splits the brace)
- where a wrapped right-hand side starts (`AssignmentRhsOwnLine: false`)

## Test

```powershell
python -I Tools/Style/test_golden.py            # formats Tools/Style/Examples/*.cpp, compares to Tools/Style/Expected/*.cpp, dry-run --Werror on Expected/
python -I Tools/Style/test_golden.py --update   # regenerate Expected/ after a deliberate config change; review the diff
```
