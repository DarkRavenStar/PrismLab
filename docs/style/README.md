# Code style

[CodingStandard.h](CodingStandard.h) and [CodingStandard.cpp](CodingStandard.cpp) state every rule with examples.
This page summarises the rules and says what enforces each.

| Item | Rule | Enforced by |
|---|---|---|
| indentation | 4 spaces: GitHub shows tabs 8 wide unless `.editorconfig` says otherwise, spaces look the same in every viewer | `.clang-format`, `.editorconfig` |
| braces | Allman everywhere | `.clang-format` |
| members | DOD first: data is public structs, behaviour is free functions; members use `m_PascalCase` (`m_Base`, `m_Capacity`), descriptor structs included (`.m_Width = 2048`); plain names allowed where the author prefers; tools must work with any naming | review |
| entity store names | one verb per structural meaning: `CreateEntity` and `DestroyEntity` for entities (never `Delete`, `Despawn`, `Erase`), `PutSingleton` creates or replaces a singleton, `Add` asserts absent and `Set` asserts present, internal untyped calls end in `Raw`, immediate engine-internal twins end in `Now`, `Run` is only the whole frame, a query pass is a `Pass`; the generated row groups are `row.Read.X`, `row.Write.X`, `row.OptRead.X`, `row.OptWrite.X`, `row.OptHas.X`, `row.Add.X()`, `row.Remove.X()`, `row.Destroy.Self()` (`[naming.entities.verb]` and the three rules after it) | review |
| functions | `PascalCase` functions, `camelCase` parameters and locals (`u32 AddNode(NodeTable& nodes, u32 kindIndex)`); free functions where they read cleanly, namespaces where they group | review |
| constants, enums | `UPPER_SNAKE` constants and enum values; `enum class` with an explicit underlying type, one value per line, trailing comma | review, `.clang-format` (layout) |
| struct fields | not column-aligned by default; aligned allowed when the author wants it | `.clang-format` leaves alignment alone |
| constructor init lists | leading commas (`: m_Begin(first)` / `, m_End(last)`); avoid constructors in DOD code unless needed; prefer deterministic free functions over member helpers | `.clang-format` `BreakConstructorInitializers: BeforeComma` |
| short functions | one-liners and blocks both allowed; getters only when they contain logic worth containing | not enforced |
| `ListSpan<T>` | available in `Engine/Core` | - |
| column limit | 120 | `.clang-format` |
| pointers | `T* p`, `T& r` | `.clang-format` |
| long designated initializers | a wrapped call is the function name, `(`, one argument per line, `)` on its own line; with five or more arguments `(` goes on its own line too (codeformat pass `paren-own-line`; clangd semantic highlighting colours the call even with `(` on the next line); the `AlignAfterOpenBracket: BlockIndent` layout, aligned `=` and named-descriptor variants are also allowed | clang-format, codeformat for the `(` placement |
| hover | the struct type of an anonymous `{ ... }` argument is visible through clangd hover and parameter-name inlay hints; the Code Formatter extension adds a type inlay hint before `{` | VS Code settings, extension |
| short designated initializers | one line or block both allowed | - |
| braces spacing | spaces inside braces: `{ 1, 2, 3 }` (`Cpp11BracedListStyle: false`, clang-format 19.1.5) | `.clang-format` |
| reflection tags | comment lines `//[[meta::struct[...]]]`, `//[[meta::enum[...]]]`, `//[[meta::property[.Name = value, ...]]]` above the declaration; one property per line unless the combined line stays short; designators are fields of `meta::Struct` / `meta::Enum` / `meta::Property`, type-checked by the generated code; the macro form keeps working | metagen (`tools/metagen/README.md`), Code Formatter extension colouring |
| field order | completion in declaration order offering only later fields, plus safe reorder on save, plus a codemod that updates every initializer when a struct's declaration order changes | Code Formatter extension, codeformat, metagen index |
| file header | short: path and one-line summary; fully commented copies generated on demand | review |

Layout produced by the project `.clang-format` plus `AlignAfterOpenBracket: BlockIndent` and `Cpp11BracedListStyle: false`:

```cpp
Texture shadowMap = createTexture(
    device,
    {
        .debugName = "ShadowMap",
        .width = 2048,
        .renderTarget = true,
    }
);
Buffer b = createBuffer(device, { .debugName = "V", .data = { 1, 2, 3 } });
```
