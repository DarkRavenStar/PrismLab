# Tools/Metagen/Bench/BuildBench/MeasureBuild.py
# Times a clean build and a one-header rebuild of the build_bench library for several BATCH_SIZE values (MSVC, Ninja,
# Release, every hardware thread). Run it from a Developer PowerShell (cl on PATH) while the machine is otherwise idle
# (with nothing else running). Results go to ../../BENCHMARKS.md.
#
# USAGE: python -I MeasureBuild.py <metagen_bench.exe> <work-dir> <count> <batch sizes, comma-separated>
#   e.g. python -I MeasureBuild.py ..\..\build\msvc\Release\metagen_bench.exe ..\..\build\build-bench 1000 1,16
import pathlib
import shutil
import subprocess
import sys
import time

HERE = pathlib.Path(__file__).resolve().parent


def run(command, cwd):
    start = time.time()
    result = subprocess.run(command, cwd=cwd, capture_output=True, text=True)
    if result.returncode != 0:
        print(" ".join(map(str, command)))
        print((result.stdout + result.stderr)[-3000:])
        sys.exit(1)
    return time.time() - start


def main():
    bench_exe, work, count, sizes = sys.argv[1], pathlib.Path(sys.argv[2]).resolve(), int(sys.argv[3]), sys.argv[4]
    corpus = work / "corpus"
    if not (corpus / "src").exists():
        # --synthetic writes the headers and runs its own benchmark; only the headers are used here.
        subprocess.run([bench_exe, "--synthetic", str(corpus), str(count)], capture_output=True, check=True)
    print(f"{count} synthetic headers, MSVC + Ninja, Release")
    print(f"{'batch size':>10} {'translation units':>18} {'clean build s':>14} {'one header edited s':>20}")
    for size in [int(s) for s in sizes.split(",")]:
        build = work / f"batch{size}"
        if build.exists():
            shutil.rmtree(build)
        run(
            [
                "cmake",
                "-S",
                str(HERE),
                "-B",
                str(build),
                "-G",
                "Ninja",
                "-DCMAKE_BUILD_TYPE=Release",
                "-DCMAKE_CXX_COMPILER=cl",
                f"-DBUILD_BENCH_SOURCE={corpus / 'src'}",
                f"-DBUILD_BENCH_BATCH_SIZE={size}",
            ],
            work,
        )
        # Engine libraries and metagen first, so the timed build is the reflected library alone.
        run(["cmake", "--build", str(build), "--target", "Metagen", "engine_reflect", "engine_core"], work)
        clean = run(["cmake", "--build", str(build), "--target", "build_bench"], work)
        objects = len(list(build.rglob("*.meta.cpp.obj")))
        header = corpus / "src" / "synthetic_7.h"
        text = header.read_text(encoding="utf-8")
        modified = text.replace("f64 m_H = 0.0;", "f64 m_H = 0.0;\n    f64 m_Edited = 0.0;", 1)
        if modified == text:
            sys.exit(f"error: expected edit target missing from {header}")
        header.write_text(modified, encoding="utf-8")
        try:
            edited = run(["cmake", "--build", str(build), "--target", "build_bench"], work)
        finally:
            header.write_text(text, encoding="utf-8")
        print(f"{size:>10} {objects:>18} {clean:>14.1f} {edited:>20.2f}")


if __name__ == "__main__":
    main()
