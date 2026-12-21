# Tools/TestMatrix.py
# Build and test the CMake option matrix (Tools/matrix.tsv): every row is configured, built and tested again.
"""Build and test one row (or every row) of the option matrix, Tools/matrix.tsv.

WHAT IT IS FOR
    The CMake options and compile-time switches (allocator mode, heap, profiler, SIMD fallback, job queue locks and
    method variants, metagen variants, build type) each change real code paths.
    One ctest of the default build covers only the defaults, so each row of Tools/matrix.tsv sets several of them and
    configures, builds and tests the whole tree again in build/matrix/<name>.

WHERE IT RUNS
    From the root of the checkout, in a folder you build in:
        python -I Tools/TestMatrix.py all
    A full matrix run takes long and uses the whole machine: start it from your own build runner and keep other builds off the machine meanwhile.
    The script writes only under build/matrix/ (one folder per row, <name>.log per row, memory-cap.cmake) and takes no lock itself.
    Each row uses the preset's compiler and environment (Tools/Toolchains.py, default window on Windows and linux-gcc on Linux),
    the per-test memory cap of Check.py (Tools/TestMemoryCap.py) and a ctest --timeout.

USAGES
    By hand, as above; before a merge that touches CMake options.

HOW TO USE
    python -I Tools/TestMatrix.py list                    print the rows
    python -I Tools/TestMatrix.py run NAME                configure, build and ctest one row (exit code: the failing step's)
    python -I Tools/TestMatrix.py all                     every row in turn; exit 1 if any failed, with a summary
    --dry-run      print the configure/build/test command of each row, run nothing
    --selftest     check the script itself (row parsing, command shape, containment under build/); builds nothing
    --preset NAME  toolchain preset of Tools/Toolchains.py (default window on Windows, linux-gcc on Linux)
    --jobs N       limits build parallelism (0 = all cores)
    Exit codes: 0 all passed (also dry run and selftest ok); 1 a row failed or a selftest check failed;
    2 bad usage, unknown row, or the toolchain is not installed; a single `run` returns the failing step's exit code.

EXTENDING
    A new toggle combination is one more line in Tools/matrix.tsv: name <TAB> what it covers <TAB> cmake arguments.
    Use option names that exist in the CMake files: cmake ignores a -D name nothing reads, and such a row tests nothing.
"""

import argparse
import importlib.util
import os
import shlex
import shutil
import sys
import tempfile
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
MATRIX_FILE = ROOT / "Tools" / "matrix.tsv"
MATRIX_BUILD_ROOT = ROOT / "build" / "matrix"  # every file this script writes is under here
DEFAULT_PRESET = "window" if os.name == "nt" else "linux-gcc"
TEST_TIMEOUT_SECONDS = 600  # ctest --timeout, as Tools/Check.py
STEP_TIMEOUT_SECONDS = {"configure": 1800, "build": 5400, "test": 3600}  # a hung step must not block the whole run
EXIT_BAD_USAGE = 2

# The tools share Tools/ToolCommon.py; isolated mode (python -I) keeps this folder off sys.path, so it is loaded by path.
tool_common = sys.modules.get("ToolCommon")
if tool_common is None:
    _spec = importlib.util.spec_from_file_location("ToolCommon", Path(__file__).resolve().with_name("ToolCommon.py"))
    tool_common = sys.modules["ToolCommon"] = importlib.util.module_from_spec(_spec)
    _spec.loader.exec_module(tool_common)


def read_rows(path=MATRIX_FILE):
    """{name: (what it covers, [cmake arguments])} from the TSV; comment and blank lines are skipped."""
    rows = {}
    with open(path, encoding="utf-8") as handle:
        for number, line in enumerate(handle, 1):
            line = line.rstrip("\r\n")
            if not line or line.startswith("#"):
                continue
            fields = line.split("\t")
            if len(fields) != 3:
                raise ValueError(f"{path}:{number}: expected 3 tab separated columns, got {len(fields)}")
            rows[fields[0]] = (fields[1], shlex.split(fields[2]))
    return rows


