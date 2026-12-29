# Tools/Style/TestGolden.py
"""Golden test for .clang-format: Examples/*.cpp formatted must equal Expected/*.cpp, and Expected/ must be dry-run clean.
Usage: python -I TestGolden.py [--update]   (--update rewrites Expected/ from the current config; review the diff).
Runs the clang-format of Tools/Toolchains.py find_clang_format, the one Tools/Check.py formats with; where this folder has no
tools beside it, the one on PATH."""

import importlib.util
import pathlib
import shutil
import subprocess
import sys

HERE = pathlib.Path(__file__).resolve().parent
CLANG_FORMAT_FILE = HERE.parents[1] / ".clang-format"  # the repository root's: the only copy


def FindClangFormat():
    shared = HERE.parent / "ToolCommon.py"

    if not shared.is_file():
        return shutil.which("clang-format") or "clang-format"

    tool_common = sys.modules.get("ToolCommon")

    if tool_common is None:
        spec = importlib.util.spec_from_file_location("ToolCommon", shared)
        tool_common = sys.modules["ToolCommon"] = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(tool_common)

    return str(tool_common.load_tool("Toolchains").find_clang_format() or "clang-format")


CLANG_FORMAT = FindClangFormat()


def Format(path):
    return subprocess.run([CLANG_FORMAT, f"--style=file:{CLANG_FORMAT_FILE}", str(path)], capture_output=True, check=True).stdout


def main():
    update = "--update" in sys.argv
    failures = 0

    for src in sorted((HERE / "Examples").glob("*.cpp")):
        want = HERE / "Expected" / src.name
        got = Format(src)

        if update:
            want.write_bytes(got)
        elif not want.exists() or want.read_bytes() != got:
            print(f"FAIL golden {src.name}")
            failures += 1
        else:
            print(f"ok   golden {src.name}")

        # The expected file must be a fixed point (formatting it changes nothing).
        r = subprocess.run([CLANG_FORMAT, f"--style=file:{CLANG_FORMAT_FILE}", "--dry-run", "--Werror", str(want)], capture_output=True)

        if r.returncode != 0:
            print(f"FAIL dry-run {want.name}")
            failures += 1

    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
