# Metagen and reflection

C++ cannot tell a program what fields a struct has.
This guide shows how the engine gets that information anyway, at build time, with a small generator we own.

## The problem

Many parts of the editor need to know the shape of a struct:

- the inspector draws a slider per `f32` field;
- save files write a struct as JSON or binary and read it back;
- command-line flags set fields by name;
- the GPU needs the same struct in HLSL, with the same offsets.

Writing each of those by hand per struct means every new field is edited in five places, and one of them is forgotten.
Run-time parsing of the C++ is not an option, and C++26 reflection is not in the compilers the project builds with (MSVC, clang, GCC, zig, the Android and OpenHarmony toolchains).

## The idea

1. Mark a struct with a tag.
2. At build time `tools/metagen` reads the tagged headers and writes a `.meta.cpp` file that holds **plain arrays of data**: one `TypeInfo` per type, one `FieldInfo` per field with its name, hash, offset and size.
   The offsets come from `offsetof`, so the compiler computes them and they can never be wrong.
3. At start-up one explicit call registers those tables in a `reflect::Registry`.
   Everything that needs the shape (inspector, JSON, binary, flags, GPU layout checks) walks the same tables.

```mermaid
flowchart LR
    hdr["header with a tagged struct<br/>SceneTables.h"] -->|"build step:<br/>tools/metagen parses tags only"| gen["generated SceneTables.meta.cpp<br/>TypeInfo and FieldInfo arrays,<br/>static_asserts"]
    gen -->|"MetaRegister_target(registry)<br/>one explicit call"| reg["reflect::Registry<br/>types by name and by id"]
    reg --> fin["FinalizeRegistry<br/>field types resolved by name"]
    fin --> insp["inspector rows<br/>Engine/Ui/Inspector"]
    fin --> json["JSON and binary<br/>Reflect/Json, Reflect/Binary"]
    fin --> flags["command-line flags"]
    gen -->|"Hlsl = true"| hlsl["HLSL struct text +<br/>static_assert of C++ offsets"]
```

## A small example

A header, from the generator's own test input ([components.h](../../tools/metagen/tests/golden/components.h#L40)), shortened:

```cpp
META_STRUCT(component, inspect, category = "Scene")
struct Transform
{
    META_PROPERTY(ui.drag, min = 0.01f, tooltip = "Uniform scale")
    f32 m_Scale = 1.0f;
    geo::Vec3 m_Position {};
    META_PROPERTY(transient)
    u32 m_CacheKey = 0;
};
```

The tags expand to nothing, so the compiler never sees them.
The preferred spelling is a comment tag with real field names, which the generated code checks at compile time:

```cpp
//[[meta::struct[.Hlsl = true]]]
struct InstanceGpu { ... };            // a misspelt designator or a wrong value type fails to compile
```

