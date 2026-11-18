# tools/sanitize.py
# Configures, builds and runs the stress and fuzz tests under AddressSanitizer, UBSan and ThreadSanitizer.
"""Usage: python -I tools/sanitize.py [--presets msvc-asan,linux-clang-asan-ubsan,linux-clang-tsan] [--allow-missing] [--keep-going]

Presets (CMakePresets.json, flags in cmake/Sanitizers.cmake): msvc-asan (Windows MSVC, AddressSanitizer),
linux-clang-asan-ubsan and linux-clang-tsan (clang inside the WSL distribution the Linux presets use).
Per preset: configure, build, then `ctest -L "stress|fuzz" --no-tests=error` (labels set by engine_add_tests(... LABELS)).
Tests whose name contains "fiber" are excluded: ASan and TSan need __sanitizer_start_switch_fiber / __tsan_switch_to_fiber
annotations around stack switches, which engine/jobs does not have yet (the exclusion is printed).
A preset whose toolchain is missing FAILS unless --allow-missing. Every command has a time limit. Not part of
`check.py --compilers all` (it is slow); `check.py --sanitizers` calls this script.
Exit code = number of failed presets. A UBSan finding aborts the test (-fno-sanitize-recover=undefined).
"""
import argparse
import importlib.util
import sys
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
DEFAULT_PRESETS = ("msvc-asan", "linux-clang-asan-ubsan", "linux-clang-tsan")
SANITIZER_LABELS = "stress|fuzz"
EXCLUDED_TESTS = "fiber|Fiber"  # until the fiber stack-switch annotations exist
TEST_TIMEOUT_SECONDS = 900  # per ctest test: sanitized code runs 2x to 15x slower
STEP_TIMEOUT_SECONDS = {"configure": 1800, "build": 5400, "test": 3600}
# ASan: container-overflow checks need an instrumented standard library; SDL and other prebuilt DLLs are not instrumented.
ASAN_ENV = "ASAN_OPTIONS=detect_container_overflow=0:abort_on_error=0"
TSAN_ENV = "TSAN_OPTIONS=halt_on_error=1:second_deadlock_stack=1"


def load_toolchains():
    spec = importlib.util.spec_from_file_location("toolchains", ROOT / "tools" / "toolchains.py")
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def run_preset(toolchains, preset, log_dir):
    """Returns (ok, summary line)."""
    info = toolchains.resolve(preset)
    steps = (
        ("configure", ["cmake", "--preset", preset]),
        ("build", ["cmake", "--build", "--preset", preset]),
        ("test", ["ctest", "--preset", preset, "-L", SANITIZER_LABELS, "-E", EXCLUDED_TESTS, "--no-tests=error",
                  "--timeout", str(TEST_TIMEOUT_SECONDS), "-j", "4"]),
    )
    for name, command in steps:
        if name == "test" and info["wsl"]:
            command = ["env", ASAN_ENV if "tsan" not in preset else TSAN_ENV, *command]
        start = time.time()
        code, out = toolchains.invoke(preset, command, ROOT, info, STEP_TIMEOUT_SECONDS[name])
        (log_dir / f"{preset}-{name}.log").write_text(out, encoding="utf-8")
        if code != 0:
            tail = "\n".join(out.strip().splitlines()[-15:])
            return False, f"{preset:<24}FAIL {name} (log {log_dir / (preset + '-' + name + '.log')}):\n{tail}"
        print(f"{preset}: {name} ok ({time.time() - start:.0f} s)", flush=True)
    return True, f"{preset:<24}PASS (ctest -L \"{SANITIZER_LABELS}\", excluded: {EXCLUDED_TESTS})"


def main():
    parser = argparse.ArgumentParser(description="PrismLab sanitizer runs")
    parser.add_argument("--presets", default=",".join(DEFAULT_PRESETS))
    parser.add_argument("--allow-missing", action="store_true", help="a preset whose toolchain is missing prints SKIP instead of failing")
    options = parser.parse_args()
    toolchains = load_toolchains()
    log_dir = ROOT / "build" / "check-logs"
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
