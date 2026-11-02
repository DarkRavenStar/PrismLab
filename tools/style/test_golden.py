"""Golden test for .clang-format: examples/*.cpp formatted must equal expected/*.cpp, and expected/ must be dry-run clean.
Usage: python -I test_golden.py [--update]   (--update rewrites expected/ from the current config; review the diff)."""
import pathlib
import subprocess
import sys

HERE = pathlib.Path(__file__).resolve().parent
CLANG_FORMAT = "clang-format"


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
