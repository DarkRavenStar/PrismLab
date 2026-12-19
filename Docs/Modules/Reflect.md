# Source/Reflect

This page explains `Source/Reflect`, the runtime type tables that [Tools/Metagen](../Metagen/README.md) generates from tagged headers.
Read it to tag a type, look up fields at run time, save or load a type as JSON or binary, or find out how cross builds get their generated code.
The tables hold:

- types
- fields, with offset, size, element type, container, flags and attributes
- enum values
- `.meta` table records
- a registry
- JSON write/read over all of these, using only the standard library

The target is `engine::reflect` and the namespace is `reflect::`.
The tags are in [MetaTags.h](../../Source/Reflect/MetaTags.h).

## Usages

- **Tag a type**: `META_STRUCT(...)` / `META_ENUM(...)` on the line above, `META_PROPERTY(...)` above a member ([MetaTags.h](../../Source/Reflect/MetaTags.h)).
- **Generate**: `metagen_target(<target> HEADERS ... [TABLES ...])` ([Cmake/Metagen.cmake](../../Source/Reflect/Cmake/Metagen.cmake)).
- **Register**: `REFLECT_DECLARE_MODULE(<target>);` then `MetaRegister_<target>(registry)` and `reflect::FinalizeRegistry(registry, &errors)`.
- **Find a type**: `reflect::TypeOf<T>(registry)`, `reflect::FindType(registry, "ns::T")`, builtin aliases (`"float"`) too.
- **Iterate fields**: `for (const reflect::FieldInfo& f : reflect::Fields(*type))`: `m_Name`, `m_Offset`, `m_Type`, `m_Container`, `m_Count`, `m_Attributes`.
- **Look up**: `FindField(type, "m_Scale")`, `FindEnumValue(type, "RED")`, `FindAttribute(f.m_Attributes, f.m_AttributeCount, "min")`.
- **Enums as numbers**: `ReadEnum(ptr, type)`, `WriteEnum(ptr, type, value)`.
- **Table records**: `FindRecords(registry, "node")`, `FindEntry(record, "inputs")` ([Registry.h](../../Source/Reflect/Registry.h) `Record`, `MetaValue`).
- **JSON**: `WriteJSON(text, &obj, *type, { .m_UsePrettyPrint = true })`, `ReadJSON(text, &obj, *type)` returns `{ m_IsOk, m_Offset, m_Message }` ([JSON.h](../../Source/Reflect/JSON.h)).
- **Binary**: `WriteBinary(bytes, &obj, *type, { .m_DocumentVersion = 3 }, scratch)`, `ReadBinary(core::AsSpan(bytes), &obj, *type, scratch)` returns `{ m_Status, m_Offset, m_DocumentVersion }` ([Binary.h](../../Source/Reflect/Binary.h)).
- **Hot reload**: call the module's `MetaRegister_<target>` again: same ids replace the old tables; then `FinalizeRegistry`.

The JSON format:

- Objects are keyed by field name.
- Enums are value names, and numbers are accepted.
- Arrays and vectors are arrays.
- Floats use the shortest round-trip form.
- Unknown keys are skipped, and missing keys keep their value.
- `transient` fields are neither written nor read.
- Non-finite floats are written as `null` and read back as NaN.

## Binary format

For large scenes and caches, where JSON is too big and too slow.
It uses the same tables as JSON, so a type tagged for one works with the other.
There is no generated per-type code.
Memory for the output comes from the `core::Array<u8>` you pass, and temporary tables from the `scratch` allocator.

```cpp
core::Array<u8> bytes(allocator);
reflect::WriteBinary(bytes, &scene, *type, { .m_DocumentVersion = 3 }, scratch);

reflect::BinaryHeader header;
reflect::ReadBinaryHeader(core::AsSpan(std::as_const(bytes)), header);     // branch on header.m_DocumentVersion first if you need to
reflect::BinaryReadResult result = reflect::ReadBinary(core::AsSpan(std::as_const(bytes)), &scene, *type, scratch);
```

Layout, little-endian:

- **Header, 32 bytes**: magic `PRBN`, `u16` format version, `u16` reserved, `u32` document version, `u32` schema bytes, `u64` root type id, `u64` payload bytes.
- **Schema**: root kind and type index; then each reachable struct once (field name hash, container, array length, kind, type index) and each enum once (size, sign, value name hashes and values).
- **Payload**: the root value: numbers, bools and enums as in memory, strings and vectors as a variable-length count followed by the contents; struct fields in schema order with no tags.

The schema is why the payload needs no tags and why old files still read.
The reader binds each stored field to the current field by name hash once per struct, then walks the payload.

