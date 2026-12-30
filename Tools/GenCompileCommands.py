# Tools/GenCompileCommands.py
# Generates compile_commands.json at the repository root without creating a Build/ folder inside the repo.
#
# How it works:
#   - Fetches the submodules when they are missing.
#   - Then runs CMake configure in an out-of-tree directory, one per checkout path.
#   - Or copies from an existing build directory via --from-build.
#
# Usage:
#   python -IB Tools/GenCompileCommands.py                  # out-of-tree configure (msvc on Windows, else linux-gcc)
#   python -IB Tools/GenCompileCommands.py --preset window  # explicit CMake preset
#   python -IB Tools/GenCompileCommands.py --from-build Build/MSVC
#   python -IB Tools/GenCompileCommands.py --if-stale       # does nothing while the file is newer than every CMake file
#   python -IB Tools/GenCompileCommands.py --selftest
import sys

sys.dont_write_bytecode = True

import argparse  # noqa: E402  (the line above must run before any import)
import hashlib  # noqa: E402
import importlib.util  # noqa: E402
import json  # noqa: E402
import os  # noqa: E402
import pathlib  # noqa: E402
import re  # noqa: E402
import subprocess  # noqa: E402
import tempfile  # noqa: E402

# The tools share Tools/ToolCommon.py. Isolated mode (python -I) keeps this folder off sys.path, so it is loaded by path (the
# same five lines as in Tools/Check.py).
tool_common = sys.modules.get("ToolCommon")

if tool_common is None:
    _spec = importlib.util.spec_from_file_location("ToolCommon", pathlib.Path(__file__).resolve().with_name("ToolCommon.py"))
    tool_common = sys.modules["ToolCommon"] = importlib.util.module_from_spec(_spec)
    _spec.loader.exec_module(tool_common)

ROOT = pathlib.Path(__file__).resolve().parent.parent
# clangd takes the target from its own build when the command names none: Visual Studio's 32-bit clangd (VC/Tools/Llvm/bin)
# then reads 64-bit code as 32-bit and reports errors no compiler does. The compiler's folder names the real target.
COMPILER_WITH_TARGET = re.compile(r'^(.*?[\\/](x64|arm64)[\\/](?:bin[\\/])?(?:cl|clang-cl)\.exe"?)(?=\s)', re.IGNORECASE)
SKIPPED_FOLDERS = {"Build", "Dist", "ThirdParty", "node_modules", ".git"}  # their CMake files are generated or not ours
TARGET_TRIPLES = {"x64": "x86_64-pc-windows-msvc", "arm64": "aarch64-pc-windows-msvc"}


def DefaultBuildDir(preset: str) -> pathlib.Path:
    base = pathlib.Path(tempfile.gettempdir()) / "prismlab-compile-db"
    # two clones with the same folder name must not share a CMake cache: CMake refuses a cache of another source folder
    checkout = hashlib.sha256(str(ROOT).encode()).hexdigest()[:8]

    return base / f"{ROOT.name}-{checkout}-{preset}"


def DefaultPreset() -> str:
    return "msvc" if os.name == "nt" else "linux-gcc"


def NameTargets(database: str) -> str:
    """The database with --target after every MSVC-style compiler whose folder says what it compiles for."""

    entries = json.loads(database)

    for entry in entries:
        if "command" in entry:
            entry["command"] = COMPILER_WITH_TARGET.sub(
                lambda match: f"{match[1]} --target={TARGET_TRIPLES[match[2].lower()]}", entry["command"]
            )

    return json.dumps(entries, indent=1) + "\n"


def CopyDatabase(sourceDir: pathlib.Path, destination: pathlib.Path) -> int:
    src = sourceDir / "compile_commands.json"

    if not src.is_file():
        print(f"gen_compile_commands: not found: {src}", file=sys.stderr)

        return 1

    destination.write_text(NameTargets(src.read_text(encoding="utf-8")), encoding="utf-8", newline="\n")
    print(f"gen_compile_commands: wrote {destination} ({src.stat().st_size} bytes)")

    return 0


