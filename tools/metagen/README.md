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
| Supported designators today | `meta::Property`: `Skip`, `Transient`, `Serialize`, `EditorOnly`, `DebugName`, `Label`, `Tooltip`, `Type`, `Min`, `Max`, `Step`, `Widget`. `meta::Struct`: `Inspect`, `Hlsl`, `HlslName`, `HlslStructured`, `DebugName`, `CreationLintExempt` (entity store markers only, see "entity store markers"). `meta::Enum`: `Flags`, `DebugName`. Every one reaches the type tables as a string attribute through the one generic path (`reflect::FindAttribute`); no type has special cases. |
| Layer-by-layer use (render settings, lights, camera, job desc, stats, documents) | Tag the struct and its members; the editor reads `Label`/`Min`/`Max`/`Step`/`Widget`, the serialiser honours `Skip`/`Transient`/`Serialize`. Nothing else is needed per type. |
| GPU constant buffers | `//[[meta::struct[.Hlsl = true, .HlslName = "LightData"]]]` makes metagen lay the members out as an HLSL constant buffer (4-byte `f32` / `i32` / `u32`, `Vec2` / `Vec3` / `Vec4`, `Mat4`; a vector never straddles a 16-byte row, a matrix starts a row) and store the HLSL text as the type attribute `HlslSource` (`reflect::FindAttribute(type, "HlslSource")`; `HlslName` renames the struct). The generated file `static_assert`s every member offset and the total size (a multiple of 16) against that layout, so a C++ struct that does not match fails to compile: add explicit padding members. A C array of 2 to 4 `f32` / `i32` / `u32` (`f32 m_Row[4]`) maps to the vector of that width (`float4`). Not supported yet, with an error: other arrays, `std::vector`, other member types. A consumer writes `HlslSource` into the shader build; nothing is per type. `--hlsl-header <file>` (CMake: `metagen_target(... HLSL_HEADER GpuStructs.hlsli)`) writes every such struct of the target, sorted by C++ name, as one HLSL include, so a shader declares no GPU struct by hand. `.HlslStructured = true` marks an element of a StructuredBuffer instead of a constant buffer: members pack to 4 bytes with no 16-byte row rule and the size is not rounded up (a 20-byte `DrawIndexedArguments`). HLSL members keep the C++ member names (`m_Row0`). |
| Editor | The Code Formatter extension colours the tag, completes the unused designators and shows their types ([README](../CodeFormat/vscode/README.md)). |

## entity store markers (`ENTITIES_COMPONENT()`, `ENTITIES_TAG()`, `ENTITIES_SINGLETON()`)

An entity store type is marked by an empty macro on the line above it ([Engine/Entities/ComponentCategory.h](../../Engine/Entities/ComponentCategory.h)); metagen reads the word, the compiler sees nothing, and the struct stays an aggregate.

```cpp
ENTITIES_COMPONENT(.Inspect = true)          // the arguments are meta::Struct designators, type-checked like a comment tag
struct HealthComponent { f32 m_Value = 100.0f; };
ENTITIES_TAG()
struct FrozenTag { };
ENTITIES_SINGLETON()
struct FixedTimeSingleton { f32 m_Delta = 1.0f / 60.0f; };

#include <game/Components.category.inl>     // last line of the header
```

| Rule | Detail |
|---|---|
| Category | The marker sets `TypeDeclaration::m_EntityCategory` (`DATA`, `TAG`, `SINGLETON`). Components and tags get an entity store row in a `--components` run; singletons get no row. A marker without designators adds no reflection table; with designators the struct is also reflected. An `ENTITIES_SINGLETON()` without designators does not read its members at all, so it may hold pointers, `std::vector` and `const` members (`scene::RenderExtractSingleton`); a component or a singleton with designators is reflected and refuses them. |
| `<include path>.category.inl` | Every `HEADERS` input of a `--components` run gets `<out-dir>/category/<include path without extension>.category.inl` (empty without markers, so CMake knows the name): per marked type the `entities::COMPONENT_CATEGORY<T>` constant and a `static_assert` that `T` is an aggregate. The folder is a PUBLIC include folder of the target. A header with markers must include its file (metagen reports `#include <...category.inl>` missing with its line). Outside a `--components` run the marker only tags the struct for reflection (a build without the entity store: [Source/Scene/Transform.h](../../Source/Scene/Transform.h)). |
| Errors | `ENTITIES_TAG()` on a struct with members, `ENTITIES_COMPONENT()` on one without, a marker without parentheses, an item that is not `.Name = value`; cases in [tests/malformed](tests/malformed) (`entities_*.h`). A suffix that does not match the marker is a warning. |

