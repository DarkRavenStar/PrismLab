# engine

Reusable C++20 engine modules for PrismLab and later projects, named after their subsystem (reference engine style): one folder per module, flat.
Each module has `include/<module>/...` and `src/`, a namespace of the same name, and a CMake target `engine::<module>`.
No project-wide prefix: the module name is the namespace.

| Target | Folder | Namespace | What |
|---|---|---|---|
| `engine::core` | [core](core/README.md) | `core::` | types, assert, log, Arena, Pool, HandlePool, ListSpan, StringPool, FNV-1a (names), XXH3 (byte ranges) |
| `engine::test` | [test](test/README.md) | `test::` | `TEST_CASE`, `TEST_CHECK`, runner (exit code = failed tests) |
| `engine::platform` | [platform](platform/README.md) | `platform::` | thread roles and core placement, system trace markers, thermal state, bundled assets, virtual memory, file change notification, crash files (Windows, Linux, Android, HarmonyOS) |
| `engine::profile` | [profile](profile/README.md) | `profile::` | zones, frame marks, plots; Chrome-trace JSON, optional Tracy |
| `engine::compress` | [compress](compress/README.md) | `compress::` | block-parallel compression on zstd (job system for the blocks, allocator for the contexts) |

Later modules: `jobs`, `graph`, `reflect`, `ui`.
The `u8 .. f64` aliases stay global (like reference engine's `uint32`); everything else lives in its module namespace.
Macros carry the module: `CORE_ASSERT`, `CORE_LOG_INFO`, `PROFILE_ZONE`, `PROFILE_FRAME`, `TEST_CASE`, `TEST_CHECK`.

## Build and test (Windows)

```
cmake --preset msvc          # also: clang-cl, linux-gcc (needs the MSVC environment on Windows: tools/vsdev.cmd)
cmake --build --preset msvc
ctest --preset msvc
```

FormatOptions: `ENGINE_BUILD_TESTS` (default ON when top level), `ENGINE_WARNINGS_AS_ERRORS` (ON), `ENGINE_TRACY_SOURCE_DIR` (empty = Tracy off).
`cmake/EngineUtil.cmake` offers `engine_target_warnings`, `engine_embed_manifest` (Windows `asInvoker` manifest) and `engine_add_tests` to consumers.
Style: [docs/style/README.md](../docs/style/README.md).