def memory_cap_cache_path():
    return MATRIX_BUILD_ROOT / "memory-cap.cmake"


def write_memory_cap_cache(limit_mb):
    """Writes the CMake initial-cache file that runs every test through Tools/TestMemoryCap.py (as Check.py); returns its path."""
    MATRIX_BUILD_ROOT.mkdir(parents=True, exist_ok=True)
    launcher = ";".join(
        [Path(sys.executable).as_posix(), "-I", (ROOT / "Tools" / "TestMemoryCap.py").as_posix(), "--limit-mb", str(limit_mb), "--"]
    )
    path = memory_cap_cache_path()
    path.write_text(
        f'set(CMAKE_TEST_LAUNCHER "{launcher}" CACHE STRING "memory cap launcher (Tools/TestMatrix.py)" FORCE)\n', encoding="utf-8"
    )
    return path


def row_steps(name, extra_args, preset, jobs, cache_file, path_converter=None):
    """[(step, command list)] of one row. All build output goes to build/matrix/<name>."""
    build_dir = (MATRIX_BUILD_ROOT / name).as_posix()
    if path_converter:
        build_dir = path_converter(build_dir)
    configure = ["cmake", "--preset", preset, "-B", build_dir]
    if cache_file:
        configure += ["-C", cache_file.as_posix()]
    configure += extra_args
    build = ["cmake", "--build", build_dir] + (["-j", str(jobs)] if jobs > 0 else [])
    # --no-tests=error: ctest exits 0 when nothing is registered, and a row that tests nothing must not pass.
    test = ["ctest", "--test-dir", build_dir, "--output-on-failure", "--timeout", str(TEST_TIMEOUT_SECONDS), "--no-tests=error"]
    return [("configure", configure), ("build", build), ("test", test)]


def start_row_log(log_path, dry_run):
    """One log per run of a row, not every run since the folder was made: a real run drops the old one, a dry run keeps it."""
    if not dry_run:
        log_path.unlink(missing_ok=True)


def run_row(name, rows, preset, jobs, dry_run, toolchains, info):
    if name not in rows:
        print("unknown row " + name + "; rows: " + ", ".join(rows))
        return EXIT_BAD_USAGE
    what, extra_args = rows[name]
    cache_file = None
    if os.name == "nt" and preset in toolchains.WINDOWS_PRESETS:
        cache_file = memory_cap_cache_path() if dry_run else write_memory_cap_cache(tool_common.load_tool("TestMemoryCap").DEFAULT_LIMIT_MB)
    print("== row " + name + ": " + what, flush=True)
    log_path = MATRIX_BUILD_ROOT / (name + ".log")
    build_dir = MATRIX_BUILD_ROOT / name
    if not dry_run and build_dir.exists():
        if build_dir.resolve().parent != MATRIX_BUILD_ROOT.resolve():
            raise SystemExit(f"TestMatrix.py: refusing to clear {build_dir}")
        shutil.rmtree(build_dir)
    start_row_log(log_path, dry_run)
    converter = toolchains.wsl_path if info and info["wsl"] else None
    for step, command in row_steps(name, extra_args, preset, jobs, cache_file, converter):
        print("== " + name + " " + step + ": " + " ".join(command), flush=True)
        if dry_run:
            continue
        started = time.time()
        code, output = toolchains.invoke(preset, command, ROOT, info, STEP_TIMEOUT_SECONDS[step])
        MATRIX_BUILD_ROOT.mkdir(parents=True, exist_ok=True)
        with open(log_path, "a", encoding="utf-8") as log:
            log.write("== " + step + ": " + " ".join(command) + "\n" + output + "\n")
        print(
            "   " + step + " exit code " + str(code) + " in " + str(int(time.time() - started)) + " s (log: " + log_path.as_posix() + ")",
            flush=True,
        )
        if code != 0:
            print("\n".join(output.splitlines()[-30:]))
            print("== row " + name + " failed at " + step + " with exit code " + str(code))
            return code
    print("== row " + name + (" (dry run)" if dry_run else " passed"))
    return 0