### The creation lint (`--lint-components`)

`metagen --lint-components --marked <header>... [--creation-call <name>...] [--stamp <file>] <files...>` checks that marked types are created only as designated values handed to a creation call ([src/LintComponents.cpp](src/LintComponents.cpp); the rule and the findings: [Engine/Entities/README.md](../../Engine/Entities/README.md), "Creating components").
It parses the marked headers for the types, tokenizes each file, and follows namespaces and `using namespace` lines, so a test-local `ProbeComponent` is not the marked `scene::ProbeComponent`.
CMake: `metagen_component_lint(<name> MARKED <headers> FILES <files> [CREATION_CALLS <names>])` ([Engine/Reflect/Cmake/Metagen.cmake](../../Engine/Reflect/Cmake/Metagen.cmake)), a target built with `ALL` that fails the build with `file:line:col: error: ... [rule]`.

## Systems (`//[[meta::system]]`)

An entity store system is a free function; its parameter types declare its access ([Engine/Entities/README.md](../../Engine/Entities/README.md), "Registering and scheduling").
metagen turns a tagged system into the code `entities::AddSystem<&fn>` would instantiate, as plain text: one chunk function, one table of parameters and one constant row registered by `entities::AddSystemRow` ([Engine/Entities/SystemRaw.h](../../Engine/Entities/SystemRaw.h)).

```cpp
// Source/Scene/Entity/EntitySystems.cpp (listed under SYSTEMS)
//[[meta::system[.Name = SYSTEM_EXTRACT, .Stage = STAGE_EXTRACT]]]
void ExtractRenderInstancesSystem(entities::Query<entities::Access<...>> renderables, RenderExtractSingleton& extract) { ... }
...
#include "EntitySystems.systems.inl"   // after the last tagged system, before the registration code
```

```cmake
metagen_target(prismlab_scene HEADERS Transform.h Scene.h Entity/EntityComponents.h Entity/EntityScene.h Entity/EntitySystems.h
               SYSTEMS Entity/EntitySystems.cpp COMPONENTS INCLUDE_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/..")
```

What metagen reads, and what it leaves to the compiler:
- The tag's designators: `Name`, `Stage`, `After`, `Before`, `ForceSerial`, `ChunkRows`, `Parallel` (`AUTO` / `ALWAYS` / `NEVER`), `Exclusive`, `Unused`, and for row systems `AccessStruct`, `Write`, `Read`, `Has`, `Without`, `OptRead`, `OptWrite`, `OptHas`, `Add`, `Remove`, `Destroy`, `WriteSingleton`, `ReadSingleton` (below). An unknown designator is an error. The values are pasted into the generated constant row (`entities::RawSystemRow`) as written, inside the system's namespace, so a wrong value type is a compile error on the generated line and a constant (`STAGE_EXTRACT`) works; name and stage must be string constants, not `std::string` expressions.
- The function: `[static|inline] void Name(parameters) [noexcept]`, a body or `;`, at namespace scope, an anonymous namespace allowed.
- Each parameter's kind from its spelling: `entities::Entity<...>`, `Query<...>`, `ArchetypeView<...>`, `ChunkColumns<...>`, `WorldView<...>` (by value or `const&`), `entities::Commands`, and anything else as a resource, which must be `R&` (write) or `const R&` (read).
- Not the contents of `Access<...>`: the generated table asks the compiler for the rows (`Definition::ComponentRows()`, a `constexpr` array per distinct `Access` in [Engine/Entities/Access.h](../../Engine/Entities/Access.h)), so ids, names, modes and tags come from the types themselves and cannot drift.
- Errors, each with file and line: a function template, an alias as a parameter type (metagen cannot see through it), a return type other than `void`, a pointer or `&&` parameter, two iterated parameters, a tag inside a type, a system tag in a `HEADERS` input, a reflected type in a `SYSTEMS` input.

