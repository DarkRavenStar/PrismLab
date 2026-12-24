# metagen

metagen is the reflection and table code generator for `Source/Reflect`.
This page is for programmers who tag a header for reflection, add a `.meta` table, or change the tool itself.

metagen reads three inputs:

- `//[[meta::struct|enum|property[...]]]` comment tags in C++ headers
- `META_STRUCT` / `META_ENUM` / `META_PROPERTY` macro tags in C++ headers
- `@kind Name { ... }` records in `.meta` files

It writes one `<stem>.meta.cpp` per input plus `<target>.registry.meta.cpp`.
Why it looks like this: [HOW_IT_WORKS.md](HOW_IT_WORKS.md).
Speed: [BENCHMARKS.md](BENCHMARKS.md).

## Use it in a CMake project

This is the normal way.
`Source/Reflect` provides `metagen_target()` and builds metagen for the host in the same tree.

1. Add the tool call after the target:

   ```cmake
   add_executable(my_app main.cpp)
   metagen_target(my_app HEADERS Src/components.h Src/SceneTables.h TABLES data/nodes.meta)
   ```

2. Register the generated tables in your program:

   ```cpp
   #include <Reflect/Registry.h>
   REFLECT_DECLARE_MODULE(my_app);                 // void MetaRegister_my_app(reflect::Registry&)

   reflect::Registry registry = reflect::MakeRegistry();   // the application owns one and passes it down
   MetaRegister_my_app(registry);                   // again after a hot reload: same ids replace the old tables
   std::string errors;
   if (!reflect::FinalizeRegistry(registry, &errors)) { /* unresolved field types, size mismatches: one line each */ }
   ```

3. Tag your headers (next section).
   The tag grammar is declared in [Source/Reflect/MetaTags.h](../../Source/Reflect/MetaTags.h).

## Tag a header

Tags go on their own line above the declaration, and members are reflected by default.

```cpp
//[[meta::struct[.Inspect = true]]]
struct Light
{
    //[[meta::property[.Serialize = true]]]
    //[[meta::property[.DebugName = "Intensity"]]]
    float m_Intensity = 1.0f;
    //[[meta::property[.Serialize = true, .EditorOnly = true, .DebugName = "Radius"]]]
    float m_Radius = 2.0f;
    //[[meta::property[.Skip = true]]]
    void* m_UserData = nullptr;
};
```

The rules:

- **Where:**
  a `//[[` comment that is the first thing on its line and ends with `]]`.
  It sits directly above the declaration it tags (`meta::struct`, `meta::enum`) or above the member (`meta::property`).
  Other `//[[...]]` comments that do not start with `meta::` are ignored.
- **Items:** `.Name = value`, separated by commas that are outside strings and brackets.
  `meta::property` alone (no brackets) is allowed.
- **One property per line:** several `meta::property` lines above one member add up.
  The style is one property per line unless the combined line stays short.
  The macro form still errors on two `META_PROPERTY` in a row.
- **Type check:** the designators are fields of the structs `meta::Struct`, `meta::Enum` and `meta::Property` in [MetaTags.h](../../Source/Reflect/MetaTags.h).
  The generated file assigns each designator to a `meta::<Type>` object inside a `static_assert`.
  An unknown name or a wrong value type is therefore a compile error there; the order the designators are written in does not matter.
  To allow a new designator, add a field to the struct. metagen needs no change.
- **In the type tables:**
  each designator becomes a `reflect::Attribute` (key `Serialize`, value `true`; string values lose their quotes, and string literals side by side are one value).
  `Skip = true` drops the member, `Transient = true` keeps it out of serialisation, and `Type = "Vec4"` names an alias's real type.
  The macro flags for the same three are `skip`, `transient` and `type = Vec4`.
- **Errors:**
  an unknown tag (`meta::strukt`), an item that is not `.Name = value`, a `meta::property` outside a struct, at the end of one or before a function, a `meta::struct` or `meta::enum` inside a struct or function, and a tag without `]]` on its line.
  Each one is reported as `path:line:col`.
  The cases are in [Tests/Malformed](../../Tools/Metagen/Tests/Malformed) (`comment_*.h`).
- **Macro form:** `META_STRUCT(...)`, `META_ENUM(...)` and `META_PROPERTY(...)` keep working, also in the same file.
  Their arguments are free-form `key = value` items (`META_PROPERTY(skip)`, `(transient)`, `(type = Real)`) with no type check.
