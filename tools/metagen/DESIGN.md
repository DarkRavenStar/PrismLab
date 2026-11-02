# metagen design

metagen reads reflection tags in C++ headers and records in `.meta` table files and writes registration code for `engine/reflect`.
Tag form: the tag on its own line above the declaration.
Numbers: [BENCHMARKS.md](BENCHMARKS.md) (tool speed), [COMPARISON.md](COMPARISON.md) (table versus template runtime).

## 1. Prior art (short)

| System | How types are tagged | What is generated, where | What we take | What we avoid |
|---|---|---|---|---|
| Unreal Header Tool (UHT) [1][2][3] | `UCLASS()` / `USTRUCT()` / `UPROPERTY()` / `UENUM()` macros on their own line above the declaration; `GENERATED_BODY()` inside the type | `X.generated.h` (included last by the header itself) and `X.gen.cpp` with the registration (`Z_Construct_*` functions, deferred registration); UHT runs its own simplified C++ parser, no full preprocessor; rewritten in C# for UE 5.1 for speed | the tag form above the declaration (the user's pick), a separate generated `.cpp` per header, a simple parser that only reads tagged declarations, clear errors for what it cannot read | the `.generated.h` include in every reflected header (every header depends on generated output: a codegen change rebuilds every includer) and `GENERATED_BODY()` inside the type |
| RAD Debugger `metagen` with Metadesk [4][5] | data in `.mdesk` files: `@table` blocks and `@gen` templates, not C++ | C enums, string tables and arrays in `generated/*.meta.h/.c` | `.meta` table files for data that is not a C++ type (node catalogues), generated as plain arrays | a template language inside the data files (our consumers read the records at run time instead) |
| Handmade Hero introspection (days 206-208) [6] | `introspect(category:"...")` macro in front of a struct | a small tokenizer program writes `members_of_<Type>[]` arrays of `{ type, name, offset }` | variant (a): plain arrays of field descriptors with `offsetof` | parsing everything: we parse only tagged declarations |
| Kaigen [7] | not documented | not documented | nothing yet | - |
| C++26 static reflection (P2996) [8] | none: the compiler sees the types | everything at compile time | the long-term replacement for both variants | not usable now: none of our seven compilers implements it |

Kaigen: the public documentation (checked 2026-11-01) lists "Reflection and data" as "soon"; the pages that exist show macro-annotated entity store systems (`entities_system(...)` with `EntityIn(...)` / `EntityInOut(...)` access declarations) but not how component types are declared or reflected.

## 2. Decisions

### Tags (reference engine style)

```cpp
META_STRUCT(component, inspect)          // own line, above the declaration
struct Transform
{
    META_PROPERTY(ui.drag, min = 0.01f)  // own line, above the member; members are reflected by default
    f32 m_Scale = 1.0f;
};
META_ENUM()
enum class SocketType : u8 { FLOAT, VECTOR, COLOR, };
```

- The macros expand to nothing ([engine/reflect/include/reflect/meta.h](../../engine/reflect/include/reflect/meta.h)); arguments are free-form `flag` or `key = value` items stored as strings.
- Known keys: `skip` (drop a member), `transient` (reflected, not serialised), `type = X` (the real type of an alias the registry cannot see). Everything else is for consumers (inspector, editor).
- An earlier form (`struct META_STRUCT(...) Transform`, `META_PROPERTY` after the field) is not accepted: there is one form.

### Attribute syntax `[[meta::...]]`: tested, not supported

Test: `struct [[meta::component, meta::inspect]] Transform { [[meta::ui(drag), meta::min(0.01f)]] float m_Scale; };` plus an attributed enum, compiled with each matrix compiler at the project's warning level (2026-11-01).

| Compiler | Result with warnings as errors | Per-namespace suppression |
|---|---|---|
| MSVC 19.40 (`/W4 /WX`) | C5030 "attribute [[meta::...]] is not recognized" for every attribute | none; only `/wd5030` (all unknown attributes) |
| clang-cl, clang 19.1.5, zig 0.13 (clang 18) | `-Wunknown-attributes` errors | none; only `-Wno-unknown-attributes` (all) |
| GCC 16.2 (MinGW), GCC 13.3 (WSL) | `-Wattributes` "scoped attribute directive ignored" | yes: `-Wno-attributes=meta::` (GCC 12+) |

