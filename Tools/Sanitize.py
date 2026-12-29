# Tools/Sanitize.py
# Configures, builds and runs the stress and fuzz tests under AddressSanitizer, UBSan and ThreadSanitizer.
"""Usage:
  python -I Tools/Sanitize.py [--presets msvc-asan,linux-clang-asan-ubsan,linux-clang-tsan] [--allow-missing]

Options:
  --presets a,b,c
      The presets to run (see "Presets").

  --allow-missing
      A preset whose toolchain is missing does not fail.
      Without it, it FAILS.

  --selftest
      Checks the rule under "Excluded tests".

Presets:
  They are in CMakePresets.json, with flags in Cmake/Sanitizers.cmake.

  - msvc-asan: Windows MSVC, AddressSanitizer.
  - linux-clang-asan-ubsan and linux-clang-tsan: clang inside the WSL distribution the Linux presets use.

Per preset:
  Configure, build, then `ctest -L <label> --no-tests=error` once for stress and once for fuzz.
      The labels are set by engine_add_tests(... LABELS).
      One run per label: the MSVC preset runs through cmd, which reads a `|` in a pattern as a pipe.

Fibers:
  They run under sanitizers on supported POSIX backends.
  Windows ASan uses HELP (Source/Jobs/Fiber.h).

Excluded tests:
  Nothing is excluded by name.
  If EXCLUDED_TESTS is set, the run first checks that the pattern matches at least one test (`ctest -N -R`).
  It FAILS when it matches none: an exclusion that does nothing must not be printed as done.

Limits:
  Every command has a time limit.
  Not part of `Check.py --compilers all` (it is slow). `Check.py --sanitizers` calls this script.
  A UBSan finding aborts the test (-fno-sanitize-recover=undefined).

Exit code: the number of failed presets.
"""

import argparse
import importlib.util
import sys
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent

# The tools share Tools/ToolCommon.py. Isolated mode (python -I) keeps this folder off sys.path, so it is loaded by path (the same
# five lines open every tool; tool_common.load_tool loads the others).
tool_common = sys.modules.get("ToolCommon")

if tool_common is None:
    _spec = importlib.util.spec_from_file_location("ToolCommon", Path(__file__).resolve().with_name("ToolCommon.py"))
    tool_common = sys.modules["ToolCommon"] = importlib.util.module_from_spec(_spec)
    _spec.loader.exec_module(tool_common)

toolchains = tool_common.load_tool("Toolchains")
DEFAULT_PRESETS = toolchains.SANITIZER_PRESETS
SANITIZER_LABELS = ("stress", "fuzz")
EXCLUDED_TESTS = ""  # a ctest -E pattern; empty = nothing excluded. A non-empty pattern must match a test (see exclusion_matches)
TEST_TIMEOUT_SECONDS = 900  # per ctest test: sanitized code runs 2x to 15x slower
STEP_TIMEOUT_SECONDS = toolchains.STEP_TIMEOUT_SECONDS
# ASan: container-overflow checks need an instrumented standard library; SDL and other prebuilt DLLs are not instrumented.
ASAN_ENV = "ASAN_OPTIONS=detect_container_overflow=0:abort_on_error=0"
TSAN_ENV = "TSAN_OPTIONS=halt_on_error=1:second_deadlock_stack=1"


def exclusion_matches(listing, pattern):
    """True when `pattern` (a ctest regex) matches at least one test name in `ctest -N` output `listing`."""

    import re

    names = re.findall(r"^\s*Test\s+#\d+:\s+(\S+)", listing, flags=re.MULTILINE)

    return any(re.search(pattern, name) for name in names)


def selftest():
    listing = "Test #1: engine_jobs_tests\nTest #2: engine_core_tests\n"

    checks = (
        ("a pattern that matches a name", exclusion_matches(listing, "jobs"), True),
        ("a pattern that matches no test name", exclusion_matches(listing, "fiber|Fiber"), False),
        ("an empty listing matches nothing", exclusion_matches("", "jobs"), False),
    )

    failed = 0

    for text, got, want in checks:
        print(("ok   " if got == want else "FAIL ") + text)
        failed += got != want

    return failed


