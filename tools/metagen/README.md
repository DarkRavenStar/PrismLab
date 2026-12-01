# metagen

Reflection and table codegen for `Engine/Reflect`.
It reads `//[[meta::struct|enum|property[...]]]` comment tags and `META_STRUCT` / `META_ENUM` / `META_PROPERTY` macro tags in C++ headers.
It also reads `@kind Name { ... }` records in `.meta` files.
It writes one `<stem>.meta.cpp` per input plus `<target>.registry.meta.cpp`.
Why it looks like this: [HOW_IT_WORKS.md](HOW_IT_WORKS.md). Speed: [BENCHMARKS.md](BENCHMARKS.md). Runtime variants: [RUNTIME_VARIANTS.md](RUNTIME_VARIANTS.md).

## Usage in a CMake project (the normal way)

```cmake
# Engine/Reflect provides metagen_target() and builds metagen for the host in the same tree.
add_executable(my_app main.cpp)
metagen_target(my_app HEADERS src/components.h src/SceneTables.h TABLES data/nodes.meta)   # VARIANT table|template optional
```

```cpp
#include <Reflect/Registry.h>
REFLECT_DECLARE_MODULE(my_app);                 // void MetaRegister_my_app(reflect::Registry&)

reflect::Registry registry = reflect::MakeRegistry();   // the application owns one and passes it down
MetaRegister_my_app(registry);                   // again after a hot reload: same ids replace the old tables
std::string errors;
if (!reflect::FinalizeRegistry(registry, &errors)) { /* unresolved field types, size mismatches: one line each */ }
```

Tagging a header: see [Engine/Reflect/MetaTags.h](../../Engine/Reflect/MetaTags.h).
Tags go on their own line above the declaration, and members are reflected by default.

## Comment tags (the project's form)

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

| Rule | Detail |
|---|---|
| Where | A `//[[` comment that is the first thing on its line, ending with `]]`; directly above the declaration it tags (`meta::struct`, `meta::enum`) or above the member (`meta::property`). Other `//[[...]]` comments (not starting with `meta::`) are ignored. |
| Items | `.Name = value`, separated by commas that are outside strings and brackets. `meta::property` alone (no brackets) is allowed. |
| One property per line | Several `meta::property` lines above one member add up (the style: one property per line unless the combined line stays short). The macro form still errors on two `META_PROPERTY` in a row. |
| Type check | The designators are fields of the structs `meta::Struct`, `meta::Enum`, `meta::Property` in [MetaTags.h](../../Engine/Reflect/MetaTags.h). The generated file assigns each designator to a `meta::<Type>` object inside a `static_assert`, so an unknown name or a wrong value type is a compile error there (the order the designators are written in does not matter). To allow a new designator, add a field to the struct; metagen needs no change. |
| In the type tables | Each designator becomes a `reflect::Attribute` (key `Serialize`, value `true`; string values lose their quotes). `Skip = true` drops the member, `Transient = true` keeps it out of serialisation, `Type = "Vec4"` names an alias's real type (the macro flags `skip`, `transient`, `type = Vec4`). |
| Errors | Unknown tag (`meta::strukt`), item that is not `.Name = value`, `meta::property` outside a struct or at the end of one or before a function, `meta::struct` / `meta::enum` inside a struct or function, a tag without `]]` on its line. All with `path:line:col`; cases in [tests/malformed](tests/malformed) (`comment_*.h`). |
| Macro form | `META_STRUCT(...)`, `META_ENUM(...)`, `META_PROPERTY(...)` keep working, also in the same file; free-form `key = value` arguments (`META_PROPERTY(skip)`, `(transient)`, `(type = Real)`), no type check. |
| Supported designators today | `meta::Property`: `Skip`, `Transient`, `Serialize`, `EditorOnly`, `DebugName`, `Label`, `Tooltip`, `Type`, `Min`, `Max`, `Step`, `Widget`. `meta::Struct`: `Inspect`, `Hlsl`, `HlslName`, `HlslStructured`, `DebugName. `meta::Enum`: `Flags`, `DebugName`. Every one reaches the type tables as a string attribute through the one generic path (`reflect::FindAttribute`); no type has special cases. |
| Layer-by-layer use (render settings, lights, camera, job desc, stats, documents) | Tag the struct and its members; the editor reads `Label`/`Min`/`Max`/`Step`/`Widget`, the serialiser honours `Skip`/`Transient`/`Serialize`. Nothing else is needed per type. |
| GPU constant buffers | `//[[meta::struct[.Hlsl = true, .HlslName = "LightData"]]]` makes metagen lay the members out as an HLSL constant buffer (4-byte `f32` / `i32` / `u32`, `Vec2` / `Vec3` / `Vec4`, `Mat4`; a vector never straddles a 16-byte row, a matrix starts a row) and store the HLSL text as the type attribute `HlslSource` (`reflect::FindAttribute(type, "HlslSource")`; `HlslName` renames the struct). The generated file `static_assert`s every member offset and the total size (a multiple of 16) against that layout, so a C++ struct that does not match fails to compile: add explicit padding members. A C array of 2 to 4 `f32` / `i32` / `u32` (`f32 m_Row[4]`) maps to the vector of that width (`float4`). Not supported yet, with an error: other arrays, `std::vector`, other member types. A consumer writes `HlslSource` into the shader build; nothing is per type. `--hlsl-header <file>` (CMake: `metagen_target(... HLSL_HEADER GpuStructs.hlsli)`) writes every such struct of the target, sorted by C++ name, as one HLSL include, so a shader declares no GPU struct by hand. `.HlslStructured = true` marks an element of a StructuredBuffer instead of a constant buffer: members pack to 4 bytes with no 16-byte row rule and the size is not rounded up (a 20-byte `DrawIndexedArguments`). HLSL members keep the C++ member names (`m_Row0`). |
| Editor | The Code Formatter extension colours the tag, completes the unused designators and shows their types ([README](../CodeFormat/vscode/README.md)). |