| Change between writing and reading | Result |
|---|---|
| Field added | keeps its current value |
| Field removed, or now `transient` | skipped |
| Fields reordered, struct renamed | no effect |
| Number width or sign changed | converted; `VALUE_OUT_OF_RANGE` when the value does not fit |
| Integer to float | converted |
| Float to integer | converted when whole and in range, else `VALUE_OUT_OF_RANGE` |
| Fixed array length changed | extra elements dropped, missing ones keep their value |
| Fixed array and vector swapped | converted |
| Enum renumbered | matched by value name; an unnamed number is kept when it fits the enum, else `VALUE_OUT_OF_RANGE` |
| Enum value's name removed | `UNKNOWN_ENUM_VALUE` |
| Any other change of kind (string to number, value to list) | `TYPE_MISMATCH` |

These are the same rules as JSON, except that infinities and NaN round-trip exactly, while JSON turns them into `null` and reads NaN.

A corrupt file returns a status and never crashes.
Every length is checked against the bytes that remain, and nesting is limited as in JSON.
A schema whose struct contains itself by value is `MALFORMED`.
The object may be partly modified when reading fails.
All vectors of one binary read together allocate at most 1 GiB of elements; a file that asks for more is `MALFORMED`.
That is still much memory for a corrupt count to ask for, so check the size of untrusted files first.

You cannot map the file and use it in place: strings and vectors are packed inline, and `ReadBinary` builds normal objects.
A run of structs whose memory equals their stored form is written and read as one copy.

## What the registry drives

- Inspector: `ui::BuildInspectorRows` and `ui::DrawInspector` ([Source/UI/Inspector.h](../../Source/UI/Inspector.h)) draw any tagged struct.
  Edits come back as byte records, which the undo tree ([Source/Undo](Undo.md)) records per field.
- Command line: `reflect::ParseCommandLine` and `reflect::CommandLineHelp` ([CommandLine.h](../../Source/Reflect/CommandLine.h)) turn an options struct into flags and `--help`.
  The editor and `prismlab_cli` use it.
- Settings and documents: `reflect::WriteJSON` and `reflect::ReadJSON` save and load versioned JSON.
  Unknown fields are skipped.
- Profile plots: `reflect::PlotStats` ([ProfileStats.h](../../Source/Reflect/ProfileStats.h)) records the `plot`-tagged fields of a statistics struct as profile counters once per frame.
- The application creates one `reflect::Registry`, registers each module with `MetaRegister_<target>`, finalizes it and passes it down.
  There is no global registry.

## Cache-line report

`reflect::CacheLineReport` ([CacheLines.h](../../Source/Reflect/CacheLines.h)) says from the type tables how the rows of each reflected struct use cache lines, with the rows back to back in an array that starts on a line boundary.
`prismlab_cli --cache-lines all` prints one line per struct: the row size, the lines per row, the rows per line, the share of rows that touch one line more than they need, and the bytes outside reflected members (padding and members that are not reflected).
`prismlab_cli --cache-lines render::` limits it to the names that hold the text and lists each field, with the elements per line of arrays and vectors.
`--cache-line-bytes 128` changes the line size from 64 B.
The program covers the modules it links (command line, material, renderer core, scene), and only structs tagged for reflection.

## Every build generates its code, cross builds too

The generated tables are not optional: the inspector, the JSON and binary files, the command line, the settings file and
the material node catalogue all read them, and no hand-written fallback exists for any of them.
So a configure that has no metagen to run stops with an error that says how to get one
([Cmake/MetagenTool.cmake](../../Source/Reflect/Cmake/MetagenTool.cmake)).

The one hard case is a cross build to another operating system (the `android-*` and `ohos-arm64` presets).
metagen runs during the build, on the machine that builds; a metagen compiled by the Android compiler is an Android program and cannot run there.
The cross build therefore needs a second, small build first: metagen compiled for the build host.

```
  Tools/toolchains.py host-metagen                          cmake --preset android-arm64
  ---------------------------------                         ------------------------------------------------
  Tools/Metagen  --(host compiler: cl, clang++ or g++)-->   METAGEN_EXECUTABLE = build/host-tools/metagen/metagen.exe
                                                            metagen_target(...) runs it on the tagged headers;
                                                            the NDK compiles the generated .meta.cpp files
```

- `python -I Tools/toolchains.py host-metagen` builds `Tools/Metagen` (Release, Ninja, no tests) into `build/host-tools/metagen` and prints the path.
  It tries MSVC, then clang++, then MinGW g++ on Windows (`c++` elsewhere), and uses the first that builds.
  A second call only checks that nothing changed.
- `Tools/check.py`, `Tools/toolchains.py run <cross preset> -- ...` and `Tools/android.py` call it before they configure.
  The cross presets read the result from the environment variable `PRISMLAB_HOST_METAGEN` into the cache variable `METAGEN_EXECUTABLE`; `android.py` passes `-DMETAGEN_EXECUTABLE=...` to Gradle's CMake run.