def run_preset(toolchains, preset, log_dir):
    """Returns (ok, summary line)."""

    info = toolchains.resolve(preset)

    if "tsan" not in preset:
        info.setdefault("env", {})["ASAN_OPTIONS"] = ASAN_ENV.split("=", 1)[1]
    else:
        info.setdefault("env", {})["TSAN_OPTIONS"] = TSAN_ENV.split("=", 1)[1]

    steps = [
        ("configure", "configure", ["cmake", "--preset", preset]),
        ("build", "build", ["cmake", "--build", "--preset", preset]),
    ]

    for label in SANITIZER_LABELS:
        test_command = ["ctest", "--preset", preset, "-L", label, "--no-tests=error", "--timeout", str(TEST_TIMEOUT_SECONDS), "-j", "4"]

        if EXCLUDED_TESTS:
            test_command += ["-E", EXCLUDED_TESTS]

        steps.append((f"test-{label}", "test", test_command))

    for name, kind, command in steps:
        if kind == "test" and info["wsl"]:
            command = ["env", ASAN_ENV if "tsan" not in preset else TSAN_ENV, *command]

        start = time.time()
        code, out = toolchains.invoke(preset, command, ROOT, info, STEP_TIMEOUT_SECONDS[kind])
        (log_dir / f"{preset}-{name}.log").write_text(out, encoding="utf-8")

        if code != 0:
            tail = "\n".join(out.strip().splitlines()[-15:])

            return False, f"{preset:<24}FAIL {name} (log {log_dir / (preset + '-' + name + '.log')}):\n{tail}"

        print(f"{preset}: {name} ok ({time.time() - start:.0f} s)", flush=True)

        if name == "build" and EXCLUDED_TESTS:
            code, listing = toolchains.invoke(preset, ["ctest", "--preset", preset, "-N"], ROOT, info, STEP_TIMEOUT_SECONDS["configure"])

            if code != 0 or not exclusion_matches(listing, EXCLUDED_TESTS):
                return False, f"{preset:<24}FAIL: the exclusion '{EXCLUDED_TESTS}' matches no test, so it would exclude nothing"

    excluded = f", excluded: {EXCLUDED_TESTS}" if EXCLUDED_TESTS else ", nothing excluded"

    return True, f"{preset:<24}PASS (ctest labels {', '.join(SANITIZER_LABELS)}{excluded})"


def main():
    parser = argparse.ArgumentParser(description="PrismLab sanitizer runs")
    parser.add_argument("--presets", default=",".join(DEFAULT_PRESETS))
    parser.add_argument("--allow-missing", action="store_true", help="a preset whose toolchain is missing prints SKIP instead of failing")
    parser.add_argument("--selftest", action="store_true", help="check the exclusion rule and exit")
    options = parser.parse_args()

    if options.selftest:
        return selftest()

    log_dir = ROOT / "Build" / "CheckLogs"
    log_dir.mkdir(parents=True, exist_ok=True)
    failed = 0

    for preset in filter(None, options.presets.split(",")):
        if preset not in toolchains.SANITIZER_PRESETS:
            sys.exit(f"unknown sanitizer preset {preset}; known: {', '.join(toolchains.SANITIZER_PRESETS)}")

        info = toolchains.resolve(preset)

        if not info["found"]:
            print(f"{preset:<24}{'SKIP' if options.allow_missing else 'MISSING'}: {info['detail']}")
            failed += 0 if options.allow_missing else 1
            continue

        ok, line = run_preset(toolchains, preset, log_dir)
        print(line)
        failed += 0 if ok else 1

    print(f"sanitize: {failed} preset(s) failed")

    return failed


if __name__ == "__main__":
    sys.exit(main())