## Command line

```text
metagen --out-dir <dir> [options] <inputs...> [@response-file]
  --target <name>        generated function MetaRegister_<name> (default: metagen)
  --variant table|template
  --include-root <dir>   include inputs under <dir> by their relative path (default: absolute paths)
  --depfile <file>       Makefile-style depfile for <stamp>
  --stamp <file>         touched after every successful run (the CMake OUTPUT)
  --jobs <n>             worker threads (default: hardware threads)
  --no-cache             ignore and do not write <out-dir>/<target>.metagen-cache
  --check                write nothing; exit 1 when an output is stale (for CI)
  --hlsl-header <file>   every .Hlsl struct of the inputs as one HLSL include (the shaders `#include` it; see "GPU constant buffers")
  --list-outputs         print <input><TAB><output file> for every per-input output, then exit (nothing is read or written);
                         metagen is the one place that chooses output names (a header whose stem another input shares is named by its include path)
  --expect-output <input> <file>
                         (repeatable) a name the build system declared; a name metagen chooses differently is an error before anything is written
                         (Engine/Reflect/Cmake/Metagen.cmake must know the names while configuring, before this tool exists, so it passes them here)
  --time                 one line: files, cache hits, parsed, written, errors, milliseconds
  -v, --verbose          print every written file
```

Exit codes: 0 ok, 1 stale outputs (`--check`), 2 errors. Parse errors are `path:line:col: error: message` (clickable in VS Code).

## Build, test, benchmark by hand

There are no VS Code tasks for metagen in the `tools` folder yet.
Run these from a PowerShell terminal, in the `tools/metagen` folder of the repository:

```powershell
python -I ..\toolchains.py run msvc -- cmake --preset msvc
python -I ..\toolchains.py run msvc -- cmake --build --preset msvc
build\msvc\Release\metagen_tests.exe                             # golden, malformed, fuzz, driver (doctest: -ltc lists, -tc=<name> runs one)
$env:METAGEN_UPDATE_GOLDEN = "1"; build\msvc\Release\metagen_tests.exe   # rewrite golden files, then review the git diff
build\msvc\Release\metagen_bench.exe --synthetic build\bench 100 # 100 synthetic headers: cold/warm/touched/per file
```

To compare the runtime of the two variants, configure with `-DENGINE_REFLECT_BENCH=ON` and run `engine_reflect_bench_table` and `engine_reflect_bench_template`.
It is a timing run, so keep the machine otherwise idle.
Inside the engine and prismlab builds, `metagen_tests` and both `engine_reflect_tests_*` run with `ctest` on every matrix compiler.

## Make your own

- A new designator of an existing comment tag: a field in the matching `meta::` struct in `MetaTags.h`, nothing else.
- A new tag needs these changes:
  - a branch in `HeaderParser::Run` ([src/ParseHeader.cpp](src/ParseHeader.cpp))
  - a field in the model ([src/Metagen.h](src/Metagen.h))
  - a case in both emitters ([src/Emit.cpp](src/Emit.cpp))
  - a golden input in [tests/golden](tests/golden)
  - a malformed case in [tests/malformed](tests/malformed), whose first line is `// expect: <error text>`
- A new `.meta` record kind needs no tool change.
- **Typed rows (metagen 1.7.0):** a `@schema <kind> { header: "...", row: ns::Row, key: [type, member, ...] }` record in the same `.meta` file turns every `@<kind>` record into a designated initializer of `ns::Row` (a `const` array in the generated file, registered with `reflect::AddTypedRecords`, read with `reflect::FindTypedRecords<Row>`), so no program parses the record text at start-up.
  Words that name an enumerator become `Enum::UPPERCASE_WORD`: the C++ compiler rejects an unknown name.
  Field types (`string`, `enum`, `op`, `ops`, `sockets`, `names`) are listed in [src/TypedRecords.cpp](src/TypedRecords.cpp); a key outside the schema, a repeated key or a value of the wrong shape is a metagen error at the record's line.
  Records of a kind without a schema stay generic string trees. Worked example: `Source/Material/Nodes/material_nodes.meta` and `Source/Material/NodeRecord.h`; golden `tests/golden/typed_nodes.meta`.
  A consumer reads generic records with `reflect::FindRecords(registry, "kind")`.
- Bump `TOOL_VERSION` in `Metagen.h` whenever the generated text changes for the same input: it is part of every cache key.

## Files

| File | What |
|---|---|
| [src/Lexer.cpp](src/Lexer.cpp) | tokenizer (comments skipped with memchr, raw strings, preprocessor lines as one token) |
| [src/ParseHeader.cpp](src/ParseHeader.cpp) | tags, namespaces, struct bodies, enums, errors |
| [src/ParseTable.cpp](src/ParseTable.cpp) | `.meta` records |
| [src/TypedRecords.cpp](src/TypedRecords.cpp) | `@schema` validation and typed row tables |
| [src/Emit.cpp](src/Emit.cpp) | table and template variants, records, registry |
| [src/Driver.cpp](src/Driver.cpp) | cache, thread pool, write-if-changed, depfile, stamp |
| [tests/TestMain.cpp](tests/TestMain.cpp) | golden, malformed, fuzz and driver tests |
| [bench/Bench.cpp](bench/Bench.cpp) | tool timings against the time budgets |