- By hand: `cmake --preset android-arm64 -DMETAGEN_EXECUTABLE=<the printed path>`.
- Without it the configure stops with `cross-compiling to Android needs metagen built for this host ...`; a `METAGEN_EXECUTABLE` that does not exist and a missing `Tools/Metagen` folder stop it too.
- `Tools/check.py` proves the generated code reached the cross build: its smoke step for `android-*` and `ohos-arm64` reads the symbols of `libprismlab_material.a` with the build's own `llvm-nm` and requires the generated node catalogue registration (`MetaRegisterFile_prismlab_material_material_nodes`).

This is the way LLVM cross-compiles: its code generator `llvm-tblgen` also has to run during the build.
The CMake reference ([llvm.org/docs/CMake.html](https://llvm.org/docs/CMake.html)) describes `LLVM_TABLEGEN` as the full path to a native TableGen executable, "intended for cross-compiling", and `LLVM_NATIVE_TOOL_DIR` as a folder of executables for the build host; when neither is set, LLVM builds the native tools itself in a nested build.
The cross-compiling guide ([HowToCrossCompileLLVM](https://llvm.org/docs/HowToCrossCompileLLVM.html)) describes the whole cross build with a host clang; it does not name the TableGen variables, which is why the CMake reference is the source for them.
Ours is the same idea with one generator: `METAGEN_EXECUTABLE` is our `LLVM_TABLEGEN`, and `Tools/toolchains.py` is the nested native build, kept outside CMake so that every cross preset and the Gradle build share one host binary.

## Runtime

Metagen emits table-based `TypeInfo` and `FieldInfo` descriptors. JSON, binary serialization, and registry lookups use these tables.

## Tests and benchmark

- `engine_reflect_tests_table` runs [Tests/ReflectTests.cpp](../../Source/Reflect/Tests/ReflectTests.cpp) against [Tests/ReflectTestTypes.h](../../Source/Reflect/Tests/ReflectTestTypes.h) and [Tests/ReflectTestNodes.meta](../../Source/Reflect/Tests/ReflectTestNodes.meta).
  It covers the registry, fields, attributes, records, JSON round trips, malformed JSON and hot reload.
  [Tests/ReflectBinaryTests.cpp](../../Source/Reflect/Tests/ReflectBinaryTests.cpp) covers the binary format: round trips, the version field, every truncation and single-bit change of a file.
  Schema changes go through the `Before` / `After` types of [Tests/ReflectBinaryTestTypes.h](../../Source/Reflect/Tests/ReflectBinaryTestTypes.h).
  Run with `ctest`.
- `engine_reflect_requires_metagen` ([Tests/Cmake/RequireMetagenTest.cmake](../../Source/Reflect/Tests/Cmake/RequireMetagenTest.cmake)) configures a small project around [Cmake/MetagenTool.cmake](../../Source/Reflect/Cmake/MetagenTool.cmake) three times: as a cross build without `METAGEN_EXECUTABLE`, with a `METAGEN_EXECUTABLE` that does not exist, and without `Tools/Metagen`.
  Each configure must fail with the message that says how to get a metagen.
- `ENGINE_REFLECT_BENCH=ON` builds [Bench/](../../Source/Reflect/Bench/), with the 200-struct fixture `Fixture200.h`, generated into the build folder by `make_fixture.py` at configure time.
  `engine_reflect_bench_table` prints the runtime numbers.
  Their `binary_*` and `bulk_*` lines compare the binary format with JSON.

## Manual test

1. Build the engine (`cmake --preset msvc`, `cmake --build --preset msvc` in a VS developer shell) and run `ctest --preset msvc`: `engine_reflect_tests_table` and `metagen_tests` pass.
2. Add `f32 m_Extra = 0.0f;` to `Transform` in `Tests/ReflectTestTypes.h` and build.
   The build log shows metagen rewriting `ReflectTestTypes.meta.cpp` and recompiling the batch file that includes it (`engine_reflect_tests_table.batch0.meta.cpp`).
   `FieldsInDeclarationOrder` now fails on the field count.
   Revert the change.
3. Touch `Tests/ReflectTestNodes.meta` without changing it and build.
   metagen runs and nothing is recompiled.
   Build again and you get `ninja: no work to do`.
4. Run `engine_reflect_tests_table --test-case="binary:*"`: all pass, including the case that changes every bit of a file in turn.
5. Configure a cross build without the host tool: `cmake --preset android-arm64` in a shell where `PRISMLAB_HOST_METAGEN` is not set.
   It stops with `cross-compiling to Android needs metagen built for this host`.
   `python -I Tools/toolchains.py run android-arm64 -- cmake --preset android-arm64` builds the host metagen first and configures.
6. Write `int* m_P;` into a tagged struct: the build stops with `ReflectTestTypes.h:<line>:<col>: error: pointer and reference members cannot be reflected ...`.
