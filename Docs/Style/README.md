# Code style

[CodingStandard.h](CodingStandard.h) and [CodingStandard.cpp](CodingStandard.cpp) state every rule of PrismLab's C++ style with examples.
Below is the short form, with what enforces each rule.

Related pages:
[the style options](../CodeFormat/README.md#style-options-of-this-repository) (the formatter configuration, layout rules and options in detail), [Metagen](../Metagen/README.md) (reflection tags), [CodeFormat](../CodeFormat/README.md).

## The rules

- **indentation:** tabs of width 4 ([.editorconfig](../../.editorconfig) tells GitHub the width)
  Enforced by: [.clang-format](../../.clang-format), `.editorconfig`.
- **braces:** Allman everywhere
  Enforced by: `.clang-format`.
- **members:**
  DOD first: data is public structs, behaviour is free functions; members use `m_PascalCase` (`m_Base`, `m_Capacity`), descriptor structs included (`.m_Width = 2048`); vector and colour components keep their plain names (`x`, `y`, `z`, `w`, `r`, `g`, `b`, `a`)
  Enforced by: review.
- **functions:**
  `PascalCase` functions, `camelCase` parameters and locals (`u32 AddNode(NodeTable& nodes, u32 kindIndex)`); free functions where they read cleanly, namespaces where they group
  Enforced by: review.
- **constants, enums:**
  `UPPER_SNAKE` constants and enum values; `enum class` with an explicit underlying type, one value per line, trailing comma
  Enforced by: review, `.clang-format` (layout).
- **struct fields:**
  not column-aligned; an aligned block stays only between `// clang-format off` and `// clang-format on`
  Enforced by: `.clang-format` (it removes the alignment).
- **constructor init lists:**
  leading commas (`: m_Begin(first)` / `, m_End(last)`); avoid constructors in DOD code unless needed; prefer deterministic free functions over member helpers
  Enforced by: `.clang-format` `BreakConstructorInitializers: BeforeComma`.
- **short functions:**
  only an empty body shares its line; getters only when they contain logic worth containing
  Enforced by: `.clang-format`.
- **`ListSpan<T>`:** a read-only span that also takes a braced list, for by-value parameters ([Source/Core/ListSpan.h](../../Source/Core/ListSpan.h))
  Enforced by: nothing.
- **column limit:** 128
  Enforced by: `.clang-format`.
- **pointers:** `T* p`, `T& r`
  Enforced by: `.clang-format`.
- **long designated initializers:**
  a wrapped call is the function name, then `(` on its own line, one argument per line, and `)` on its own line (codeformat pass `paren-own-line`).
  The parameters of a wrapped declaration and of a wrapped function definition have the same layout.
  The `AlignAfterOpenBracket: BlockIndent` layout and the named-descriptor variant are also allowed
  Enforced by: clang-format, codeformat for the `(` placement.
- **hover:**
  the struct type of an anonymous `{ ... }` argument is visible through clangd hover and parameter-name inlay hints; the Code Formatter extension adds a type inlay hint before `{`
  Enforced by: extension.
- **short designated initializers:** one line or block both allowed
  Enforced by: nothing.
- **braces spacing:** spaces inside braces: `{ 1, 2, 3 }` (`Cpp11BracedListStyle: false`, clang-format 19.1.5)
  Enforced by: `.clang-format`.
- **reflection tags:**
  comment lines `//[[meta::struct[...]]]`, `//[[meta::enum[...]]]`, `//[[meta::property[.Name = value, ...]]]` above the declaration; one property per line unless the combined line stays short; designators are fields of `meta::Struct` / `meta::Enum` / `meta::Property`, type-checked by the generated code; the macro form keeps working
  Enforced by: metagen ([Docs/Metagen/README.md](../Metagen/README.md)), Code Formatter extension colouring.
- **field order:**
  completion in declaration order offering only later fields, plus safe reorder on save, plus a command that updates every initializer when a struct's declaration order changes
  Enforced by: Code Formatter extension (and its `reorder-initializers` command line).
- **file header:**
  the first line is the file's path from the repository root (`// Source/Core/Hash.h`; `#` in Python, TOML and CMake); a one-line summary may follow
  Enforced by: lint rules `path_header_slashes` and `path_header_hash` ([Tools/LintRules.toml](../../Tools/LintRules.toml)).

Layout produced by the project [Tools/CodeFormat](../../Tools/CodeFormat) ([.codeformat](../../.codeformat)) and `.clang-format`:

```cpp
Texture shadowMap = CreateTexture
(
	device,
	{
		.m_DebugName = "ShadowMap",
		.m_Width = 2048,
		.m_IsRenderTarget = true,
	}
);
Buffer b = CreateBuffer(device, { .m_DebugName = "V", .m_Data = { 1, 2, 3 } });
```
