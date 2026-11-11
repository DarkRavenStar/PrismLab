# engine/test: test frameworks

All tests move to [doctest](https://github.com/doctest/doctest) (MIT, v2.5.3, pinned commit in prismlab's `deps.tsv`).
`engine::test` (our 140-line `TEST_CASE` / `TEST_CHECK` registry) stays until every module is converted, then it goes.
Converted so far on main: `engine/core`, `engine/graph`, `engine/reflect` (`engine/jobs` on branch `perf/jobs-lockfree`).

## Migrating a module (about 10 minutes)

1. Convert the sources: `python -I engine/test/tools/convert_to_doctest.py <your test files>` (add `--dry-run` to preview).
   It rewrites `#include <test/TestFramework.h>` to `#include <doctest/doctest.h>`, `TEST_CASE(Name)` to `TEST_CASE("Name")`, `TEST_CHECK` to `CHECK`, `TEST_CHECK_MESSAGE` to `CHECK_MESSAGE`, `TEST_REQUIRE` to `REQUIRE`.
   A condition with `&&` or `||` becomes `CHECK((a && b))`, because doctest cannot decompose it.
   Split such a check into two when you want the operand values in the failure text.
   Keep it together when the second part depends on the first (a null check before a dereference).
2. In the module's `CMakeLists.txt` add `DOCTEST` to `engine_add_tests`: `engine_add_tests(engine_x_tests DOCTEST LIBS engine::x SOURCES ...)`.
   That links `engine::doctest` (doctest plus one shared `main`) instead of `engine::test`.
   Do not define your own `main` or `DOCTEST_CONFIG_IMPLEMENT`.
3. Build with `ENGINE_DOCTEST_DIR` set: the engine presets set it to `../thirdparty/doctest`, the copy the application build uses too.
4. Run the executable. It prints the number of test cases and assertions.
   `--help` lists the filters (`-tc=<name>`, `-ltc` to list), and `--reporters=junit` writes XML.
5. Useful features while you are there:
   - `CHECK(a == b)` prints both values.
   - `CHECK(x == doctest::Approx(1.0))` compares floats.
   - `SUBCASE("name")` shares setup.
   - `TEST_CASE_TEMPLATE` runs the same test over several types.
6. MSVC: `CHECK(stringView == "text")` fails with C2027 (undefined `std::basic_ostream`) because doctest prints the operand through `std::ostream`.
   Add `#include <ostream>` to that test file. MinGW and clang do not need it.
7. Anything that used `test::` functions directly (`RunAllTests`, `ReportFailure`) has no replacement and needs a rewrite. Nothing outside `engine/test` uses them today.

## Left to convert

`engine/graph`, `engine/jobs`, `engine/profile`, `engine/reflect`, `engine/ui`, `tools/metagen`, `tools/codeformat`, prismlab's `tests/` and the `source/*/tests`.
Each owner converts their own module.

## Where doctest comes from

`thirdparty/doctest` is a submodule of https://github.com/doctest/doctest.git, tag `v2.5.3` (commit `2d0a9359a60c51affe2a9bebb1be1dca47868151`), listed in `deps.tsv`.

## Legacy engine::test (deleted when the last module is converted)

```cmake
engine_add_tests(my_tests SOURCES a_tests.cpp b_tests.cpp LIBS engine::core)   # from cmake/EngineUtil.cmake; adds main and a CTest entry
```

```cpp
#include <test/TestFramework.h>

TEST_CASE(AddsNumbers)
{
    TEST_CHECK(1 + 1 == 2);                    // records a failure, test continues
    TEST_CHECK_MESSAGE(x > 0, "x must be positive");
    TEST_REQUIRE(ptr != nullptr);              // records a failure and returns from the test
}
```

Without `engine_add_tests`, link `engine::test` (it adds `TestMain.cpp`, so you do not write `main`).
Or call `test::RunAllTests(argc, argv)` yourself.

Command line of a test executable:

| Argument | Effect |
|---|---|
| none | run all tests in registration order |
| `<text>` | run tests whose name contains `<text>` |
| `--list` | print test names |

Output: one `[FAIL] name` line per failed test (preceded by `FAIL file:line: expression` per failed check) and a summary `N tests, F failed, T ms`.
The exit code is the number of failed tests (0 = pass).
Test bodies must be in files compiled directly into the executable (not a static library), or the linker drops them.