- **Per layer:**
  tag the struct and its members; nothing else is needed per type.
  The command line reads `min`, `max`, `tooltip` and `flags`; the editor's inspector reads `min`, `max`, `step` and `tooltip`; the serialisers and the inspector skip `Transient` members, and metagen drops `Skip` members.
  The other designators are stored for consumers; nothing reads them yet.
- **Editor help:**
  `codeformat --server` provides formatting and designated-initializer helpers for editors alongside `clangd`.

### Designators

Designators are stored as attributes.
`Skip`, `Transient` and `Type` also control reflection behaviour.

| Struct | Designators |
|---|---|
| `meta::Property` | `Skip`, `Transient`, `Serialize`, `EditorOnly`, `DebugName`, `Label`, `Tooltip`, `Type`, `Min`, `Max`, `Step`, `Widget` |
| `meta::Struct` | `Inspect`, `Hlsl`, `HlslName`, `HlslStructured`, `DebugName` |
| `meta::Enum` | `Flags`, `DebugName` |

### GPU constant buffers

`//[[meta::struct[.Hlsl = true, .HlslName = "LightData"]]]` makes metagen lay the members out as an HLSL constant buffer.
The layout rules:

- Members are 4-byte `f32` / `i32` / `u32`, `Vec2` / `Vec3` / `Vec4`, or `Mat4`.
- A vector never straddles a 16-byte row, and a matrix starts a row.
- A C array of 2 to 4 `f32` / `i32` / `u32` (`f32 m_Row[4]`) maps to the vector of that width (`float4`).
- Other arrays, `std::vector` and other member types are not supported yet and give an error.
- HLSL members keep the C++ member names (`m_Row0`); `HlslName` renames the struct.

What metagen produces:

- The HLSL text is stored as the type attribute `HlslSource` (`reflect::FindAttribute(type.m_Attributes, type.m_AttributeCount, "HlslSource")`).
  A consumer writes it into the shader build; nothing is per type.
- The generated file `static_assert`s every member offset and the total size (a multiple of 16) against that layout.
  A C++ struct that does not match fails to compile: add explicit padding members.
- `--hlsl-header <file>` writes every such struct of the target, sorted by C++ name, as one HLSL include, so a shader declares no GPU struct by hand.
  In CMake: `metagen_target(... HLSL_HEADER GpuStructs.generated.hlsli)`.

`.HlslStructured = true` marks an element of a StructuredBuffer instead of a constant buffer.
Members pack to 4 bytes with no 16-byte row rule, and the size is not rounded up (a 20-byte `DrawIndexedArguments`).

## Command line

```text
metagen --out-dir <dir> [options] <inputs...> [@response-file]
```

| Option | Meaning |
|---|---|
| `--out-dir <dir>` | Folder for the generated files (required). |
| `--target <name>` | Generated function `MetaRegister_<name>` (default: `Metagen`). |
| `--include-root <dir>` | Include inputs under `<dir>` by their relative path (default: absolute paths). |
| `--depfile <file>` | Makefile-style depfile for `<stamp>`. |
| `--stamp <file>` | Touched after every successful run (the CMake `OUTPUT`). |
| `--jobs <n>` | Worker threads (default: hardware threads). |
| `--no-cache` | Ignore and do not write `<out-dir>/<target>.metagen-cache`. |
| `--check` | Write nothing; exit 1 when an output is stale (for CI). |
| `--hlsl-header <file>` | Every `.Hlsl` struct of the inputs as one HLSL include (see "GPU constant buffers"). |
| `--list-outputs` | Print `<input><TAB><output file>` for every per-input output, then exit; nothing is read or written. metagen is the one place that chooses output names (a header whose stem another input shares is named by its include path). |
| `--expect-output <input> <file>` | Repeatable. A name the build system declared; a name metagen chooses differently is an error before anything is written. `Source/Reflect/Cmake/Metagen.cmake` must know the names while configuring, before this tool exists, so it passes them here. |
| `--time` | One line: files, cache hits, parsed, written, errors, milliseconds. |
| `-v`, `--verbose` | Print every written file. |
| `--version` | Print the tool version. |
| `-h`, `--help` | Print the usage. |

Exit codes: 0 ok, 1 stale outputs (`--check`), 2 errors.
Parse errors are `path:line:col: error: message` (clickable in VS Code).

## Build, test and benchmark by hand