What it writes:
- `<stem>.systems.inl` per `SYSTEMS` input, included by that input after its last tagged system, so the chunk functions call the systems directly: the compiler may inline the system into the row loop, and file-local systems work.
  Per system it has `MetaRegisterSystem_<name>(entities::Schedule&)`, for an author who must interleave generated and template systems in one stage (registration order is the serial-equivalent order).
- `MetaRegisterSystems_<target>(entities::Schedule&)` in `<target>.registry.meta.cpp`, which calls every file's `MetaRegisterSystemsFile_<target>_<stem>` in `SYSTEMS` order; inside a file, systems register in tag order (registration order is the serial-equivalent order of the schedule). Declare it with `ENTITIES_DECLARE_SYSTEM_MODULE(<target>)`.

Per system the generated code is a `using` per parameter, a chunk function (per-entity: one `GetChunkRaw`, one `ResolveColumnsRaw`, the row loop with the debugger hook and the call), a `RawParam` table, the constant `RawSystemRow` and its one-line registration function.

Row systems (a switch per system): with `.AccessStruct = true` the system takes `const <Name>Row& row` and runs once per row; the lists say what the row holds.
`.Write = { A }` gives `row.Write.A` (`A&`), `.Read` gives `row.Read.A` (`const A&`), `.OptRead` gives `row.OptRead.A` (`const A*`, null when absent), `.OptWrite` gives `row.OptWrite.A` (`A*`, null when absent, a write for the scheduler, never adds), `.OptHas` gives `row.OptHas.A` (`bool`), `.WriteSingleton` / `.ReadSingleton` give `row.WriteSingleton.R` / `row.ReadSingleton.R` (`R&` / `const R&`).
`.Has` and `.Without` are filters and give no member.
`.Add = { A }` gives `row.Add.A()` (stages the add into the chunk's command buffer and returns the `A&` built there, to fill in place), `.Remove = { A }` gives `row.Remove.A()`, `.Destroy = true` gives `row.Destroy.Self()`; `row.Entity()` is always readable.
A group exists only when the system lists something for it, so an undeclared access is a plain missing-member compile error on the call line.
`.Add`, `.Remove` and `.Destroy` make the generated system a command writer (a `COMMANDS` parameter in its `RawParam` table, so the schedule flushes its buffer at the stage's sync point); they add no query entry.
metagen writes the struct into `<stem>.access.inl` (every `SYSTEMS` input gets one, so CMake knows the name; the input includes it before its systems), with a `static_assert` on the category of each listed type, and the chunk function into `<stem>.systems.inl`: constant access rows (`constexpr entities::RawComponentAccess ACCESS_<name>[]`), one `ResolveColumnsRaw`, and a row loop that makes the `<Name>Row` from the column pointers and calls the system.
Apart from per-type id helpers, the only templates instantiated are `CommandBuffer::AddInPlace<T>` and `Remove<T>` for `.Add` and `.Remove` entries; what it does not declare is not a member ([Engine/Entities/README.md](../../Engine/Entities/README.md), "Row systems").
The member name is the type's last name without its `Component`, `Singleton` or `Tag` suffix; a type without a suffix is spelled through an alias (`<Name>Row_<Member>`), because a class may not redeclare a name it already used.
Errors: the lists without the switch, a parameter other than `const <Name>Row&`, no component in `.Write` / `.Read` / `.Has`, `.Destroy` other than `true`, a type listed twice in the query lists, the structural lists or the singleton lists, two types that give one member name in one of those.
The checks across systems (below) read `.OptWrite` as a write, `.OptRead` as a read, and `.Add` / `.Remove` only for the unknown-name check (PL0003): staged changes are ordered by the flush and never race.
The helpers are out-of-line functions of `Engine/Entities/SystemRaw.cpp`, so a system compiles only its own loop.
Sizes and compile times against the template path: [Engine/Entities/BENCHMARKS.md](../../Engine/Entities/BENCHMARKS.md), "Compile time per system".

### Checks across systems and compiler-format diagnostics

> Source: [src/AccessCheck.h](src/AccessCheck.h), [src/Diagnostics.h](src/Diagnostics.h), tests `Access*` in [tests/TestMain.cpp](tests/TestMain.cpp).

After every file of a run is parsed, metagen builds one access table per system (components with mode and presence, singletons with read or write) and checks them together.
The checks read the table only, so they hold for whatever syntax fills it; two fill it today: the lists of `.AccessStruct = true` systems, and the `entities::Access<...>` types of the parameters of every other system (Entity, Query, ArchetypeView, ChunkColumns, WorldView), plus its singleton parameters (`R&` writes, `const R&` reads).
A parameter whose type is an alias or an `Access` defined elsewhere is not looked into (the parser reads the text as written), so it adds no rows.
A finding is one line in the compiler format (`path(line): error PL0001: text`, `path(line): warning PL0101: text`), and an error makes the run exit with 2.

| Code | Type | Meaning |
|---|---|---|
| PL0001 | error | two systems of one stage write one component (and their queries can overlap) or one singleton, with no order (`.After` / `.Before`, followed transitively) |
| PL0002 | error | one system writes a component and also lists it in `Without` |
| PL0003 | error | a component name that no header of the target declares (only with `--components`; names resolve from the innermost namespace outward) |
| PL0004 | warning | one singleton is written by systems of two different stages |
| PL0005 | warning | one system writes a component that another system of the same stage reads, with no order between them (they run in registration order) |
| PL0006 | warning | two systems conflict on a component with no order between them, and their stages cannot be compared (a constant against a string, or one has no `.Stage`) |
| PL0101 | warning | Read and Write of one component in one system |

Rules: stages are compared as written (different stages count as ordered; metagen does not read the text a stage constant holds, so a constant against a string, or a system without `.Stage` against a named one, gets PL0006 instead of silence); `.After` / `.Before` names resolve as the schedule does (the exact name, else the one system whose name contains the text); two queries cannot overlap when one requires a component the other excludes; `.Name` is the name `.After` / `.Before` refer to, else the qualified function name; the checks run on every run over every table, but a SYSTEMS file that did not change is not parsed again: the facts the checks read (names, order designators, access entries) are kept in the cache manifest beside its other cached output.
The access-struct parser already refuses a component listed twice in one system, so PL0002 and PL0101 are reached by tables from other syntaxes; the tests build those tables by hand.
A code keeps its meaning for good; a new check gets a new number.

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
  --components           entity store component rows for ENTITIES_COMPONENT() / ENTITIES_TAG() structs, MetaRegisterComponents_<target>,
                         <target>.components.natvis and category/<header>.category.inl (see "entity store markers")
  --systems <file>       a file with //[[meta::system]] tags (repeatable): <stem>.systems.inl and MetaRegisterSystems_<target>
                         (see "Systems")
  --list-outputs         print <input><TAB><output file> for every per-input output, then exit (nothing is read or written);
                         metagen is the one place that chooses output names (a header whose stem another input shares is named by its include path)
  --expect-output <input> <file>
                         (repeatable) a name the build system declared; a name metagen chooses differently is an error before anything is written
                         (Engine/Reflect/Cmake/Metagen.cmake must know the names while configuring, before this tool exists, so it passes them here)
  --time                 one line: files, cache hits, parsed, written, errors, milliseconds
  -v, --verbose          print every written file
metagen --lint-components --marked <header>... [--creation-call <name>...] [--stamp <file>] <files...>
                         the creation lint (see "entity store markers"); exit 1 with file:line findings
```

Exit codes: 0 ok, 1 stale outputs (`--check`), 2 errors. Parse errors are `path:line:col: error: message`, the checks across systems are `path(line): error PL0001: message` (both clickable in VS Code).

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
| [src/Emit.cpp](src/Emit.cpp) | table and template variants, records, entity store component rows and systems, registry |
| [src/Driver.cpp](src/Driver.cpp) | cache, thread pool, write-if-changed, depfile, stamp |
| [src/LintComponents.cpp](src/LintComponents.cpp) | `--lint-components`, the entity store creation lint |
| [src/AccessCheck.cpp](src/AccessCheck.cpp), [src/Diagnostics.h](src/Diagnostics.h) | the access table of a system and the checks across systems (PL0001 to PL0006, PL0101) |
| [tests/TestMain.cpp](tests/TestMain.cpp) | golden, malformed, fuzz, driver tests; [tests/systems](tests/systems) is the golden input of `//[[meta::system]]` |
| [bench/Bench.cpp](bench/Bench.cpp) | tool timings against the time budgets |