def IsStale(database: pathlib.Path, root: pathlib.Path) -> bool:
    """True when the database is missing or older than a CMake file of this repository. Every source file is listed in a
    CMakeLists.txt, so a pull that adds, moves or removes one changes a CMake file too."""

    if not database.is_file():
        return True

    written = database.stat().st_mtime

    for folder, subfolders, files in os.walk(root):
        subfolders[:] = [name for name in subfolders if name not in SKIPPED_FOLDERS]

        for name in files:
            if name in ("CMakeLists.txt", "CMakePresets.json") or name.endswith(".cmake"):
                if os.path.getmtime(os.path.join(folder, name)) > written:
                    return True

    return False


def TestIsStale(folder: pathlib.Path) -> bool:
    cmake_file = folder / "Source" / "Core" / "CMakeLists.txt"
    cmake_file.parent.mkdir(parents=True)
    cmake_file.write_text("", encoding="utf-8")
    database = folder / "compile_commands.json"
    missing = IsStale(database, folder)
    database.write_text("[]", encoding="utf-8")
    os.utime(cmake_file, (1000, 1000))
    os.utime(database, (2000, 2000))
    newer = IsStale(database, folder)
    os.utime(cmake_file, (3000, 3000))
    older = IsStale(database, folder)

    return missing and not newer and older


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

        commands = [
            r"C:\VS\bin\Hostx64\x64\cl.exe  /nologo /TP a.cpp",
            r'"C:\Program Files\LLVM\x64\bin\clang-cl.exe" /c a.cpp',
            "/usr/bin/g++ -c a.cpp",
        ]

        named = [entry["command"] for entry in json.loads(NameTargets(json.dumps([{"command": command} for command in commands])))]

        expected = [
            r"C:\VS\bin\Hostx64\x64\cl.exe --target=x86_64-pc-windows-msvc  /nologo /TP a.cpp",
            r'"C:\Program Files\LLVM\x64\bin\clang-cl.exe" --target=x86_64-pc-windows-msvc /c a.cpp',
            "/usr/bin/g++ -c a.cpp",
        ]

        if named != expected:
            print(f"gen_compile_commands selftest: targets wrong: {named}", file=sys.stderr)

            return 1

        if not TestIsStale(tmpPath / "checkout"):
            print("gen_compile_commands selftest: --if-stale judges the age wrong", file=sys.stderr)

            return 1

        if CopyDatabase(tmpPath / "missing", dst) == 0:
            print("gen_compile_commands selftest: missing source should fail", file=sys.stderr)

            return 1

    print("gen_compile_commands selftest: ok")

    return 0


def Main(argv: list[str]) -> int:
    parser = argparse.ArgumentParser(description="Generate compile_commands.json at the repo root without creating a Build/ folder.")
    parser.add_argument("--preset", default=DefaultPreset(), help="CMake configure preset (default: msvc on Windows, linux-gcc elsewhere)")
    parser.add_argument("--build-dir", default="", help="Out-of-tree CMake configure directory")
    parser.add_argument("--from-build", default="", help="Copy compile_commands.json from an existing build folder")
    parser.add_argument(
        "--if-stale",
        action="store_true",
        help="Do nothing when compile_commands.json at the repo root is newer than every CMake file of the repository",
    )
    parser.add_argument("--selftest", action="store_true", help="Run self-test and exit")
    args, extra = parser.parse_known_args(argv)

    if args.selftest:
        return RunSelfTest()

    destination = ROOT / "compile_commands.json"

    if args.if_stale and not IsStale(destination, ROOT):
        return 0

    if args.from_build:
        return CopyDatabase(pathlib.Path(args.from_build).resolve(), destination)

    try:
        tool_common.fetch_missing_submodules()
    except subprocess.CalledProcessError as error:
        return error.returncode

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
