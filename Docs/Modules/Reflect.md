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
- **Hot reload**:
  call the module's `MetaRegister_<target>` again: same ids replace the old tables; then `FinalizeRegistry`.

The JSON format:

- Objects are keyed by field name.
- Enums are value names, and numbers are accepted.
- Arrays and vectors are arrays.
- Floats use the shortest round-trip form.
- Unknown keys are skipped, and missing keys keep their value.
- `transient` fields are neither written nor read.
- Non-finite floats are written as `null` and read back as NaN.

## How it works: from a tagged header to a lookup

Two programs and two moments are involved:
**metagen** runs at build time and writes C++ source, and the **registry** is filled at start-up from the compiled result.

```mermaid
flowchart LR
    subgraph build["build time"]
        H["tagged header"] --> M["metagen: find tags, parse only the tagged declarations, emit"]
        T[".meta table file"] --> M
        M --> G["one .meta.cpp per input, plus one registry .meta.cpp per target"]
        G --> C["compiled into the module, 16 generated files per translation unit"]
    end
    subgraph run["run time"]
        A["MakeRegistry: builtin types only"] --> R["MetaRegister per target: AddType per struct and enum"]
        R --> F["FinalizeRegistry: resolve field types, check sizes"]
        F --> U["consumers: inspector, JSON, binary, undo, command line, plots, cache-line report"]
    end
    C --> R
```

### What metagen writes

For every tagged struct the generated file holds one static array of `FieldInfo` rows and one `TypeInfo`.
This is the output for `geo::Vec3` from the golden test ([components.h.table.expected](../../Tools/Metagen/Tests/Golden/components.h.table.expected)), shortened to one field:

```cpp
reflect::FieldInfo FIELDS_geo__Vec3[] = {
    { "x", 0xaf63f54c86021707ull, "f32", 0, offsetof(::geo::Vec3, x), sizeof(::geo::Vec3::x), 1,
      reflect::ContainerType::NONE, 0, nullptr, nullptr, 0, nullptr },
    // y and z follow
};
reflect::TypeInfo TYPE_geo__Vec3 = {
    "geo::Vec3", "geo", 0x3fc7103d6df6a165ull, reflect::TypeCode::STRUCT,
    sizeof(::geo::Vec3), alignof(::geo::Vec3), FIELDS_geo__Vec3, 3, nullptr, 0, false, nullptr, 0, "components.h",
};
```

- **Offsets and sizes come from the compiler.**
  The generated file computes them with `offsetof`, `sizeof` and `alignof`, so a table cannot disagree with the real layout.
  metagen itself never interprets a member's type ([HOW_IT_WORKS.md](../Metagen/HOW_IT_WORKS.md#headerparser)).
