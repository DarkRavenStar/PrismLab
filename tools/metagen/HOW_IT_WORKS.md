# How metagen works

metagen reads reflection tags in C++ headers and records in `.meta` table files and writes registration code for `Engine/Reflect`.
Tag form: the tag on its own line above the declaration.
Numbers:

- [BENCHMARKS.md](BENCHMARKS.md): tool speed
- [RUNTIME_VARIANTS.md](RUNTIME_VARIANTS.md): table versus template runtime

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

- The macros expand to nothing ([Engine/Reflect/MetaTags.h](../../Engine/Reflect/MetaTags.h)).
- Arguments are free-form `flag` or `key = value` items stored as strings.
- Known keys:
  - `skip` drops a member.
  - `transient` reflects a member but does not serialise it.
  - `type = X` gives the real type of an alias the registry cannot see.
- Everything else is for consumers such as the inspector and the editor.
- Macro tags stand on their own line above the declaration.
- The comment-tag form below is preferred.

### Comment tags `//[[meta::...]]`

`Tokenize(..., commentTags = true)` turns a first-on-line `//[[ ... ]]` comment into a `COMMENT_TAG` token.
`ParseHeader` turns the flag on only when `HasCommentTags` finds `//[[` in the text.
Untagged headers are therefore never tokenised.
`HeaderParser` reads the token where it reads a `META_*` identifier.
Both forms end up as the same `Attribute` lists, so the emitters and the runtime are unchanged.
The generated file checks each tag: the designators are assigned to a `meta::Property` (or `Struct`, `Enum`) object inside a `static_assert` lambda.
Consecutive `meta::property` lines above a member add up.

### Attribute syntax `[[meta::...]]` is not supported

Compiled with warnings as errors, `[[meta::...]]` attributes are diagnosed by every compiler in the matrix:

- MSVC: `C5030`
- clang-cl, clang and zig: `-Wunknown-attributes`
- GCC: `-Wattributes`

Only GCC 12 and later can silence the `meta::` namespace alone, with `-Wno-attributes=meta::`.
On the other compilers the switch would also hide misspelled standard attributes such as `[[nodiscrad]]`.
The tags are therefore macros that expand to nothing.

### HeaderParser

- Each file is handled independently of every other file.
- A pre-scan for `//[[`, `META_` and the entity store marker names decides whether the file has tags at all.
  Untagged headers cost only these text searches.
- Only then is the whole file tokenised.
  Comments and strings are skipped, so `META_` inside them is not a tag.
- Namespaces are tracked by brace matching.
- Only tagged declarations are parsed.
- Member declarations are split at top-level `;`.
- Functions and nested types are walked over.
  A function is recognised by a top-level `(` before any `=`, by operator names or by constructor initialiser lists.
- Rejected with a line-numbered error, never guessed:
  - a tag at the end of the file
  - a tag followed by a macro or a preprocessor line
  - templates
  - base classes
  - nested tagged types
  - tags inside functions
  - anonymous namespaces
  - pointer/reference/const/bit-field members
  - several members in one declaration
  - template member types other than `std::vector` / `std::array`
  - `#if` inside a tagged body
  - unknown `META_*` tags (typos)
- Most cases have a file in [tests/malformed](tests/malformed).
- There is no preprocessor, no includes and no AST.
  A member's C++ type is never interpreted by metagen.
  The generated code uses `sizeof` / `decltype` on the member itself.
  A type spelled relative to a namespace inside the header therefore still compiles in the generated file.

### Outputs and the build

- `<stem>.meta.cpp` per input, also for untagged inputs, so CMake knows every output at configure time.
- `<target>.registry.meta.cpp` with `MetaRegister_<target>(reflect::Registry&)`, which calls each file's function.
- Reflection users need no generated header.
  Only a header with entity store markers includes a generated file, its `.category.inl`.
  A hot-reloaded module simply calls its register function again, and the same id replaces the old tables.
- Registration is an explicit call, not static constructors.
  The linker drops static-library object files without referenced symbols.
  An explicit call also has a defined order.
- Generated text holds no line numbers of types, so an edit above a type does not rewrite the file.
- It holds no absolute paths when an include root is given, so golden files are stable.
- CMake: `metagen_target(<target> HEADERS ... [TABLES ...] [VARIANT ...])` ([Engine/Reflect/Cmake/Metagen.cmake](../../Engine/Reflect/Cmake/Metagen.cmake)) creates one custom command per target.
  - OUTPUT is a stamp touched on every run.
  - BYPRODUCTS are the generated files.
    metagen rewrites them only when their bytes change.
  - With Ninja `restat`, touching a header reruns metagen in milliseconds and recompiles only what changed.
  - There is a depfile.
  - The inputs go through a response file, written only when the list changes.
