# Table versus template: the two generated runtime variants

Both variants come from the same metagen parse of the same headers and fill the same `reflect::TypeInfo` / `FieldInfo` tables (design: [DESIGN.md](DESIGN.md), "Runtime variants").
(a) **table**: plain descriptor arrays with `offsetof`, field types resolved by spelled name in `reflect::Finalize`.
(b) **template**: one `reflect::tmpl::Struct<T, ..., Field<&T::m_X, ...>...>` type list per struct; templates deduce types and sizes from member pointers and unroll per-type JSON writer and reader functions.
Select per target with `metagen_target(... VARIANT table|template)`, or the default with the CMake cache variable `REFLECT_METAGEN_VARIANT`.

**Verdict: (a) table is the default.** It compiles about 3 times faster, makes object files 7 to 74 times smaller, reads in a debugger and in error messages as plain data, and the template variant's unrolled JSON code wins at most 13% at run time, often less than run-to-run noise. (b) stays selectable and tested on every compiler (`engine_reflect_tests_template`), for a module that serialises a lot and wants the last 10%.

## Measurements

[engine/reflect/bench](../../engine/reflect/bench): the same 200-struct fixture ([fixture_200.h](../../engine/reflect/bench/fixture_200.h), from `make_fixture.py`: 10 fields each, floats, ints, bool, string, nested struct, enum, fixed array, vector) built in both variants; `python -I engine/reflect/bench/measure.py` (Release, Ninja, best of 3 compiles and best of 5 runs), 2026-11-01, this PC, machine lock free.

| compiler | variant | compile fixture .meta.cpp (s) | fixture .obj (KB) | exe (KB) | register + Finalize | iterate 10k objects | lookup by name | write JSON 10k | read JSON 10k | write, generic walk | read, generic walk |
|---|---|---|---|---|---|---|---|---|---|---|---|
| msvc | table | 1.62 | 406 | 410 | 0.190 ms | 0.091 ms | 10.6 ns | 4.41 ms | 6.70 ms | 4.48 ms | 6.76 ms |
| msvc | template | 4.68 | 29919 | 846 | 0.017 ms | 0.097 ms | 10.5 ns | 4.30 ms | 6.14 ms | 4.49 ms | 6.63 ms |
| clang-cl | table | 1.63 | 382 | 420 | 0.149 ms | 0.092 ms | 10.2 ns | 3.54 ms | 6.33 ms | 3.46 ms | 6.36 ms |
| clang-cl | template | 5.42 | 2878 | 428 | 0.018 ms | 0.093 ms | 10.9 ns | 3.15 ms | 5.78 ms | 3.49 ms | 6.91 ms |
| clang | table | 1.61 | 386 | 432 | 0.152 ms | 0.092 ms | 9.8 ns | 3.50 ms | 6.20 ms | 3.50 ms | 6.11 ms |
| clang | template | 5.42 | 2760 | 813 | 0.018 ms | 0.092 ms | 9.4 ns | 3.06 ms | 5.55 ms | 3.35 ms | 6.20 ms |

JSON: 10 000 objects, 1.59 MB of text, written and read back equal in every row ("roundtrip ok"); "generic walk" is the same call with `JsonOptions::m_UseFastPaths = false`, i.e. the table interpreter, in both builds.
Iteration and lookup use the same `FieldInfo` arrays in both variants, so they cannot differ beyond noise; they are listed to show that.
MSVC's template object is 30 MB because every `Field<&T::m_X, "m_X", ...>` instantiation carries its long decorated name and its own COMDAT sections; clang keeps it at 2.8 MB. The linker throws most of it away (exe 846 KB versus 410 KB).

## Criteria

| Criterion | (a) table | (b) template |
|---|---|---|
| Run time: field iteration, lookup | same tables, same speed | same |
| Run time: JSON | interpreter over `FieldInfo` (a switch per field) | write 3% faster on MSVC, 11-13% on clang-cl and clang; read 8% faster on MSVC, 9-10% on clang-cl and clang: number formatting, string copies and vector growth dominate, not the per-field dispatch |
| Run time: registration | 0.15-0.19 ms for 203 types (200 fixture structs, `Vec3`, `Color`, `World`): names resolved and sizes checked in `Finalize` | 0.02 ms: ids precomputed; sizes are checked by the compiler instead |
| Compile time (200 structs) | 1.6 s on all three compilers | 4.7-5.4 s: three times longer, per header, on every rebuild of a changed header |
| Size | 0.4 MB object, small exe | 2.8-30 MB object, exe up to twice as large |
| Debugger | `FIELDS_rt__scene__Transform` is a plain array: watch it, read name, offset, type name per row; generic JSON code is one function to step through | the same tables exist at run time, but they are built inside `TypeStorage<Struct<...>>` whose name fills a screen; stepping into JSON goes through fold expressions and one instantiation per field |
| Error messages | metagen errors name the file and line; a wrong field type is a `Finalize` line ("rt::scene::Node::m_X: type 'Foo' is not reflected ...") at start-up | a wrong type fails at compile time (good), but as a template instantiation error several screens long; a type-name mismatch is a `static_assert` with a clear message |
| Readability of generated code | one row per field, column header comment, `offsetof` / `sizeof` visible | one compact type list per struct; readable only with [tmpl.h](../../engine/reflect/include/reflect/tmpl.h) in mind |
| Coupling | generated file needs `reflect.h` (and `vector_ops.h` for vectors) | needs `tmpl.h` (templates, `<tuple>`, `<array>`) in every generated file |
| Portability risk | `offsetof` on non-standard-layout types (warning silenced per file, see DESIGN.md) | the same, plus `TypeNameOf<T>` parsing `__FUNCSIG__` / `__PRETTY_FUNCTION__` (verified on all seven host compilers by a `static_assert` in every generated table) |

## When to pick (b)

A target that writes or reads large amounts of JSON in a hot loop and does not change its reflected headers often (the compile cost is paid on every change).
If serialisation speed becomes a real budget item, the better next step for both variants is a faster number formatter and a binary format over the same tables, not template unrolling.

## Re-measure

```powershell
python -I engine/reflect/bench/measure.py --compilers msvc,clang-cl,clang --out results.md
```

A timing run: run it while no build, game test or capture runs on the machine (the sessions use a machine-lock script for that). Build folders: `engine/build/bench-<compiler>`.
