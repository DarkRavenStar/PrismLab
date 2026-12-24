# How metagen works

This page is for anyone who changes metagen or wants to know why it is built this way.
metagen reads reflection tags in C++ headers and records in `.meta` table files and writes registration code for `Source/Reflect`.
How to use it is in [README.md](README.md); its speed is in [BENCHMARKS.md](BENCHMARKS.md).

Summary:

- Tags are comments (`//[[meta::...]]`) or macros that expand to nothing, on their own line above the declaration.
- Each header is parsed on its own, with no preprocessor and no AST.
- Outputs are plain generated `.cpp` files that fill a runtime table, so the build needs no generated header.
- A cache and a thread pool keep a warm run to a `stat` per input.

Sections: [design](#design), [outputs and the build](#outputs-and-the-build), [cache and threads](#cache-and-threads), [runtime tables](#runtime-tables), [known limits](#known-limits).

## Design

### Comment tags `//[[meta::...]]`

The syntax, the rules and the designators are in [README.md](README.md#tag-a-header); this section is how they are read.

`Tokenize(..., commentTags = true)` turns a first-on-line `//[[ ... ]]` comment into a `COMMENT_TAG` token.
`ParseHeader` turns the flag on only when `HasCommentTags` finds `//[[` in the text.
A header with neither comment tags nor macro tags is not tokenised at all.
`HeaderParser` reads the token where it reads a `META_*` identifier.
Both forms end up as the same `Attribute` lists, so the emitters and the runtime are unchanged.
The generated file checks each tag: the designators are assigned to a `meta::Property` (or `Struct`, `Enum`) object inside a `static_assert` lambda.
Consecutive `meta::property` lines above a member add up.

### Macro tags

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

- The macros expand to nothing ([Source/Reflect/MetaTags.h](../../Source/Reflect/MetaTags.h)).
- Arguments are free-form `flag` or `key = value` items stored as strings.
- Known keys:
  - `skip` drops a member.
  - `transient` reflects a member but does not serialise it.
  - `type = X` gives the real type of an alias the registry cannot see.
- Everything else is for consumers such as the inspector and the editor.
- Macro tags stand on their own line above the declaration.
- The comment-tag form above is preferred.

### Attribute syntax `[[meta::...]]` is not supported

Compiled with warnings as errors, `[[meta::...]]` attributes are diagnosed by every compiler in the matrix:

- MSVC: `C5030`
- clang-cl, clang and zig: `-Wunknown-attributes`
- GCC: `-Wattributes`

GCC 12 and later can silence the `meta::` namespace alone, with `-Wno-attributes=meta::`.
On the other compilers the switch would also hide misspelled standard attributes such as `[[nodiscrad]]`.
The tags are therefore macros that expand to nothing.

### HeaderParser

- Each file is handled independently of every other file.
- A pre-scan for `//[[` and `META_` decides whether the file has tags at all.
  Untagged headers cost only these text searches.
- Only then is the whole file tokenised.
  Comments and strings are skipped, so `META_` inside them is not a tag.
- Namespaces are tracked by brace matching.
- Only tagged declarations are parsed.
- Member declarations are split at top-level `;`.
- Functions and nested types are walked over.
  A function is recognised by a top-level `(` before any `=`, by operator names or by constructor initialiser lists.
- The thread-safety annotations `CORE_GUARDED_BY(...)`, `GUARDED_BY(...)` and `PT_GUARDED_BY(...)` behind a member's name are left out before that.
  Any other macro call there reads as a function, and the member is not reflected: `f32 m_A MACRO(b);` has the same shape as `API f32 Length(int count);`.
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
- Most cases have a file in [Tests/Malformed](../../Tools/Metagen/Tests/Malformed).
- There is no preprocessor, no includes and no AST.
  A member's C++ type is never interpreted by metagen.
  The generated code uses `sizeof` / `decltype` on the member itself.
  A type spelled relative to a namespace inside the header therefore still compiles in the generated file.

## Outputs and the build

- `<stem>.meta.cpp` per input, also for untagged inputs, so CMake knows every output at configure time.
- `<target>.registry.meta.cpp` with `MetaRegister_<target>(reflect::Registry&)`, which calls each file's function.
- Reflection users need no generated header.
  A hot-reloaded module simply calls its register function again, and the same id replaces the old tables.
- Registration is an explicit call, not static constructors.
  The linker drops static-library object files without referenced symbols.
  An explicit call also has a defined order.
- Generated text holds no line numbers of types, so an edit above a type does not rewrite the file.
- It holds no absolute paths when an include root is given, so golden files are stable.
- CMake: `metagen_target(<target> HEADERS ... [TABLES ...])` ([Source/Reflect/Cmake/Metagen.cmake](../../Source/Reflect/Cmake/Metagen.cmake)) creates one custom command per target.
  - OUTPUT is a stamp touched on every run.
  - BYPRODUCTS are the generated files.
    metagen rewrites them only when their bytes change.
  - With Ninja `restat`, touching a header reruns metagen in milliseconds and recompiles only what changed.
  - A depfile is used with supported generators.
  - The inputs go through a response file, written only when the list changes.
- metagen is built in the same tree with the same compiler, through `add_subdirectory` from `Source/Reflect`.
  Host builds can build it and run its tests.
- A cross build to another OS, such as the `android-*` presets, cannot run a target binary.
  It needs a host `METAGEN_EXECUTABLE`, which `Tools/Toolchains.py host-metagen` builds and the cross presets receive.
  Without one the configure stops: every build generates its code ([Reflect documentation](../Modules/Reflect.md), "Every build generates its code, cross builds too").

## Cache and threads

- Cache manifest `<target>.metagen-cache` in the output folder:
  header line with tool version + options hash, then `hash size mtime output-stem path` per input.
- Warm path per input: one `stat`.
  Equal size and modification time and an existing output of the same name count as a hit, and nothing is read.
  `--check` takes no hits: it generates every output and compares it with the file.
- A touched but unchanged file is read and hashed, 8 bytes per step instead of FNV's one byte, and still hits.
- Only changed files are parsed.
- Files are read with a plain `fread` of the whole file.
  BENCHMARKS.md has the cold numbers.
- Changed files go to a pool of `std::thread`s pulling from an atomic index.
  Below 4 files (`PARALLEL_MIN_FILES`) everything runs inline, because thread start-up costs more than parsing.
- The serial steps are the stat pass, the registry, the cache file, the depfile and the stamp.

## Runtime tables

- **Table**: plain arrays `reflect::FieldInfo { name, name hash, spelled element type, type id, offset, element size, count, container, flags, vector ops, attributes, attribute count, resolved type }` and one `reflect::TypeInfo` per type.
  Field types are resolved by spelled name in `reflect::FinalizeRegistry`.
  The search runs from the owner's namespace outwards like C++ lookup, with builtin aliases (`float`, `uint32_t`, `int`).
  Every element size is checked against the resolved type.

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
  Non-standard-layout types are accepted (rejecting them would forbid `std::string` members), and offsets are compile-time constants in the generated tables.
- Enum values are names only.
  The values come from the compiler through `static_cast`.
  Per-value attributes are not read yet.
- Field type resolution needs the field's type to be reflected or builtin.
  Aliases need `META_PROPERTY(type = Real)`.
- There is no `--verify` mode: the generated code computes offsets with `offsetof` itself.
