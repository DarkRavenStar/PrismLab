"""Golden test for .clang-format: examples/*.cpp formatted must equal expected/*.cpp, and expected/ must be dry-run clean.
Usage: python -I test_golden.py [--update]   (--update rewrites expected/ from the current config; review the diff).
Runs the clang-format of tools/toolchains.py find_clang_format, the one tools/check.py formats with; where this folder has no
tools beside it, the one on PATH."""
import importlib.util
import pathlib
import shutil
import subprocess
import sys

HERE = pathlib.Path(__file__).resolve().parent


def FindClangFormat():
    shared = HERE.parent / "tool_common.py"
    if not shared.is_file():
        return shutil.which("clang-format") or "clang-format"
    tool_common = sys.modules.get("tool_common")
    if tool_common is None:
        spec = importlib.util.spec_from_file_location("tool_common", shared)
        tool_common = sys.modules["tool_common"] = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(tool_common)
    return str(tool_common.load_tool("toolchains").find_clang_format() or "clang-format")


CLANG_FORMAT = FindClangFormat()


def Format(path):
    return subprocess.run([CLANG_FORMAT, f"--style=file:{HERE / '.clang-format'}", str(path)],
                          capture_output=True, check=True).stdout


def main():
    update = "--update" in sys.argv
    failures = 0
    for src in sorted((HERE / "examples").glob("*.cpp")):
        want = HERE / "expected" / src.name
        got = Format(src)
        if update:
            want.write_bytes(got)
        elif not want.exists() or want.read_bytes() != got:
            print(f"FAIL golden {src.name}")
            failures += 1
        else:
            print(f"ok   golden {src.name}")
        # The expected file must be a fixed point (formatting it changes nothing).
        r = subprocess.run([CLANG_FORMAT, f"--style=file:{HERE / '.clang-format'}", "--dry-run", "--Werror", str(want)],
                           capture_output=True)
        if r.returncode != 0:
            print(f"FAIL dry-run {want.name}")
            failures += 1
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