Only GCC can silence our namespace alone; on the other front ends the switch would also hide misspelled standard attributes (`[[nodiscrad]]`).
So attributes are not supported: the condition "clean or suppressible per-namespace" fails on MSVC and every clang.
If a future compiler accepts unknown scoped attributes silently (C++26 P2996 annotations are a different syntax, `[[=value]]`), the parser can learn the form in `ParseTaggedStruct` without changing the generated code.

### Parser

- Per file, independent of every other file: a `memchr`-driven search for `META_` decides whether the file has tags at all (untagged headers cost one pass of libc's vectorised `memchr`); only then the whole file is tokenised (comments and strings skipped, so `META_` inside them is not a tag), and namespaces are tracked by brace matching.
- Only tagged declarations are parsed. Member declarations are split at top-level `;`; functions (a top-level `(` before any `=`, operator names, constructor initialiser lists) and nested types are walked over.
- Rejected with a line-numbered error, never guessed: a tag at the end of the file, a tag followed by a macro or a preprocessor line, templates, base classes, nested tagged types, tags inside functions, anonymous namespaces, pointer/reference/const/bit-field members, several members in one declaration, template member types other than `std::vector` / `std::array`, `#if` inside a tagged body, unknown `META_*` tags (typos).
  Every case has a file in [tests/malformed](tests/malformed).
- No preprocessor, no includes, no AST: a member's C++ type is never interpreted by metagen. The generated code uses `sizeof` / `decltype` on the member itself, so a type spelled relative to a namespace inside the header still compiles in the generated file.

### Outputs and the build

- `<stem>.meta.cpp` per input (also for untagged inputs, so CMake knows every output at configure time), plus `<target>.registry.meta.cpp` with `MetaRegister_<target>(reflect::Registry&)` calling each file's function. No generated header is needed by users: nothing generated is included from a header, so there is no header cascade and a hot-reloaded module simply calls its register function again (same id replaces the old tables).
- Registration is an explicit call, not static constructors: static-library object files without referenced symbols are dropped by the linker, and an explicit call has a defined order.
- Generated text holds no line numbers of types (an edit above a type does not rewrite the file) and no absolute paths when an include root is given (golden files are stable).
- CMake: `metagen_target(<target> HEADERS ... [TABLES ...] [VARIANT ...])` ([engine/reflect/cmake/Metagen.cmake](../../engine/reflect/cmake/Metagen.cmake)): one custom command per target, OUTPUT = a stamp touched on every run, BYPRODUCTS = the generated files, which metagen rewrites only when their bytes change (Ninja `restat`: touching a header reruns metagen in milliseconds and recompiles only what changed), a depfile, inputs through a response file written only when the list changes.
- metagen is built in the same tree with the same compiler (`add_subdirectory` from `engine/reflect`), so the seven host presets of the matrix build it and run its tests; a cross build to another OS (the `android-*` presets) cannot run a target binary, so it needs a host `METAGEN_EXECUTABLE`; without one, reflection codegen and its tests are left out of that build (the android rows build the rest).

### Cache and threads

- Cache manifest `<target>.metagen-cache` in the output folder: header line with tool version + options hash, then `hash size mtime path` per input.
- Warm path per input: one `stat`; equal size and modification time and an existing output = hit, nothing read. A touched but unchanged file is read and hashed (8 bytes per step, not FNV's one byte) and still hits. Only changed files are parsed.
- Plan 6.1 says "memory-mapped" reads: plain `fread` of the whole file is used instead; for headers of a few KB mapping costs more system calls than it saves (BENCHMARKS.md has the cold numbers).
- Changed files go to a pool of `std::thread`s pulling from an atomic index (below 4 files everything runs inline: thread start-up costs more than parsing). The serial steps are the stat pass, the registry, the cache file, the depfile and the stamp.

### Runtime variants (both generated from the same parse)

- (a) **table**: plain arrays `reflect::FieldInfo { name, name hash, spelled element type, offset, element size, count, container, flags, vector ops, attributes }` and one `reflect::TypeInfo` per type. Field types are resolved by spelled name in `reflect::Finalize`, searching from the owner's namespace outwards like C++ lookup, with builtin aliases (`float`, `uint32_t`, `int`), and every element size is checked against the resolved type.
- (b) **template**: one type list per struct, `reflect::tmpl::Struct<T, "name", "ns", Attrs, Field<&T::m_X, "m_X", offsetof(T, m_X), flags, Attrs>...>`; templates deduce element type, container kind and sizes from the member pointer, type ids come from the compiler's type name (`TypeNameOf<T>`, with a `static_assert` that it equals the name metagen read), and per-type JSON writer/reader functions are unrolled by fold expressions.
- Both fill the same `TypeInfo` / `FieldInfo` tables, so all consumers (inspector, registry, generic JSON) work with either; the template variant adds per-type fast paths in `TypeInfo::m_WriteJson` / `m_ReadJson`.
- Selected per target (`VARIANT`) or by default (`REFLECT_METAGEN_VARIANT`). Verdict and numbers: [COMPARISON.md](COMPARISON.md).

## 3. Known limits (v1)

- No base classes, templates or nested tagged types; reflect a base as a member (base-class support is an open question).
- `offsetof` on types that are not standard-layout (a `std::string` member is enough with MSVC's library) is conditionally supported; every compiler in the matrix supports it for types without virtual base classes, and tagged types have no base classes at all (the parser rejects them), so the layout is fixed.
  Each generated file wraps its tables in `#pragma clang diagnostic push` / `ignored "-Winvalid-offsetof"` / `pop` (GCC: the same with `#pragma GCC`); user code keeps the warning. clang targeting MSVC does not define `__GNUC__`, so the clang branch is tested first (the first matrix run failed on exactly that).
  Alternatives considered: rejecting non-standard-layout types (would forbid `std::string` members, which the tests and node data need) and offsets from member pointers at run time (not a constant: the template variant needs offsets as template arguments).
- Enum values are names only (values come from the compiler through `static_cast`); per-value attributes are not read yet.
- Field type resolution in the table variant needs the field's type to be reflected or builtin; aliases need `META_PROPERTY(type = Real)`.
- `TypeNameOf<T>` parses `__FUNCSIG__` / `__PRETTY_FUNCTION__`; verified on MSVC, clang-cl, clang, zig, GCC (MinGW and Linux) by the reflect tests (the `static_assert` in every template-variant table).
- A `--verify` mode (cross-check offsets with a compiled `offsetof` test) is not needed: the generated code computes offsets with `offsetof` itself. The "compare with Clang's JSON AST" CI job is not built (whether such a job is wanted is an open question).

## Sources

1. Epic Games, "Unreal Header Tool": https://dev.epicgames.com/documentation/en-us/unreal-engine/unreal-header-tool-for-unreal-engine
2. Epic Games, "Reflection System in Unreal Engine" (UPROPERTY, UCLASS, generated.h): https://dev.epicgames.com/documentation/en-us/unreal-engine/reflection-system-in-unreal-engine
3. Epic Games, Unreal Engine 5.1 release notes (UHT ported to C#): https://dev.epicgames.com/documentation/en-us/unreal-engine/unreal-engine-5.1-release-notes
4. RAD Debugger, `src/metagen` (Metadesk-driven codegen): https://github.com/EpicGamesExt/raddebugger/tree/master/src/metagen
5. Metadesk: https://github.com/Dion-Systems/metadesk
6. Handmade Hero day 206, "Implementing Introspection": https://guide.handmadehero.org/code/day206/
7. Kaigen documentation: https://kaigen3d.com/docs/ and https://kaigen3d.com/docs/writing-applications (checked 2026-11-01)
8. P2996 "Reflection for C++26": https://wg21.link/p2996