The VS Code task `prismlab: build tools (metagen, lint, codeformat)` builds the tool into `Tools/bin`; the tests and the benchmark have no task.
Run these from a PowerShell terminal, in the `Tools/Metagen` folder of the repository:

```powershell
python -I ..\Toolchains.py run msvc -- cmake --preset msvc
python -I ..\Toolchains.py run msvc -- cmake --build --preset msvc
build\msvc\Release\metagen_tests.exe                             # golden, malformed, fuzz, driver (doctest: -ltc lists, -tc=<name> runs one)
$env:METAGEN_UPDATE_GOLDEN = "1"; build\msvc\Release\metagen_tests.exe   # rewrite golden files, then review the git diff
build\msvc\Release\metagen_bench.exe --synthetic build\bench 100 # 100 synthetic headers: cold/warm/touched/per file
```

In this repository's builds, `metagen_tests` and `engine_reflect_tests_table` run with `ctest` on every preset that runs tests (not the Android and OpenHarmony cross builds).

## Extend metagen

- **A new designator of an existing comment tag:**
  add a field to the matching `meta::` struct in `MetaTags.h`.
  Nothing else changes.
- **A new tag** needs these changes:
  - a branch in `HeaderParser::Run` ([Src/ParseHeader.cpp](../../Tools/Metagen/Src/ParseHeader.cpp))
  - a field in the model ([Src/Metagen.h](../../Tools/Metagen/Src/Metagen.h))
  - a case in both emitters ([Src/Emit.cpp](../../Tools/Metagen/Src/Emit.cpp))
  - a golden input in [Tests/Golden](../../Tools/Metagen/Tests/Golden)
  - a malformed case in [Tests/Malformed](../../Tools/Metagen/Tests/Malformed), whose first line is `// expect: <error text>`
- **A new `.meta` record kind** needs no tool change.
  A consumer reads generic records with `reflect::FindRecords(registry, "kind")`.
- **Bump `TOOL_VERSION`** in `Metagen.h` whenever the generated text changes for the same input.
  It is part of every cache key, and so is the hash of the sources that metagen was built from (`metagen --source-hash`), so a changed metagen generates its files again also when the version was forgotten (a file whose text stays the same is not written).

### Typed rows

Typed rows are available (metagen 1.8.0).

A `@schema <kind> { header: "...", row: ns::Row, key: [type, member, ...] }` record in the same `.meta` file turns every `@<kind>` record into a designated initializer of `ns::Row`.

- The result is a `const` array in the generated file, registered with `reflect::AddTypedRecords` and read with `reflect::FindTypedRecords<Row>`.
  No program parses the record text at start-up.
- Words that name an enumerator become `Enum::UPPERCASE_WORD`, so the C++ compiler rejects an unknown name.
- Field types (`string`, `enum`, `op`, `ops`, `sockets`, `names`) are listed in [Src/TypedRecords.cpp](../../Tools/Metagen/Src/TypedRecords.cpp).
- A key outside the schema, a repeated key or a value of the wrong shape is a metagen error at the record's line.
- Records of a kind without a schema stay generic string trees.
- Worked example: `Source/Material/Nodes/material_nodes.meta` and `Source/Material/NodeRecord.h`; golden `Tests/Golden/typed_nodes.meta`.

## Source files

| File | What |
|---|---|
| [Src/Lexer.cpp](../../Tools/Metagen/Src/Lexer.cpp) | tokenizer (comments skipped with memchr, raw strings, preprocessor lines as one token) |
| [Src/ParseHeader.cpp](../../Tools/Metagen/Src/ParseHeader.cpp) | tags, namespaces, struct bodies, enums, errors |
| [Src/ParseTable.cpp](../../Tools/Metagen/Src/ParseTable.cpp) | `.meta` records |
| [Src/TypedRecords.cpp](../../Tools/Metagen/Src/TypedRecords.cpp) | `@schema` validation and typed row tables |
| [Src/Emit.cpp](../../Tools/Metagen/Src/Emit.cpp) | table descriptors, records, registry |
| [Src/Driver.cpp](../../Tools/Metagen/Src/Driver.cpp) | cache, thread pool, write-if-changed, depfile, stamp |
| [Tests/TestMain.cpp](../../Tools/Metagen/Tests/TestMain.cpp) | golden, malformed, fuzz and driver tests |
| [Bench/Bench.cpp](../../Tools/Metagen/Bench/Bench.cpp) | tool timings against the time budgets |
