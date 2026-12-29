# Source/Reflect/Bench/Measure.py
# Reflection benchmark measurements: per compiler, a Release build of the
# engine with ENGINE_REFLECT_BENCH=ON, then for each variant the clean compile time of the generated fixture
# (Fixture200.meta.cpp, best of 3), its object size, the executable size, and the runtime lines of the bench.
#
# Usage (from any folder; a timing run: keep the machine otherwise idle):
#   python -I Source/Reflect/Bench/Measure.py [--compilers msvc,clang-cl,clang] [--out results.md]
# Needs Tools/Toolchains.py (repository root) for the compiler environments.
import argparse
import subprocess
import sys
import time
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[2]  # the repository root (this file is Source/Reflect/Bench/Measure.py): the folder with the project() CMakeLists.txt
TOOLCHAINS = ROOT / "Tools" / "Toolchains.py"
FOLDER_NAMES = {"msvc": "MSVC", "clang-cl": "ClangCL", "clang": "Clang"}  # Build/Bench<name>
COMPILERS = {"msvc": "cl", "clang-cl": "clang-cl", "clang": "clang++"}
C_COMPILERS = {"msvc": "cl", "clang-cl": "clang-cl", "clang": "clang"}  # CMake refuses to mix the compiler families
COMPILE_REPEATS = 3


def run(preset, args, cwd):
    command = [sys.executable, "-I", str(TOOLCHAINS), "run", preset, "--", *args]

    return subprocess.run(command, cwd=cwd, capture_output=True, text=True)


def measure(preset):
    build = ROOT / "Build" / f"Bench{FOLDER_NAMES[preset]}"

    configure = [
        "cmake",
        "-S",
        str(ROOT),
        "-B",
        str(build),
        "-G",
        "Ninja",
        "-DCMAKE_BUILD_TYPE=Release",
        f"-DCMAKE_C_COMPILER={C_COMPILERS[preset]}",
        f"-DCMAKE_CXX_COMPILER={COMPILERS[preset]}",
        "-DENGINE_REFLECT_BENCH=ON",
        "-DPRISMLAB_BUILD_TESTS=OFF",
        "-DPRISMLAB_BUILD_APPS=OFF",  # ENGINE_BUILD_TESTS follows PRISMLAB_BUILD_TESTS
        # The fixture's generated file must be a translation unit of its own, not part of a batch file.
        "-DREFLECT_METAGEN_BATCH_SIZE=1",
    ]

    for step in (configure, ["cmake", "--build", str(build)]):
        result = run(preset, step, ROOT)

        if result.returncode != 0:
            print(result.stdout[-3000:], result.stderr[-3000:])
            raise SystemExit(f"{preset}: {' '.join(step[:2])} failed")

    rows = {}

    for variant in ("table",):
        target = f"EngineReflectBench{variant.capitalize()}"
        objects = list(build.rglob(f"{target}.dir/**/Fixture200.meta.cpp.obj")) + list(
            build.rglob(f"{target}.dir/**/Fixture200.meta.cpp.o")
        )

        if not objects:
            raise SystemExit(f"{preset}: object of the {variant} fixture not found")

        obj = objects[0]
        rel = obj.relative_to(build).as_posix()
        best = 1e9

        for _ in range(COMPILE_REPEATS):
            obj.unlink()
            t0 = time.perf_counter()
            result = run(preset, ["ninja", "-C", str(build), rel], ROOT)
            elapsed = time.perf_counter() - t0

            if result.returncode != 0:
                raise SystemExit(f"{preset}: compile of {rel} failed\n{result.stdout[-2000:]}")

            best = min(best, elapsed)

        run(preset, ["cmake", "--build", str(build)], ROOT)
        exe = next(build.rglob(f"{target}.exe"), None) or next(build.rglob(target), None)
        bench = subprocess.run([str(exe)], capture_output=True, text=True)
        lines = dict(line.split(" ", 1) for line in bench.stdout.strip().splitlines() if " " in line)
        rows[variant] = dict(compile=best, obj=obj.stat().st_size, exe=exe.stat().st_size, bench=lines, code=bench.returncode)

    return rows


def selftest():
    """The paths this script builds with exist: the CMake root (Source/ alone has no project()) and the toolchain launcher."""

    problems = []

    if not (ROOT / "CMakeLists.txt").is_file() or "project(" not in (ROOT / "CMakeLists.txt").read_text(encoding="utf-8"):
        problems.append(f"{ROOT} is not a CMake project root")

    if not TOOLCHAINS.is_file():
        problems.append(f"{TOOLCHAINS} not found")

    if not (ROOT / "Source" / "Reflect" / "Bench" / "CMakeLists.txt").is_file():
        problems.append("Source/Reflect/Bench/CMakeLists.txt not found below the root")

    print("measure selftest: " + ("; ".join(problems) if problems else "ok"))

    return 1 if problems else 0


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--selftest", action="store_true", help="check the folders this script builds in and exit; builds nothing")
    parser.add_argument("--compilers", default="msvc,clang-cl,clang")
    parser.add_argument("--out", default="")
    args = parser.parse_args()

    if args.selftest:
        return selftest()

    keys = ["register", "iterate", "lookup", "write", "read", "write_generic", "read_generic", "json_bytes", "roundtrip"]

    out = [
        "| compiler | variant | compile fixture (s) | fixture .obj (KB) | exe (KB) | " + " | ".join(keys) + " |",
        "|---|---|---|---|---|" + "---|" * len(keys),
    ]

    for preset in args.compilers.split(","):
        rows = measure(preset)

        for variant, r in rows.items():
            cells = [preset, variant, f"{r['compile']:.2f}", f"{r['obj'] / 1024:.0f}", f"{r['exe'] / 1024:.0f}"]
            cells += [r["bench"].get(k, "?") for k in keys]
            out.append("| " + " | ".join(cells) + " |")

        print("\n".join(out[-2:]), flush=True)

    text = "\n".join(out) + "\n"
    print(text)

    if args.out:
        Path(args.out).write_text(text, encoding="utf-8")

    return 0


if __name__ == "__main__":
    sys.exit(main())
