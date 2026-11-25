# tools/style

`.clang-format` is the machine-readable half of the code style in `docs/style/README.md`.
It targets clang-format 19.1.5, which Visual Studio 2022 ships.
`codeformat` (settings in `.codeformat`, copied to the root by `sync.py`) adds what clang-format cannot do.
Run order: `clang-format`, then `codeformat`.
The layout of the coding standard (namespace indentation, blank lines between definitions) is in [standard/](standard/README.md).
These two files are the source of truth.
The copies sit at the repository root.
Run `python -I sync.py` to update them.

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
| `ColumnLimit: 120` | column limit |
| `PointerAlignment: Left`, `ReferenceAlignment: Pointer` | `T* p`, `T& r` |
| `AlignAfterOpenBracket: BlockIndent`, `BinPackArguments/Parameters: false`, `AllowAll*OnNextLine: false` | `name(` / one argument per line / `)`; codeformat pass `paren-own-line` then gives a call its `(` on its own line |
| `AlignOperands: DontAlign`, `BreakBeforeBinaryOperators: None` | a long chain ends each line with the operator and continues one tab in |
| `Cpp11BracedListStyle: false` | `{ 1, 2, 3 }` |
| `AllowShortEnumsOnASingleLine: false` | one enum value per line |
| `IncludeBlocks: Regroup`, `IncludeCategories`, `SortIncludes` | six include groups: own header, std, other `<>`, third party `""`, same folder `""`, project `""` (`tools/include_order.py` does the angle-to-quote part) |
| `ReflowComments: false`, `AlignTrailingComments: Leave` | comments are never touched |
| `IndentCaseLabels: false`, `AccessModifierOffset: -4`, `BreakTemplateDeclarations: Yes`, `BreakAfterAttributes: Never`, `RequiresClausePosition: OwnLine`, `IndentRequiresClause: true` | layout details of the project style |

clang-format cannot enforce these (some are left to the author on purpose):

- member prefix, function naming, field order, file header (checked in review)
- a long chain written one operand per line when it would fit on a line (clang-format fills the line)
- one element per line for a wrapped list of braced elements (`{ "a", 1 }, { "b", 2 }`)
- `{` of a multi-line requires expression on its own line
- `struct Tag {};` on one line (clang-format splits the brace)
- `{` / `}` on their own lines for a constructor with an initializer list and an empty body (clang-format joins them to `{}`)
- a wrapped template argument list as `name` / `<` / one argument per line / `>`
- `(` of a wrapped declaration: it stays on the name line (`paren-own-line` also moves it for declarations that end in `);`)
- trailing comma in multi-line braced lists (codeformat pass `trailing-comma`)

## Test

```powershell
python -I test_golden.py            # formats examples/*.cpp, compares to expected/*.cpp, dry-run --Werror on expected/
python -I test_golden.py --update   # regenerate expected/ after a deliberate config change; review the diff
```