For the first struct, the generated file contains rows like this ([the expected output](../../tools/metagen/tests/golden/components.h.table.expected#L53)):

```cpp
{ "m_Scale", 0xea2f020250fa7ab1ull, "f32", 0, offsetof(::scene::nodes::Transform, m_Scale),
  sizeof(::scene::nodes::Transform::m_Scale), 1, reflect::ContainerType::NONE, 0, nullptr, ATTRIBUTES_..._m_Scale, 3, nullptr },
```

That is a plain table row: name, name hash, spelled type, offset, size, count, container kind, flags, attributes.
You can read it in the debugger without any visualiser.

## The real code

### The tags

[MetaTags.h](../../Engine/Reflect/MetaTags.h#L1) defines the macro form (`META_STRUCT`, `META_PROPERTY`, empty macros) and the `meta::` structs the comment tags are checked against.
A new designator is a new field in [`meta::Property`](../../Engine/Reflect/MetaTags.h#L65); metagen needs no change.
The comment form uses designators in any order, and the generated check assigns each designator to a default object inside a `static_assert` lambda, because C++20 designated initializers must follow declaration order.

### The generator

- [`ParseHeader`](../../tools/metagen/src/ParseHeader.cpp#L2063) runs per file and has no preprocessor and no AST.
  A [`memchr` for the tag letter](../../tools/metagen/src/ParseHeader.cpp#L2043) decides whether a file needs tokenising at all, so untagged headers cost almost nothing.
  Only tagged declarations are parsed; templates, base classes and nested tagged types are rejected with a file each in `tools/metagen/tests/malformed`.
- [`EmitTableField`](../../tools/metagen/src/Emit.cpp#L216) and [`EmitTableStruct`](../../tools/metagen/src/Emit.cpp#L244) write one `FieldInfo` row per field and one `TypeInfo` per struct.
  Sizes and offsets are expressions (`offsetof`, `sizeof`), not numbers metagen computed, so the compiler has the last word.
- [`EmitTagChecks`](../../tools/metagen/src/Emit.cpp#L135) writes the compile-time check of comment tags.
- [`EmitHlslLayoutChecks`](../../tools/metagen/src/Emit.cpp#L157) is the GPU part: for a struct tagged `.Hlsl = true`, metagen also writes the matching HLSL struct with constant-buffer packing and `static_assert`s every C++ offset and the total size.
  [`InstanceGpu`](../../Source/Render/SceneTables.h#L225) in the renderer is an example: if a field order stops matching constant-buffer packing, the C++ file stops compiling, not the picture.
- A second runtime variant (`template`) emits `reflect::tmpl::Struct<...>` with fast JSON paths from the same parse; both fill the same tables ([tools/metagen/RUNTIME_VARIANTS.md](../../tools/metagen/RUNTIME_VARIANTS.md)).

### The build

[`metagen_target`](../../Engine/Reflect/Cmake/Metagen.cmake#L32) is the CMake function: one custom command per target, outputs rewritten only when their bytes change, a depfile and a cache so a warm build costs one `stat` per input.
The render core uses it in [Source/Render/CMakeLists.txt](../../Source/Render/CMakeLists.txt#L38).
Registration is an explicit function, `MetaRegister_<target>(registry)`, never a static constructor that the linker could drop; hot reload just calls it again.

### The run-time side

- [`FieldInfo`](../../Engine/Reflect/Registry.h#L78) and [`TypeInfo`](../../Engine/Reflect/Registry.h#L104) are plain structs of data.
- [`Registry`](../../Engine/Reflect/Registry.h#L163) is owned by the application and passed down; there is no global registry.
- [`FinalizeRegistry`](../../Engine/Reflect/Registry.h#L186) resolves each field's spelled type name to a `TypeInfo` and checks sizes.
- [`FindType`](../../Engine/Reflect/Registry.h#L188) looks up by qualified name; [`TypeOf`](../../Engine/Reflect/Registry.h#L317) by C++ type.
- The inspector turns a `TypeInfo` into rows with [`BuildInspectorRows`](../../Engine/Ui/Inspector.cpp#L491), a function with no ImGui call, so it is tested without a window.
- JSON writing and reading walk the same fields ([Json.h](../../Engine/Reflect/Json.h#L54)); the binary format is a table walk too, not per-type generated code.

## Try it

- Run `python -I tools/check.py --fast` and open the generated `*.meta.cpp` under the build folder; compare a row with the struct.
- Add `//[[meta::property[.Transient = true]]]` above a field of a test struct and see the attribute appear in the generated table.
- Misspell a designator (`.Transiant`) and read the compile error in the generated file.
- Read [tools/metagen/HOW_IT_WORKS.md](../../tools/metagen/HOW_IT_WORKS.md) for the cache, the thread pool and the limits.

## Without the VS Code extension

The extension only makes the links in this guide and the `// Guide:` comments in the code clickable.
Everything works without it.

- On GitHub, a link ending in `#L244` opens the file at that line.
- In VS Code, open the file with `Ctrl+P` and the path from the link, then jump with `Ctrl+G` and the line number.
- From a terminal, run `code -g tools/metagen/src/Emit.cpp:244` from the repository root.
- A header line `// Guide: docs/learn/03-metagen-and-reflection.md` is a plain path: copy it into `Ctrl+P`.
- Without the extension's designated-initializer helpers, write comment tags by hand as shown above; the generated check tells you if a name is wrong.
- `python -I tools/check_doc_links.py` checks that every link in the guides still points at the code it names.

## Where next

[The job system](04-job-system.md) is the other piece every module receives from the application: the threads.
