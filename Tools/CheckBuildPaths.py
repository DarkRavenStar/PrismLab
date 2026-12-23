# Tools/CheckBuildPaths.py
# A released program must not name the folder it was built from.
"""Usage: python -I Tools/CheckBuildPaths.py <program>... [--root DIR]
       python -I Tools/CheckBuildPaths.py --selftest

Searches each program (an executable or a library) for the path of the repository it was built from (--root, default: this
checkout), with either slash and in any letter case, as 8-bit and as UTF-16 text. A Debug build keeps full paths and fails
here: give it Release programs.
--selftest checks the search on made-up bytes and reads no program.
Exit code 0 = no such path, 1 = found (each different one is listed), 2 = no program named, or one is missing.
"""

import argparse
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
SEPARATOR = r"[\\/]+"


def paths_in(data, root):
    """Every different path in `data` that starts with the folder `root`, sorted. A folder whose name only starts like the
    root's last one (prismlab-work beside prismlab) does not count."""
    parts = re.split(SEPARATOR, str(root).rstrip("\\/"))
    start = SEPARATOR.join(re.escape(part) for part in parts)
    pattern = re.compile(start + r"(?![\w.-])[ !#-~]*", re.IGNORECASE)
    # The second UTF-16 reading is for text that starts at an odd offset.
    texts = (data.decode("utf-8", "replace"), data.decode("utf-16-le", "replace"), data[1:].decode("utf-16-le", "replace"))
    return sorted({found for text in texts for found in pattern.findall(text)})


def selftest():
    windows = "C:\\work\\prismlab"
    wide = "\0C:\\work\\prismlab\\Source\\A.cpp\0".encode("utf-16-le")
    cases = (
        ("back slashes", windows, b"\0C:\\work\\prismlab\\Source\\A.cpp\0", 1),
        ("forward slashes, other letter case", windows, b"\0c:/Work/PrismLab/Source/A.cpp\0", 1),
        ("a POSIX folder", "/home/me/prismlab", b"\0/home/me/prismlab/Source/A.cpp\0", 1),
        ("the folder alone", windows, b"\0C:\\work\\prismlab\0", 1),
        ("UTF-16", windows, wide, 1),
        ("UTF-16 at an odd offset", windows, b"x" + wide, 1),
        ("a repository-relative path", windows, b"\0Source\\A.cpp\0.\\Source\\B.cpp\0", 0),
        ("a folder whose name only starts the same", windows, b"\0C:\\work\\prismlab-work-2\\A.cpp\0", 0),
    )
    failures = 0
    for name, root, data, expected in cases:
        found = paths_in(data, root)
        if len(found) != expected:
            print(f"selftest failed: {name}: {found}, expected {expected} path(s)")
            failures += 1
    print("CheckBuildPaths selftest: " + ("FAIL" if failures else "OK"))
    return 1 if failures else 0


def main():
    parser = argparse.ArgumentParser(description="Fails when a built program names the folder it was built from.")
    parser.add_argument("programs", nargs="*", type=Path, help="Release executables or libraries")
    parser.add_argument("--root", type=Path, default=ROOT, help="the checkout they were built from (default: this one)")
    parser.add_argument("--selftest", action="store_true", help="check this script's own judgements")
    options = parser.parse_args()
    if options.selftest:
        return selftest()
    missing = [str(program) for program in options.programs if not program.is_file()]
    if missing or not options.programs:
        reason = f"no such program: {', '.join(missing)}" if missing else "name a program, or use --selftest"
        print(f"CheckBuildPaths: {reason}")
        return 2
    root = options.root.absolute()
    failures = 0
    for program in options.programs:
        found = paths_in(program.read_bytes(), root)
        print(f"{program.name}: {len(found)} path(s) below {root}")
        for path in found:
            print(f"  {path}")
        failures += bool(found)
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
