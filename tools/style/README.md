# tools/style

`.clang-format` is the machine-readable half of the code style in `docs/style/README.md`.
It targets clang-format 19.1.5, which Visual Studio 2022 ships.
`codeformat` (`tools/codeformat`) adds what clang-format cannot do.
Run order: `clang-format`, then `codeformat`.
The layout of the coding standard (namespace indentation, blank lines between definitions) is in [standard/](standard/README.md).
This file is the source of truth.
The copy sits at the repository root.
Run `python -I sync.py` to update it.

## Options

| Option | Effect |
|---|---|
| `IndentWidth: 4`, `UseTab: Never`, `ContinuationIndentWidth: 4` | indentation |
| `BreakBeforeBraces: Custom` + `BraceWrapping` (incl. `BeforeLambdaBody`), `InsertBraces: true` | Allman braces, always braces |
| `AlignConsecutive*: None`, `AlignArrayOfStructures: None` | fields not column-aligned |
| `BreakConstructorInitializers: BeforeComma`, `PackConstructorInitializers: Never` | leading-comma initializers |
| `AllowShort*OnASingleLine: None/Never/false` | short functions (both allowed; clang-format cannot keep existing one-liners, so none) |
| `ColumnLimit: 120` | column limit |
| `PointerAlignment: Left`, `ReferenceAlignment: Pointer` | `T* p`, `T& r` |
| `AlignAfterOpenBracket: BlockIndent`, `BinPackArguments/Parameters: false`, `AllowAll*OnNextLine: false` | interim layout (`(` stays on the name line; codeformat pass `paren-own-line` gives the preferred one) |
| `Cpp11BracedListStyle: false` | `{ 1, 2, 3 }` |
| `AllowShortEnumsOnASingleLine: false` | one enum value per line |
| `IncludeBlocks: Regroup`, `IncludeCategories`, `SortIncludes` | six include groups: own header, std, other `<>`, third party `""`, same folder `""`, project `""` (`tools/include_order.py` does the angle-to-quote part) |
| `ReflowComments: false`, `AlignTrailingComments: Leave` | comments are never touched |
| `FixNamespaceComments`, `NamespaceIndentation: None`, `IndentCaseLabels`, `AccessModifierOffset: -4`, `BreakTemplateDeclarations: Yes`, `BreakAfterAttributes: Never`, `RequiresClausePosition: OwnLine` | layout details of the project style |

clang-format cannot enforce these:

- member prefix
- function naming
- ListSpan
- short designated initializers
- field order
- file header (checked in review, later by codeformat)
- trailing comma in multi-line braced lists (codeformat pass `trailing-comma`)

## Test

```powershell
python -I test_golden.py            # formats examples/*.cpp, compares to expected/*.cpp, dry-run --Werror on expected/
python -I test_golden.py --update   # regenerate expected/ after a deliberate config change; review the diff
```