def selftest():
    """Checks without building: parsing, command shape, containment under build/. Returns 0 or 1."""
    failures = []

    def check(label, condition):
        print(("PASS " if condition else "FAIL ") + label)
        if not condition:
            failures.append(label)

    with tempfile.TemporaryDirectory() as folder:
        sample = Path(folder) / "m.tsv"
        sample.write_text('# comment\n\nrow-a\tfirst\t-DA=1 "-DB=two words"\nrow-b\tsecond\t-DC=ON\n', encoding="utf-8")
        rows = read_rows(sample)
        check("parses two rows", list(rows) == ["row-a", "row-b"])
        check("splits arguments like a shell", rows["row-a"][1] == ["-DA=1", "-DB=two words"])
        bad = Path(folder) / "bad.tsv"
        bad.write_text("only\ttwo\n", encoding="utf-8")
        try:
            read_rows(bad)
            check("rejects a row with 2 columns", False)
        except ValueError:
            check("rejects a row with 2 columns", True)
    real = read_rows()
    check("matrix.tsv has rows", len(real) > 0)
    for name, (_, extra) in real.items():
        steps = row_steps(name, extra, DEFAULT_PRESET, 0, None)
        target = (MATRIX_BUILD_ROOT / name).as_posix()
        check(
            name + ": configure, build, test, all under build/matrix",
            [s for s, _ in steps] == ["configure", "build", "test"] and all(target in " ".join(c) for _, c in steps),
        )
        check(name + ": every argument is a -D definition", all(a.startswith("-D") for a in extra))
    check("matrix root is under build/", MATRIX_BUILD_ROOT.parent == ROOT / "build")
    converted = row_steps("row", [], DEFAULT_PRESET, 0, None, lambda path: "/wsl/row")
    check("WSL build paths are converted", all("/wsl/row" in command for _, command in converted))
    with tempfile.TemporaryDirectory() as folder:
        stale = Path(folder) / "row.log"
        stale.write_text("== build: old run\n", encoding="utf-8")
        start_row_log(stale, True)
        check("a dry run keeps the old row log", stale.exists())
        start_row_log(stale, False)
        check("a real run starts the row log empty", not stale.exists())
        start_row_log(stale, False)
        check("starting a row log that does not exist is fine", not stale.exists())
    print("selftest: " + ("ok" if not failures else str(len(failures)) + " failed"))
    return 1 if failures else 0


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("action", nargs="?", choices=["list", "run", "all"])
    parser.add_argument("name", nargs="?")
    parser.add_argument("--jobs", type=int, default=0, help="build parallelism (0 = all cores)")
    parser.add_argument("--preset", default=DEFAULT_PRESET, help="toolchain preset of Tools/Toolchains.py (default: %(default)s)")
    parser.add_argument("--dry-run", action="store_true", help="print the commands of each row, run nothing (use with all or run NAME)")
    parser.add_argument("--selftest", action="store_true", help="check the script itself, build nothing")
    args = parser.parse_args()
    if args.selftest:
        return selftest()
    if args.action is None and args.dry_run:
        args.action = "all"
    if args.action is None:
        parser.error("give list, run NAME or all")
    rows = read_rows()
    if args.action == "list":
        for name, (what, extra) in rows.items():
            print(name + "\t" + what + "\t" + " ".join(extra))
        return 0
    if args.action == "run" and not args.name:
        parser.error("run needs a row name")
    toolchains = tool_common.load_tool("Toolchains")
    info = None
    if not args.dry_run:
        info = toolchains.resolve(args.preset)
        if not info["found"]:
            print(args.preset + ": " + info["detail"])
            return EXIT_BAD_USAGE
    names = [args.name] if args.action == "run" else list(rows)
    results = {name: run_row(name, rows, args.preset, args.jobs, args.dry_run, toolchains, info) for name in names}
    failed = [name for name, code in results.items() if code != 0]
    if args.action == "all":
        print(
            "== matrix: "
            + str(len(names) - len(failed))
            + " of "
            + str(len(names))
            + " rows passed"
            + ((", failed: " + ", ".join(failed)) if failed else "")
        )
    if args.action == "run":
        return results[args.name]
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
