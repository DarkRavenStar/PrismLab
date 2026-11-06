# metagen

Reflection and table codegen for `engine/reflect`: reads `META_STRUCT` / `META_ENUM` / `META_PROPERTY` tags in C++ headers and `@kind Name { ... }` records in `.meta` files, writes one `<stem>.meta.cpp` per input plus `<target>.registry.meta.cpp`.
Why it looks like this: [HOW_IT_WORKS.md](HOW_IT_WORKS.md). Speed: [BENCHMARKS.md](BENCHMARKS.md). Runtime variants: [RUNTIME_VARIANTS.md](RUNTIME_VARIANTS.md).

## Usage in a CMake project (the normal way)

```cmake
# engine/reflect provides metagen_target() and builds metagen for the host in the same tree.
add_executable(my_app main.cpp)
metagen_target(my_app HEADERS src/components.h src/SceneTables.h TABLES data/nodes.meta)   # VARIANT table|template optional
```

```cpp
#include <reflect/Registry.h>
REFLECT_DECLARE_MODULE(my_app);                 // void MetaRegister_my_app(reflect::Registry&)

reflect::Registry& registry = reflect::GlobalRegistry();
MetaRegister_my_app(registry);                   // again after a hot reload: same ids replace the old tables
std::string errors;
if (!reflect::Finalize(registry, &errors)) { /* unresolved field types, size mismatches: one line each */ }
```

Tagging a header: see [engine/reflect/include/reflect/MetaTags.h](../../engine/reflect/include/reflect/MetaTags.h) (tags on their own line above the declaration; members are reflected by default; `META_PROPERTY(skip)`, `(transient)`, `(type = Real)`).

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
  --time                 one line: files, cache hits, parsed, written, errors, milliseconds
  -v, --verbose          print every written file
```

Exit codes: 0 ok, 1 stale outputs (`--check`), 2 errors. Errors are `path:line:col: error: message` (clickable in VS Code).

## Build, test, benchmark by hand

The VS Code tasks of the `tools` folder do not cover metagen yet; from a PowerShell terminal (the Terminal panel's shell), in the `tools/metagen` folder of the checkout:

```powershell
python -I ..\..\prismlab\tools\toolchains.py run msvc -- cmake --preset msvc
python -I ..\..\prismlab\tools\toolchains.py run msvc -- cmake --build --preset msvc
build\msvc\Release\metagen_tests.exe tests                       # golden, malformed, fuzz, driver
build\msvc\Release\metagen_tests.exe tests --update              # rewrite golden files, then review the git diff
build\msvc\Release\metagen_bench.exe --synthetic build\bench 100 # 100 synthetic headers: cold/warm/touched/per file
```

The runtime comparison of the two variants: `python -I engine/reflect/bench/measure.py` from the folder that holds the `engine` checkout (Release builds per compiler; hold the machine lock, it is a timing run).
Inside the engine and prismlab builds, `metagen_tests` and both `engine_reflect_tests_*` run with `ctest` on every matrix compiler.

## Make your own

- A new tag: a branch in `HeaderParser::Run` ([src/ParseHeader.cpp](src/ParseHeader.cpp)), a field in the model ([src/Metagen.h](src/Metagen.h)), a case in both emitters ([src/Emit.cpp](src/Emit.cpp)), a golden input in [tests/golden](tests/golden) and a malformed case in [tests/malformed](tests/malformed) (first line `// expect: <error text>`).
- A new `.meta` record kind needs no tool change: records are generic trees; the consumer reads them with `reflect::FindRecords(registry, "kind")`.
- Bump `TOOL_VERSION` in `Metagen.h` whenever the generated text changes for the same input: it is part of every cache key.

## Files

| File | What |
|---|---|
| [src/Lexer.cpp](src/Lexer.cpp) | tokenizer (comments skipped with memchr, raw strings, preprocessor lines as one token) |
| [src/ParseHeader.cpp](src/ParseHeader.cpp) | tags, namespaces, struct bodies, enums, errors |
| [src/ParseTable.cpp](src/ParseTable.cpp) | `.meta` records |
| [src/Emit.cpp](src/Emit.cpp) | table and template variants, records, registry |
| [src/Driver.cpp](src/Driver.cpp) | cache, thread pool, write-if-changed, depfile, stamp |
| [tests/TestMain.cpp](tests/TestMain.cpp) | golden, malformed, fuzz, driver tests |
| [bench/Bench.cpp](bench/Bench.cpp) | tool timings against the time budgets |
