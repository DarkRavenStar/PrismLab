# How metagen works

metagen reads reflection tags in C++ headers and records in `.meta` table files and writes registration code for `engine/reflect`.
Tag form: the tag on its own line above the declaration.
Numbers: [BENCHMARKS.md](BENCHMARKS.md) (tool speed), [RUNTIME_VARIANTS.md](RUNTIME_VARIANTS.md) (table versus template runtime).

## Design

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

- The macros expand to nothing ([engine/reflect/include/reflect/MetaTags.h](../../engine/reflect/include/reflect/MetaTags.h)); arguments are free-form `flag` or `key = value` items stored as strings.
- Known keys: `skip` (drop a member), `transient` (reflected, not serialised), `type = X` (the real type of an alias the registry cannot see). Everything else is for consumers (inspector, editor).
- Macro tags stand on their own line above the declaration; the comment-tag form below is preferred.

### Comment tags `//[[meta::...]]`

`Tokenize(..., commentTags = true)` turns a first-on-line `//[[ ... ]]` comment into a `COMMENT_TAG` token; `ParseHeader` turns the flag on only when `HasCommentTags` finds `//[[` in the text, so untagged headers still cost one pass.
`HeaderParser` reads the token where it reads a `META_*` identifier; both forms end up as the same `Attribute` lists, so the emitters and the runtime are unchanged.
The generated file checks each tag: the designators are assigned to a `meta::Property` (or `Struct`, `Enum`) object inside a `static_assert` lambda.
Consecutive `meta::property` lines above a member add up.

### Attribute syntax `[[meta::...]]` is not supported

Compiled with warnings as errors, `[[meta::...]]` attributes are diagnosed by every compiler in the matrix: MSVC (`C5030`), clang-cl, clang and zig (`-Wunknown-attributes`) and GCC (`-Wattributes`).
Only GCC (12+) can silence the `meta::` namespace alone (`-Wno-attributes=meta::`); on the other compilers the switch would also hide misspelled standard attributes (`[[nodiscrad]]`).
The tags are therefore macros that expand to nothing.

### HeaderParser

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
- Files are read with a plain `fread` of the whole file; for headers of a few KB, memory mapping would cost more system calls than it saves (BENCHMARKS.md has the cold numbers).
- Changed files go to a pool of `std::thread`s pulling from an atomic index (below 4 files everything runs inline: thread start-up costs more than parsing). The serial steps are the stat pass, the registry, the cache file, the depfile and the stamp.

### Runtime variants (both generated from the same parse)

- (a) **table**: plain arrays `reflect::FieldInfo { name, name hash, spelled element type, offset, element size, count, container, flags, vector ops, attributes }` and one `reflect::TypeInfo` per type. Field types are resolved by spelled name in `reflect::Finalize`, searching from the owner's namespace outwards like C++ lookup, with builtin aliases (`float`, `uint32_t`, `int`), and every element size is checked against the resolved type.
- (b) **template**: one type list per struct, `reflect::tmpl::Struct<T, "name", "ns", Attrs, Field<&T::m_X, "m_X", offsetof(T, m_X), flags, Attrs>...>`; templates deduce element type, container kind and sizes from the member pointer, type ids come from the compiler's type name (`TypeNameOf<T>`, with a `static_assert` that it equals the name metagen read), and per-type JSON writer/reader functions are unrolled by fold expressions.
- Both fill the same `TypeInfo` / `FieldInfo` tables, so all consumers (inspector, registry, generic JSON) work with either; the template variant adds per-type fast paths in `TypeInfo::m_WriteJson` / `m_ReadJson`.
- Selected per target (`VARIANT`) or by default (`REFLECT_METAGEN_VARIANT`). Measurements and when to choose which: [RUNTIME_VARIANTS.md](RUNTIME_VARIANTS.md).

## Known limits

- No base classes, templates or nested tagged types; reflect a base as a member.
- `offsetof` on types that are not standard-layout (a `std::string` member is enough with MSVC's library) is conditionally supported; every compiler in the matrix supports it for types without virtual base classes, and tagged types have no base classes at all (the parser rejects them), so the layout is fixed.
  Each generated file wraps its tables in `#pragma clang diagnostic push` / `ignored "-Winvalid-offsetof"` / `pop` (GCC: the same with `#pragma GCC`); user code keeps the warning. clang targeting MSVC does not define `__GNUC__`, so the clang branch is tested first (the first matrix run failed on exactly that).
  Non-standard-layout types are accepted (rejecting them would forbid `std::string` members), and offsets are compile-time constants because the template variant needs them as template arguments.
- Enum values are names only (values come from the compiler through `static_cast`); per-value attributes are not read yet.
- Field type resolution in the table variant needs the field's type to be reflected or builtin; aliases need `META_PROPERTY(type = Real)`.
- `TypeNameOf<T>` parses `__FUNCSIG__` / `__PRETTY_FUNCTION__`; verified on MSVC, clang-cl, clang, zig, GCC (MinGW and Linux) by the reflect tests (the `static_assert` in every template-variant table).
- There is no `--verify` mode: the generated code computes offsets with `offsetof` itself.