- **Names are hashed once.** `m_NameHash` is the 64-bit FNV-1a hash of the field name and `TypeInfo::m_Id` is the same hash of the qualified type name ([Registry.h](../../Source/Reflect/Registry.h#L82), [TypeIDFromName](../../Source/Reflect/Registry.h#L265)).
  Lookups and the binary schema compare these numbers instead of strings.
- **A field names its type as text, not as a pointer.**
  The row keeps `"geo::Vec3"` as spelled and a null `m_Type`; start-up fills the pointer in.
  This is why `m_Fields` is mutable ([Registry.h](../../Source/Reflect/Registry.h#L110)).
- **A `std::vector` field carries a `VectorOperations` constant**:
  function pointers for the element count, the data pointer and a resize, one instance per element type ([Registry.h](../../Source/Reflect/Registry.h#L69)).
  That is how generic code (JSON, binary, undo) reads and writes a `std::vector<T>` without knowing `T`.
- **Flags and attributes.**
  Bit 0 of `m_Flags` is `transient`.
  Attributes are arrays of key and value strings, one array per type and per field.
- **Registration is an explicit call.**
  Each file has a `MetaRegisterFile_<name>` that calls `AddType` for its types; the target's `MetaRegister_<target>` calls every file's function.
  Static constructors would be dropped by the linker from a static library when nothing references the object file ([HOW_IT_WORKS.md](../Metagen/HOW_IT_WORKS.md#outputs-and-the-build)).

### What happens at start-up

1. `MakeRegistry()` returns a registry that holds only the builtin types (`bool`, `i8` to `u64`, `f32`, `f64`, `std::string`) and a table of aliases such as `"float"` and `"uint32_t"`.
2. Each module's `MetaRegister_<target>` calls `AddType`:
   one insert in a hash map keyed by type id and one push to a list in registration order.
   A type with an id that is already registered replaces the old one (hot reload) and marks the registry as not finalized ([Registry.cpp](../../Source/Reflect/Registry.cpp#L278)).
3. `FinalizeRegistry` visits every field of every type and sets `m_Type`:
   by id when the row has one, else by the spelled name, searched from the owner's namespace outwards the way C++ looks a name up ([Registry.cpp](../../Source/Reflect/Registry.cpp#L124)).
   It checks that the field's element size equals the resolved type's size, that a vector field has its operations and that the field lies inside the struct.
   Every problem becomes one line in `errors`, and the call returns `false` if there was any ([Registry.cpp](../../Source/Reflect/Registry.cpp#L372)).
4. After that the registry is read-only.
   The application passes it down by `const` reference.

### What a lookup costs

- `FindType` hashes the name, and `TypeOf<T>` already has the id at compile time; both then do one hash-map lookup.
- `FindField` is a linear scan over the struct's fields that compares the 64-bit name hash first and the text only on a hit; `FindEnumValue` and `FindAttribute` are plain linear scans; `FindRecords` scans every record ([Registry.cpp](../../Source/Reflect/Registry.cpp#L472-L541)).
  No measurement of these exists yet; the structs reflected today have few fields.
- Memory: the tables are static data of the module.
  The registry adds its own vector, the id map and the alias map; `FinalizeRegistry` writes the resolved pointers into the field rows.
- Build cost is measured in [Metagen/BENCHMARKS.md](../Metagen/BENCHMARKS.md):
  For 2000 synthetic headers (7031.0 KB) a cold run takes 1732.07 ms and a warm run that hits the cache takes about 175 to 182 ms.
  On one thread, lexing takes 26.00 ms, parsing 57.48 ms and emitting 171.27 ms.
  Compiling the generated files costs more than writing them, so they are compiled in batches: 16 files per translation unit (`REFLECT_METAGEN_BATCH_SIZE`) took 3.3 s for a clean build of 1000 synthetic headers against 33.0 s at one file per unit, and a rebuild after editing one header took 0.74 s against 0.87 s (an earlier measurement set, 2026-11-02; [BENCHMARKS.md](../Metagen/BENCHMARKS.md)).
  Source: the "Measured 2026-12-18" set of that file, and the batching figures come from its "Compile cost and batching (2026-11-02)" set.

### Why generated tables

C++20 has no way to list the members of a struct or to ask for their names, so the information has to be written down somewhere.
Writing it by hand next to each struct drifts: a new field is forgotten in one of the places.
A full C++ front end could read the headers, but it needs the compile flags and include paths of every file and is slow.
metagen instead scans each header's text on its own, with no preprocessor and no syntax tree ([HOW_IT_WORKS.md](../Metagen/HOW_IT_WORKS.md#headerparser)).
It rejects what it cannot read with a line-numbered error, never a guess.
The result is plain data in the module: the debugger shows it as rows, every consumer is a free function over the tables, and there is no virtual call or template machinery in the consumers.
The header stays the one description: a new field, enum value or attribute reaches the inspector, JSON, binary files, undo, command line and the cache-line report after a rebuild.

## Binary format

For large scenes and caches, where JSON is too big and too slow.
It uses the same tables as JSON, so a type tagged for one works with the other.
No application file uses it yet; the tests and the benchmark are its callers.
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

- **Header, 32 bytes**:
  magic `PRBN`, `u16` format version, `u16` reserved, `u32` document version, `u32` schema bytes, `u64` root type id, `u64` payload bytes.
- **Schema**:
  root kind and type index; then each reachable struct once (field name hash, container, array length, kind, type index) and each enum once (size, sign, value name hashes and values).
- **Payload**:
  the root value: numbers, bools and enums as in memory, strings and vectors as a variable-length count followed by the contents; struct fields in schema order with no tags.

Counts and type indexes are varints:
7 bits per byte, the high bit says that another byte follows, at most 10 bytes for a `u64` ([Binary.cpp](../../Source/Reflect/Binary.cpp#L138)).
A struct field costs 10 bytes in the schema for a number, bool or string (8-byte name hash, container byte, kind byte), plus a type index for a struct or enum and a length for a fixed array ([Binary.cpp](../../Source/Reflect/Binary.cpp#L448)).

The schema is why the payload needs no tags and why old files still read.
The reader binds each stored field to the current field by name hash once per struct, then walks the payload.

```mermaid
flowchart TD
    subgraph write["WriteBinary"]
        W1["list every struct and enum reachable from the root once, skipping transient fields"] --> W2["reserve 32 header bytes"]
        W2 --> W3["write the schema"]
        W3 --> W4["write the payload: fields in schema order, no tags"]
        W4 --> W5["fill in the header: schema bytes, payload bytes, root type id, document version"]
    end
    subgraph read["ReadBinary"]
        R1["check magic and format version"] --> R2["parse the schema into temporary tables on the scratch allocator"]
        R2 --> R3["bind each stored field to a current field by name hash, once per struct"]
        R3 --> R4["walk the payload, converting or skipping per the table below"]
    end
```

Write:
the type list is built by a walk from the root that skips transient fields and lists a type reached again only once ([Binary.cpp](../../Source/Reflect/Binary.cpp#L234)).
A struct is "packed" when its memory is exactly its stored form: no transient field, no vector, no padding between or after the fields, and every member stored as it is in memory.
An array or vector of numbers or of packed structs is then written as one `memcpy`; strings, vectors inside a struct and anything else go field by field ([Binary.cpp](../../Source/Reflect/Binary.cpp#L157), [Binary.cpp](../../Source/Reflect/Binary.cpp#L474)).
Read: a file whose container version is newer than this build's (`BINARY_FORMAT_VERSION`, now 1) is `UNSUPPORTED_FORMAT_VERSION`; a file that does not start with `PRBN` is `BAD_MAGIC` ([Binary.h](../../Source/Reflect/Binary.h#L40)).
The cost of both is one pass over the value plus one walk over the type list; the type list is searched linearly, which is cheap because a document has a few dozen types.
No binary-against-JSON measurement is recorded in the docs yet; `engine_reflect_bench_table` prints one (see "Tests and benchmark").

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
| Enum renumbered | matched by value name; an unnamed number is kept when it fits the enum's integer type, else `VALUE_OUT_OF_RANGE` |
| Enum value's name removed | `UNKNOWN_ENUM_VALUE` |
| Any other change of kind (string to number, value to list) | `TYPE_MISMATCH` |

These are close to the JSON rules, with two differences:
binary converts a whole floating-point value into an integer field, where JSON rejects a number written with a decimal point, and binary round-trips infinities and NaN exactly, while JSON turns them into `null` and reads NaN.

A corrupt file returns a status and never crashes.
Every length is checked against the bytes that remain, and nesting is limited to 256 levels as in JSON ([Binary.cpp](../../Source/Reflect/Binary.cpp#L27)).
A schema whose struct contains itself by value is `MALFORMED`.
The object may be partly modified when reading fails.
All vectors of one binary read together allocate at most 1 GiB of elements; a file that asks for more is `MALFORMED`.
That is still much memory for a corrupt count to ask for, so check the size of untrusted files first.

You cannot map the file and use it in place:
strings and vectors are packed inline, and `ReadBinary` builds normal objects.
A run of structs whose memory equals their stored form is written and read as one copy.

## What the registry drives

- Inspector: `ui::BuildInspectorRows` and `ui::DrawInspector` ([Source/UI/Inspector.h](../../Source/UI/Inspector.h)) draw any tagged struct.
  Edits come back as byte records, which the undo tree ([Source/Undo](Undo.md)) records per field.
- Command line: `reflect::ParseCommandLine` and `reflect::CommandLineHelp` ([CommandLine.h](../../Source/Reflect/CommandLine.h)) turn an options struct into flags and `--help`.
  The editor and `prismlab_cli` use it.
- Settings and documents: `reflect::WriteJSON` and `reflect::ReadJSON` save and load versioned JSON.
  Unknown fields are skipped.
- Profile plots:
  `reflect::PlotStats` ([ProfileStats.h](../../Source/Reflect/ProfileStats.h)) records the `plot`-tagged fields of a statistics struct as profile counters once per frame.
- The application creates one `reflect::Registry`, registers each module with `MetaRegister_<target>`, finalizes it and passes it down.
  There is no global registry.

## Cache-line report

`reflect::CacheLineReport` ([CacheLines.h](../../Source/Reflect/CacheLines.h)) says from the type tables how the rows of each reflected struct use cache lines, with the rows back to back in an array that starts on a line boundary.
`prismlab_cli --cache-lines all` prints one line per struct: the row size, the lines per row, the rows per line, the share of rows that touch one line more than they need, and the bytes outside reflected members (padding and members that are not reflected).
`prismlab_cli --cache-lines render::` limits it to the names that hold the text and lists each field, with the elements per line of arrays and vectors.
`--cache-line-bytes 128` changes the line size from 64 B.
The program covers the modules it links (command line, material, renderer core, scene), and only structs tagged for reflection.

How the numbers are computed ([CacheLines.cpp](../../Source/Reflect/CacheLines.cpp#L79)): nothing is measured and no instance is needed, only `TypeInfo::m_Size`.

1. Lines per row is `ceil(size / line)`, the fewest lines one row can touch.
2. Row `i` starts at byte `i * size`.
   The starts repeat after `line / gcd(size, line)` rows, so only that many rows are examined.
3. A row "straddles" when it touches more lines than step 1 says.
   The share of straddling rows in one period is the percentage in the report.
4. Reflected bytes is the sum of the member sizes (a `std::vector` member counts as the vector object); the rest of the row is padding or members that are not reflected.

Worked example (arithmetic, not a measurement):
a 48-byte row on 64-byte lines has a period of 4 rows; rows 1 and 2 (bytes 48 to 95 and 96 to 143) each touch two lines, so half of the rows straddle.
Measured rows of the hot GPU structs are in [PERFORMANCE.md](../PERFORMANCE.md#layout-of-the-gpu-rows): for example `render::InstanceGPU` at 64 B is one line per row and 0.0 % straddling.

## Every build generates its code, cross builds too

The generated tables are not optional:
the inspector, the JSON and binary files, the command line, the settings file and
the material node catalogue all read them, and no hand-written fallback exists for any of them.
So a configure that has no metagen to run stops with an error that says how to get one
([Cmake/MetagenTool.cmake](../../Source/Reflect/Cmake/MetagenTool.cmake)).

The one hard case is a cross build to another operating system (the `android-*` and `ohos-*` presets).
metagen runs during the build, on the machine that builds; a metagen compiled by the Android compiler is an Android program and cannot run there.
The cross build therefore needs a second, small build first: metagen compiled for the build host.

```
  Tools/Toolchains.py host-metagen                          cmake --preset android-arm64
  ---------------------------------                         ------------------------------------------------
  Tools/Metagen  --(host compiler: cl, clang++ or g++)-->   METAGEN_EXECUTABLE = Tools/bin/metagen.exe
                                                            metagen_target(...) runs it on the tagged headers;
                                                            the NDK compiles the generated .meta.cpp files
```

- `python -I Tools/Toolchains.py host-metagen` builds `Tools/Metagen` (Release, Ninja, no tests) into `build/host-tools/Metagen/<compiler preset>`, copies the program to `Tools/bin/metagen` (`metagen.exe` on Windows) and prints that path.
  It tries MSVC, then clang++, then MinGW g++ on Windows (`c++` elsewhere), and uses the first that builds.
  A second call returns the `Tools/bin` copy without building when it is newer than the sources of metagen.
- `Tools/Check.py`, `Tools/Toolchains.py run <cross preset> -- ...` and `Tools/Android.py` call it before they configure.
  The cross presets read the result from the environment variable `PRISMLAB_HOST_METAGEN` into the cache variable `METAGEN_EXECUTABLE`; `Android.py` passes `-DMETAGEN_EXECUTABLE=...` to Gradle's CMake run.
- By hand: `cmake --preset android-arm64 -DMETAGEN_EXECUTABLE=<the printed path>`.
- Without it, and without a current `Tools/bin/metagen` (a build without tests uses that copy), the configure stops with `cross-compiling to Android needs metagen built for this host ...`; a `METAGEN_EXECUTABLE` that does not exist and a missing `Tools/Metagen` folder stop it too.
- `Tools/Check.py` proves the generated code reached the cross build:
  its smoke step for `android-*` and `ohos-*` reads the symbols of `libprismlab_material.a` with the build's own `llvm-nm` and requires the generated node catalogue registration (`MetaRegisterFile_prismlab_material_material_nodes`).

This is the way LLVM cross-compiles: its code generator `llvm-tblgen` also has to run during the build.
The CMake reference ([llvm.org/docs/CMake.html](https://llvm.org/docs/CMake.html)) describes `LLVM_TABLEGEN` as the full path to a native TableGen executable, "intended for cross-compiling", and `LLVM_NATIVE_TOOL_DIR` as a folder of executables for the build host; when either is set, LLVM builds no native version of those tools itself.
The cross-compiling guide ([HowToCrossCompileLLVM](https://llvm.org/docs/HowToCrossCompileLLVM.html)) describes the whole cross build with a host clang; it does not name the TableGen variables, which is why the CMake reference is the source for them.
Ours is the same idea with one generator: `METAGEN_EXECUTABLE` is our `LLVM_TABLEGEN`, and `Tools/Toolchains.py` is the separate native build, kept outside CMake so that every cross preset and the Gradle build share one host binary.

## Tests and benchmark

- `engine_reflect_tests_table` runs [Tests/ReflectTests.cpp](../../Source/Reflect/Tests/ReflectTests.cpp) against [Tests/ReflectTestTypes.h](../../Source/Reflect/Tests/ReflectTestTypes.h) and [Tests/ReflectTestNodes.meta](../../Source/Reflect/Tests/ReflectTestNodes.meta).
  It covers the registry, fields, attributes, records, JSON round trips, malformed JSON and hot reload.
  [Tests/ReflectBinaryTests.cpp](../../Source/Reflect/Tests/ReflectBinaryTests.cpp) covers the binary format: round trips, the version field, every truncation and single-bit change of a file.
  Schema changes go through the `Before` / `After` types of [Tests/ReflectBinaryTestTypes.h](../../Source/Reflect/Tests/ReflectBinaryTestTypes.h).
  Run with `ctest`.
- `engine_reflect_requires_metagen` ([Tests/Cmake/RequireMetagenTest.cmake](../../Source/Reflect/Tests/Cmake/RequireMetagenTest.cmake)) configures a small project around [Cmake/MetagenTool.cmake](../../Source/Reflect/Cmake/MetagenTool.cmake) three times: as a cross build without `METAGEN_EXECUTABLE`, with a `METAGEN_EXECUTABLE` that does not exist, and without `Tools/Metagen`.
  Each configure must fail with the message that says how to get a metagen.
- `ENGINE_REFLECT_BENCH=ON` builds [Bench/](../../Source/Reflect/Bench/), with the 200-struct fixture `Fixture200.h`, generated into the build folder at build time by `engine_reflect_make_fixture` ([Bench/MakeFixture.cpp](../../Source/Reflect/Bench/MakeFixture.cpp)): the file is not committed, and an unchanged fixture is not rewritten, so it does not rebuild the benchmark.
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
4. Run `engine_reflect_tests_table --test-case="binary:*"`:
   all pass, including the case that changes every bit of a file in turn.
5. Configure a cross build without the host tool:
   `cmake --preset android-arm64` in a shell where `PRISMLAB_HOST_METAGEN` is not set and `Tools/bin/metagen` is missing or older than its sources.
   It stops with `cross-compiling to Android needs metagen built for this host`.
   `python -I Tools/Toolchains.py run android-arm64 -- cmake --preset android-arm64` builds the host metagen first and configures.
6. Write `int* m_P;` into a tagged struct: the build stops with `ReflectTestTypes.h:<line>:<col>: error: pointer and reference members cannot be reflected ...`.
