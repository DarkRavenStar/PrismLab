# Tools/GenCompileCommands.py
# Generates compile_commands.json at the repository root without creating a build/ folder inside the repo.
# Runs CMake configure in an out-of-tree directory (or copies from an existing build directory via --from-build).
# Usage:
#   python -IB Tools/GenCompileCommands.py                  # out-of-tree configure (msvc on Windows, else linux-gcc)
#   python -IB Tools/GenCompileCommands.py --preset window  # explicit CMake preset
#   python -IB Tools/GenCompileCommands.py --from-build build/msvc
#   python -IB Tools/GenCompileCommands.py --selftest
import sys

sys.dont_write_bytecode = True

import argparse  # noqa: E402  (the line above must run before any import)
import os  # noqa: E402
import pathlib  # noqa: E402
import shutil  # noqa: E402
import subprocess  # noqa: E402
import tempfile  # noqa: E402

ROOT = pathlib.Path(__file__).resolve().parent.parent


def DefaultBuildDir(preset: str) -> pathlib.Path:
    base = pathlib.Path(tempfile.gettempdir()) / "prismlab-compile-db"
    return base / f"{ROOT.name}-{preset}"


def DefaultPreset() -> str:
    return "msvc" if os.name == "nt" else "linux-gcc"


def CopyDatabase(sourceDir: pathlib.Path, destination: pathlib.Path) -> int:
    src = sourceDir / "compile_commands.json"
    if not src.is_file():
        print(f"gen_compile_commands: not found: {src}", file=sys.stderr)
        return 1
    shutil.copyfile(src, destination)
    print(f"gen_compile_commands: wrote {destination} ({src.stat().st_size} bytes)")
    return 0


def RunSelfTest() -> int:
    with tempfile.TemporaryDirectory() as tmp:
        tmpPath = pathlib.Path(tmp)
        srcDir = tmpPath / "out"
        srcDir.mkdir()
        (srcDir / "compile_commands.json").write_text("[]\n", encoding="utf-8")
        dst = tmpPath / "compile_commands.json"
        if CopyDatabase(srcDir, dst) != 0 or dst.read_text(encoding="utf-8") != "[]\n":
            print("gen_compile_commands selftest: copy failed", file=sys.stderr)
            return 1
        if CopyDatabase(tmpPath / "missing", dst) == 0:
            print("gen_compile_commands selftest: missing source should fail", file=sys.stderr)
            return 1
    print("gen_compile_commands selftest: ok")
    return 0


def Main(argv: list[str]) -> int:
    parser = argparse.ArgumentParser(description="Generate compile_commands.json at the repo root without creating a build/ folder.")
    parser.add_argument("--preset", default=DefaultPreset(), help="CMake configure preset (default: msvc on Windows, linux-gcc elsewhere)")
    parser.add_argument("--build-dir", default="", help="Out-of-tree CMake configure directory")
    parser.add_argument("--from-build", default="", help="Copy compile_commands.json from an existing build folder")
    parser.add_argument(
        "--if-missing", action="store_true", help="Exit 0 immediately if compile_commands.json already exists at the repo root"
    )
    parser.add_argument("--selftest", action="store_true", help="Run self-test and exit")
    args, extra = parser.parse_known_args(argv)

    if args.selftest:
        return RunSelfTest()

    destination = ROOT / "compile_commands.json"
    if args.if_missing and destination.is_file():
        return 0
    if args.from_build:
        return CopyDatabase(pathlib.Path(args.from_build).resolve(), destination)

    buildDir = pathlib.Path(args.build_dir).resolve() if args.build_dir else DefaultBuildDir(args.preset)
    buildDir.mkdir(parents=True, exist_ok=True)
    toolchains = ROOT / "Tools" / "Toolchains.py"
    cmd = [
        sys.executable,
        "-IB",
        str(toolchains),
        "run",
        args.preset,
        "--",
        "cmake",
        "--preset",
        args.preset,
        "-B",
        str(buildDir),
        *extra,
    ]
    completed = subprocess.run(cmd, cwd=str(ROOT), check=False)
    if completed.returncode != 0:
        return completed.returncode
    return CopyDatabase(buildDir, destination)


if __name__ == "__main__":
    raise SystemExit(Main(sys.argv[1:]))
