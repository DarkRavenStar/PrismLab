# Source/Test: test framework

All unit tests use [doctest](https://github.com/doctest/doctest) (MIT, pinned commit in the `deps.tsv` of this repository); the GPU test programs have their own `main`.
There is no own test registry: the `engine::test` namespace holds only `MarkTestSkipped` and `EXIT_SKIPPED` ([TestSkip.h](../../Source/Test/TestSkip.h)).

## Writing tests

1. Add the sources to the module's `CMakeLists.txt`: `engine_add_tests(engine_x_tests LIBS engine::x SOURCES Tests/XTests.cpp)`.
   That links `engine::doctest` (doctest plus one shared `main`); do not define your own `main` or `DOCTEST_CONFIG_IMPLEMENT`.
2. `#include <doctest/doctest.h>`, then `TEST_CASE("Name") { CHECK(a == b); REQUIRE(ptr != nullptr); }`.
   A condition with `&&` or `||` needs a second pair of parentheses: `CHECK((a && b))`.
   Split it into two checks when you want the operand values in the failure text; keep it together when the second part depends on the first.
3. Build with `PRISMLAB_BUILD_TESTS` on: the root `CMakeLists.txt` then sets `ENGINE_DOCTEST_DIR` to the `ThirdParty/doctest` folder of `deps.tsv`, the copy the application build uses too.
4. Run the executable: it prints the number of test cases and assertions.
   `--help` lists the filters (`-tc=<name>`, `-ltc` to list), and `--reporters=junit` writes XML.
5. Useful: `CHECK(x == doctest::Approx(1.0))`, `SUBCASE("name")` for shared setup, `TEST_CASE_TEMPLATE` for several types.
6. MSVC: `CHECK(stringView == "text")` fails with C2027 (undefined `std::basic_ostream`); add `#include <ostream>` to that test file.
7. The exit code is 0 or 1, never the failure count (an exit code is taken modulo 256).
   A test that cannot run here calls `engine::test::MarkTestSkipped()` ([TestSkip.h](../../Source/Test/TestSkip.h)) before it returns; a run with a skip and no failure exits with 77.
   Give that executable `SKIP_RETURN_CODE 77` in its `CMakeLists.txt`, so CTest reports it as skipped (the whole executable, not the one test case).
   The GPU test programs skip (exit 77) when no device can be created; on a machine that has a GPU set the environment variable `PRISMLAB_REQUIRE_GPU=1` and a device that cannot be created prints `FAIL: no GPU device` and exits 1 instead (`render::gputest::CreateTestDevice`).
   `PRISMLAB_TIMING_CHECKS=1` turns on the speed comparison of `EditorMicrobenchmarkAt2000Nodes` in an optimized build (patched view faster than rebuild); without it the timings are printed and not asserted, because a loaded machine flips them.
8. Standalone tools (`Tools/Metagen`, `Tools/CodeFormat`) build their tests against the same copy through `TOOLS_DOCTEST_DIR` and define their own `main` through `DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN`.

## Where doctest comes from

`ThirdParty/doctest` is a submodule of https://github.com/doctest/doctest.git, pinned to commit `2d0a9359a60c51affe2a9bebb1be1dca47868151` in `deps.tsv`.
