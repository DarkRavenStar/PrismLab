# engine/test: test frameworks

All tests move to [doctest](https://github.com/doctest/doctest) (MIT, v2.5.3, pinned commit in prismlab's `deps.tsv`).
`engine::test` (our 140-line `TEST_CASE` / `TEST_CHECK` registry) stays only until every module is converted, then it is deleted.
Converted so far on main: `engine/core`, `engine/entities`, `engine/graph`, `engine/reflect` (`engine/jobs` on branch `perf/jobs-lockfree`).

## Migrating a module (about 10 minutes)

1. Convert the sources: `python -I engine/test/tools/convert_to_doctest.py <your test files>` (`--dry-run` first if you like).
   It rewrites `#include <test/test.h>` to `#include <doctest/doctest.h>`, `TEST_CASE(Name)` to `TEST_CASE("Name")`, `TEST_CHECK` to `CHECK`, `TEST_CHECK_MSG` to `CHECK_MESSAGE`, `TEST_REQUIRE` to `REQUIRE`.
   A condition with `&&` or `||` becomes `CHECK((a && b))` (doctest cannot decompose it); split such a check into two when you want the operand values in the failure text, but only if the second does not depend on the first (a null check before a dereference stays together).
2. In the module's `CMakeLists.txt` add `DOCTEST` to `engine_add_tests`: `engine_add_tests(engine_x_tests DOCTEST LIBS engine::x SOURCES ...)`.
   That links `engine::doctest` (doctest plus one shared `main`) instead of `engine::test`; do not define your own `main` or `DOCTEST_CONFIG_IMPLEMENT`.
3. Build with `ENGINE_DOCTEST_DIR` set: the engine `window` preset sets it to `../prismlab/thirdparty/doctest`; prismlab passes its own `thirdparty/doctest`.
4. Run the executable: it prints the numbers of test cases and assertions; `--help` lists the filters (`-tc=<name>`, `-ltc` to list), `--reporters=junit` writes XML.
5. Gains to use while you are there: `CHECK(a == b)` now prints both values; `CHECK(x == doctest::Approx(1.0))` for floats; `SUBCASE("name")` for shared setup; `TEST_CASE_TEMPLATE` for the same test over several types.
6. MSVC: `CHECK(stringView == "text")` fails with C2027 (undefined `std::basic_ostream`) because doctest prints the operand through `std::ostream`; add `#include <ostream>` to that test file (MinGW and clang do not need it; found by the reflect conversion).
7. Anything that used `test::` functions directly (`RunAllTests`, `ReportFailure`) has no replacement and needs a rewrite; none exist outside `engine/test` today.

## Left to convert

`engine/entities`, `engine/graph`, `engine/jobs`, `engine/profile`, `engine/reflect`, `engine/ui`, `tools/metagen`, `tools/codeformat`, prismlab's `tests/` and the `source/*/tests`; each owner converts their own.

## What was downloaded (recorded 2026-11-02)

`git clone https://github.com/doctest/doctest.git` into `.tooling/doctest` of the workspace folder (8.1 MB with history), tag `v2.5.3` (commit `2d0a9359a60c51affe2a9bebb1be1dca47868151`); prismlab's `thirdparty/doctest` is a submodule of it, listed in `deps.tsv`.

## Legacy engine::test (deleted when the last module is converted)

```cmake
engine_add_tests(my_tests SOURCES a_tests.cpp b_tests.cpp LIBS engine::core)   # from cmake/EngineUtil.cmake; adds main and a CTest entry
```

```cpp
#include <test/test.h>

TEST_CASE(AddsNumbers)
{
    TEST_CHECK(1 + 1 == 2);                    // records a failure, test continues
    TEST_CHECK_MSG(x > 0, "x must be positive");
    TEST_REQUIRE(ptr != nullptr);              // records a failure and returns from the test
}
```

Without `engine_add_tests`: link `engine::test` (it adds `test_main.cpp`, so you do not write `main`), or call `test::RunAllTests(argc, argv)` yourself.

Command line of a test executable:

| Argument | Effect |
|---|---|
| none | run all tests in registration order |
| `<text>` | run tests whose name contains `<text>` |
| `--list` | print test names |

Output: one `[FAIL] name` line per failed test (preceded by `FAIL file:line: expression` per failed check) and a summary `N tests, F failed, T ms`.
The exit code is the number of failed tests (0 = pass).
Test bodies must be in files compiled directly into the executable (not a static library), or the linker drops them.