- metagen is built in the same tree with the same compiler, through `add_subdirectory` from `Engine/Reflect`.
  The seven host presets of the matrix therefore build it and run its tests.
- A cross build to another OS, such as the `android-*` presets, cannot run a target binary.
  It needs a host `METAGEN_EXECUTABLE`, which `tools/toolchains.py host-metagen` builds and the cross presets receive.
  Without one the configure stops: every build generates its code ([Engine/Reflect/README.md](../../Engine/Reflect/README.md), "Every build generates its code, cross builds too").

### Cache and threads

- Cache manifest `<target>.metagen-cache` in the output folder: header line with tool version + options hash, then `hash size mtime path` per input.
- Warm path per input: one `stat`.
  Equal size and modification time and an existing output count as a hit, and nothing is read.
- A touched but unchanged file is read and hashed, 8 bytes per step instead of FNV's one byte, and still hits.
- Only changed files are parsed.
- Files are read with a plain `fread` of the whole file.
  For headers of a few KB, memory mapping would cost more system calls than it saves.
  BENCHMARKS.md has the cold numbers.
- Changed files go to a pool of `std::thread`s pulling from an atomic index.
  Below 4 files everything runs inline, because thread start-up costs more than parsing.
- The serial steps are the stat pass, the registry, the cache file, the depfile and the stamp.

### Runtime variants (both generated from the same parse)

- (a) **table**: plain arrays `reflect::FieldInfo { name, name hash, spelled element type, offset, element size, count, container, flags, vector ops, attributes }` and one `reflect::TypeInfo` per type.
  Field types are resolved by spelled name in `reflect::FinalizeRegistry`.
  The search runs from the owner's namespace outwards like C++ lookup, with builtin aliases (`float`, `uint32_t`, `int`).
  Every element size is checked against the resolved type.
- (b) **template**: one type list per struct, `reflect::tmpl::Struct<T, "name", "ns", Attrs, Field<&T::x, "x", offsetof(T, x), flags, Attrs>...>`.
  Templates deduce element type, container kind and sizes from the member pointer.
  Type ids come from the compiler's type name, `TypeNameOf<T>`, with a `static_assert` that it equals the name metagen read.
  Fold expressions unroll the per-type JSON writer and reader functions.
- Both fill the same `TypeInfo` / `FieldInfo` tables, so all consumers work with either.
  The consumers are the inspector, the registry and generic JSON.
  The template variant adds per-type fast paths in `TypeInfo::m_WriteJson` / `m_ReadJson`.
- The variant is selected per target with `VARIANT`, or by default with `REFLECT_METAGEN_VARIANT`.
- Measurements and when to choose which: [RUNTIME_VARIANTS.md](RUNTIME_VARIANTS.md).

## Known limits

- No base classes, templates or nested tagged types.
  Reflect a base as a member.
- `offsetof` on types that are not standard-layout is conditionally supported.
  With MSVC's library, a `std::string` member is enough to make a type non-standard-layout.
  Every compiler in the matrix supports it for types without virtual base classes.
  Tagged types have no base classes at all, because the parser rejects them, so the layout is fixed.
  Each generated file wraps its tables in `#pragma clang diagnostic push` / `ignored "-Winvalid-offsetof"` / `pop`.
  GCC gets the same with `#pragma GCC`.
  User code keeps the warning.
  clang targeting MSVC does not define `__GNUC__`, so the clang branch is tested first.
  Non-standard-layout types are accepted (rejecting them would forbid `std::string` members), and offsets are compile-time constants because the template variant needs them as template arguments.
- Enum values are names only.
  The values come from the compiler through `static_cast`.
  Per-value attributes are not read yet.
- Field type resolution in the table variant needs the field's type to be reflected or builtin.
  Aliases need `META_PROPERTY(type = Real)`.
- `TypeNameOf<T>` parses `__FUNCSIG__` / `__PRETTY_FUNCTION__`.
  The reflect tests exercise it on MSVC, clang-cl, clang, zig and GCC (MinGW and Linux).
  They rely on the `static_assert` in every template-variant table.
- There is no `--verify` mode: the generated code computes offsets with `offsetof` itself.
