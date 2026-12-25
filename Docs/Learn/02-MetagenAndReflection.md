# Metagen and reflection

C++ cannot tell a program what fields a struct has.
This guide shows how the engine gets that information anyway, at build time, with a small generator in `Tools/Metagen`.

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
2. At build time `Tools/Metagen` reads the tagged headers and writes a `.meta.cpp` file that holds **plain arrays of data**: one `TypeInfo` per type, one `FieldInfo` per field with its name, hash, offset and size.
   The offsets come from `offsetof`, so the compiler computes them and they can never be wrong.
3. At start-up one explicit call registers those tables in a `reflect::Registry`.
   Everything that needs the shape (inspector, JSON, binary, flags, GPU layout checks) walks the same tables.

```mermaid
flowchart LR
    hdr["header with a tagged struct<br/>RenderTables.h"] -->|"build step:<br/>Tools/Metagen parses tags only"| gen["generated RenderTables.meta.cpp<br/>TypeInfo and FieldInfo arrays,<br/>static_asserts"]
    gen -->|"MetaRegister_target(registry)<br/>one explicit call"| reg["reflect::Registry<br/>types by name and by id"]
    reg --> fin["FinalizeRegistry<br/>field types resolved by name"]
    fin --> insp["inspector rows<br/>Source/UI/Inspector"]
    fin --> json["JSON and binary<br/>Reflect/JSON, Reflect/Binary"]
    fin --> flags["command-line flags"]
    gen -->|"Hlsl = true"| hlsl["HLSL struct text +<br/>static_assert of C++ offsets"]
```

## A small example

A header, from the generator's own test input ([Components.h](../../Tools/Metagen/Tests/Golden/Components.h#L40)), shortened:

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
struct InstanceGPU { ... };            // a misspelt designator or a wrong value type fails to compile
```

For the first struct, the generated file contains rows like this ([the expected output](../../Tools/Metagen/Tests/Golden/Components.h.table.expected#L53)):

```cpp
{ "m_Scale", 0xea2f020250fa7ab1ull, "f32", 0, offsetof(::scene::nodes::Transform, m_Scale),
  sizeof(::scene::nodes::Transform::m_Scale), 1, reflect::ContainerType::NONE, 0, nullptr, ATTRIBUTES_..._m_Scale, 3, nullptr },
```

That is a plain table row:
name, name hash, spelled type, type id (0 means resolve by name), offset, element size, element count, container type, flags, vector operations, attributes and their count, and the resolved type (filled in by `FinalizeRegistry`).
You can read it in the debugger without any visualiser.

## The real code

### The tags

[MetaTags.h](../../Source/Reflect/MetaTags.h#L1) defines the macro form (`META_STRUCT`, `META_PROPERTY`, empty macros) and the `meta::` structs the comment tags are checked against.
A new designator is a new field in [`meta::Property`](../../Source/Reflect/MetaTags.h#L60); metagen needs no change.
The comment form uses designators in any order, and the generated check assigns each designator to a default object inside a `static_assert` lambda, because C++20 designated initializers must follow declaration order.

### The generator

- [`ParseHeader`](../../Tools/Metagen/Src/ParseHeader.cpp#L2868) runs per file and has no preprocessor and no AST.
  A [`memchr` for the tag letter](../../Tools/Metagen/Src/ParseHeader.cpp#L2848) decides whether a file needs tokenising at all, so untagged headers cost almost nothing.
  Only tagged declarations are parsed; templates, base classes and nested tagged types are rejected with a file each in `Tools/Metagen/Tests/Malformed`.
- [`EmitTableField`](../../Tools/Metagen/Src/Emit.cpp#L242) and [`EmitTableStruct`](../../Tools/Metagen/Src/Emit.cpp#L272) write one `FieldInfo` row per field and one `TypeInfo` per struct.
  Sizes and offsets are expressions (`offsetof`, `sizeof`), not numbers metagen computed, so the compiler has the last word.
- [`EmitTagChecks`](../../Tools/Metagen/Src/Emit.cpp#L173) writes the compile-time check of comment tags.
- [`EmitHLSLLayoutChecks`](../../Tools/Metagen/Src/Emit.cpp#L197) is the GPU layout check:
  for a struct tagged `.Hlsl = true`, metagen writes the matching HLSL struct with constant-buffer packing, and this function emits `static_assert`s for every C++ offset and the total size.
  [`InstanceGPU`](../../Source/Render/RenderTables.h#L298) in the renderer is an example: if a field order stops matching constant-buffer packing, the C++ file stops compiling, not the picture.

### The build

[`metagen_target`](../../Source/Reflect/Cmake/Metagen.cmake#L29) is the CMake function:
one custom command per target, outputs rewritten only when their bytes change, a depfile and a cache so a warm build costs one `stat` per input.
The render core uses it in [Source/Render/CMakeLists.txt](../../Source/Render/CMakeLists.txt#L36).
Registration is an explicit function, `MetaRegister_<target>(registry)`, never a static constructor that the linker could drop; hot reload just calls it again.

### The run-time side

- [`FieldInfo`](../../Source/Reflect/Registry.h#L79) and [`TypeInfo`](../../Source/Reflect/Registry.h#L102) are plain structs of data.
- [`Registry`](../../Source/Reflect/Registry.h#L160) is owned by the application and passed down; there is no global registry.
- [`FinalizeRegistry`](../../Source/Reflect/Registry.h#L188) resolves each field's spelled type name to a `TypeInfo` and checks sizes.
- [`FindType`](../../Source/Reflect/Registry.h#L191) looks up by qualified name; [`TypeOf`](../../Source/Reflect/Registry.h#L339) by C++ type.
- The inspector turns a `TypeInfo` into rows with [`BuildInspectorRows`](../../Source/UI/Inspector.cpp#L612), a function with no ImGui call, so it is tested without a window.
- JSON writing and reading walk the same fields ([JSON.h](../../Source/Reflect/JSON.h#L45)); the binary format is a table walk too, not per-type generated code.

## Try it

- Run `python -I Tools/Check.py --fast` and open the generated `*.meta.cpp` under the build folder; compare a row with the struct.
- Add `//[[meta::property[.Transient = true]]]` above a field of a test struct and see the attribute appear in the generated table.
- Misspell a designator (`.Transiant`) and read the compile error in the generated file.
- Read [Docs/Metagen/HOW_IT_WORKS.md](../Metagen/HOW_IT_WORKS.md) for the cache, the thread pool and the limits.

## Without the VS Code extension

The extension only makes the links in this guide and the `// Guide:` comments in the code clickable.
Everything works without it.

- On GitHub, a link ending in `#L244` opens the file at that line.
- In VS Code, open the file with `Ctrl+P` and the path from the link, then jump with `Ctrl+G` and the line number.
- From a terminal, run `code -g Tools/Metagen/Src/Emit.cpp:244` from the repository root.
- A header line `// Guide: Docs/Learn/02-MetagenAndReflection.md` is a plain path: copy it into `Ctrl+P`.
- Without the extension's designated-initializer helpers, write comment tags by hand as shown above; the generated check tells you if a name is wrong.
- `python -I Tools/CheckRepository.py --rule links` checks the targets and line numbers of the links in the guides, and that a link on a code name still finds it.

## Where next

[The job system](03-JobSystem.md) is the other piece every module receives from the application: the threads.
