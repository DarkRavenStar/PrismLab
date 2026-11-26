# Engine/Reflect/Bench/measure.py
# Table-versus-template comparison numbers for tools/metagen/RUNTIME_VARIANTS.md: per compiler, a Release build of the
# engine with ENGINE_REFLECT_BENCH=ON, then for each variant the clean compile time of the generated fixture
# (Fixture200.meta.cpp, best of 3), its object size, the executable size, and the runtime lines of the bench.
#
# Usage (from any folder; a timing run: keep the machine otherwise idle):
#   python -I Engine/Reflect/Bench/measure.py [--compilers msvc,clang-cl,clang] [--out results.md]
# Needs tools/toolchains.py (repository root) for the compiler environments.
import argparse
import os
import subprocess
import sys
import time
from pathlib import Path

HERE = Path(__file__).resolve().parent
ENGINE = HERE.parent.parent
TOOLCHAINS = ENGINE.parent / "tools" / "toolchains.py"
COMPILERS = {"msvc": "cl", "clang-cl": "clang-cl", "clang": "clang++"}
COMPILE_REPEATS = 3


def run(preset, args, cwd):
    command = [sys.executable, "-I", str(TOOLCHAINS), "run", preset, "--", *args]
    return subprocess.run(command, cwd=cwd, capture_output=True, text=True)


def measure(preset):
    build = ENGINE / "build" / f"bench-{preset}"
    configure = ["cmake", "-S", str(ENGINE), "-B", str(build), "-G", "Ninja", "-DCMAKE_BUILD_TYPE=Release",
                 f"-DCMAKE_CXX_COMPILER={COMPILERS[preset]}", "-DENGINE_REFLECT_BENCH=ON", "-DENGINE_BUILD_TESTS=OFF",
                 # The fixture's generated file must be a translation unit of its own, not part of a batch file.
                 "-DREFLECT_METAGEN_BATCH_SIZE=1"]
    for step in (configure, ["cmake", "--build", str(build)]):
        result = run(preset, step, ENGINE)
        if result.returncode != 0:
            print(result.stdout[-3000:], result.stderr[-3000:])
            raise SystemExit(f"{preset}: {' '.join(step[:2])} failed")
    rows = {}
    for variant in ("table", "template"):
        target = f"engine_reflect_bench_{variant}"
        objects = list(build.rglob(f"{target}.dir/**/Fixture200.meta.cpp.obj")) + list(build.rglob(f"{target}.dir/**/Fixture200.meta.cpp.o"))
        if not objects:
            raise SystemExit(f"{preset}: object of the {variant} fixture not found")
        obj = objects[0]
        rel = obj.relative_to(build).as_posix()
        best = 1e9
        for _ in range(COMPILE_REPEATS):
            obj.unlink()
            t0 = time.perf_counter()
            result = run(preset, ["ninja", "-C", str(build), rel], ENGINE)
            elapsed = time.perf_counter() - t0
            if result.returncode != 0:
                raise SystemExit(f"{preset}: compile of {rel} failed\n{result.stdout[-2000:]}")
            best = min(best, elapsed)
        run(preset, ["cmake", "--build", str(build)], ENGINE)
        exe = next(build.rglob(f"{target}.exe"), None) or next(build.rglob(target), None)
        bench = subprocess.run([str(exe)], capture_output=True, text=True)
        lines = dict(line.split(" ", 1) for line in bench.stdout.strip().splitlines() if " " in line)
        rows[variant] = dict(compile=best, obj=obj.stat().st_size, exe=exe.stat().st_size, bench=lines, code=bench.returncode)
    return rows


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--compilers", default="msvc,clang-cl,clang")
    parser.add_argument("--out", default="")
    args = parser.parse_args()
    keys = ["register", "iterate", "lookup", "write", "read", "write_generic", "read_generic", "json_bytes", "roundtrip"]
    out = ["| compiler | variant | compile fixture (s) | fixture .obj (KB) | exe (KB) | " + " | ".join(keys) + " |",
           "|---|---|---|---|---|" + "---|" * len(keys)]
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


if __name__ == "__main__":
    main()
