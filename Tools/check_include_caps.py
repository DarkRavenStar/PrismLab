# Tools/check_include_caps.py
"""No file of Source/ has more #include lines than Tools/include_caps.toml allows (compile time, design rule).

Usage: python -I Tools/check_include_caps.py [--selftest]
Counts the #include lines of every .h, .hpp, .cpp and .inl file below Source/ (not ThirdParty). A file over `max_includes` needs
a row in [allowed] and may not exceed it; a row above the file's real count is reported as well, so a fix lowers its row in the same
commit and the rows only shrink. This is the deterministic stand-in for a preprocessed-size cap: it needs no compiler and gives the
same answer on every machine; a preprocessed-line cap would need a build and is not part of this check.
--selftest first runs the check on fixtures (a file over the limit, a file over its row, a row above its count) and requires each
to be reported, then checks the real tree.
Exit code: 0 clean, 1 a file over its cap, a row above its count, or a failed self-test.
"""
import re
import sys
import tomllib
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
SUFFIXES = (".h", ".hpp", ".cpp", ".inl")
SKIPPED_PARTS = ("ThirdParty", "thirdparty")
INCLUDE_LINE = re.compile(r"^[ \t]*#[ \t]*include\b", re.MULTILINE)
BLOCK_COMMENT = re.compile(r"/\*.*?\*/", re.DOTALL)


def count_includes(text):
    return len(INCLUDE_LINE.findall(BLOCK_COMMENT.sub("", text)))


def problems(counts, limit, allowed):
    """Messages for {path: include count} against the limit and the {path: row} table; empty when all is in order."""
    found = []
    for path, count in sorted(counts.items()):
        row = allowed.get(path)
        if row is None and count > limit:
            found.append(f"{path}: {count} includes, the limit is {limit} (split the file or add a row to Tools/include_caps.toml)")
        elif row is not None and count > row:
            found.append(f"{path}: {count} includes, its row allows {row}")
        elif row is not None and count <= limit:
            found.append(f"{path}: {count} includes is within the limit {limit}: remove its row")
        elif row is not None and row > count:
            found.append(f"{path}: its row says {row} but the file has {count}: lower the row")
    for path in sorted(allowed):
        if path not in counts:
            found.append(f"{path}: a row for a file that does not exist: remove it")
    return found


def tree_counts(root):
    counts = {}
    for path in sorted((root / "Source").rglob("*")):
        relative = path.relative_to(root).as_posix()
        if path.suffix in SUFFIXES and not any(part in SKIPPED_PARTS for part in path.parts):
            counts[relative] = count_includes(path.read_text(encoding="utf-8", errors="replace"))
    return counts


def selftest():
    failures = 0
    cases = (
        ("within the limit", {"a.cpp": 40}, 40, {}, []),
        ("over the limit without a row", {"a.cpp": 41}, 40, {}, ["a.cpp"]),
        ("within its row", {"a.cpp": 60}, 40, {"a.cpp": 60}, []),
        ("over its row", {"a.cpp": 61}, 40, {"a.cpp": 60}, ["a.cpp"]),
        ("a row above the count", {"a.cpp": 50}, 40, {"a.cpp": 60}, ["a.cpp"]),
        ("a row for a missing file", {}, 40, {"gone.cpp": 60}, ["gone.cpp"]),
        ("a row at or below the limit", {"a.cpp": 10}, 40, {"a.cpp": 40}, ["a.cpp"]),
    )
    for name, counts, limit, allowed, expected in cases:
        found = [message.split(":")[0] for message in problems(counts, limit, allowed)]
        if found != expected:
            print(f"selftest failed: {name}: {found}, expected {expected}")
            failures += 1
    if count_includes('#include <a>\n  # include "b"\n// #include <c>\nint x; // #include <d>\n/*\n#include <e>\n*/\n') != 2:
        print("selftest failed: the include counter")
        failures += 1
    return failures


def main(arguments):
    failures = selftest() if "--selftest" in arguments else 0
    rules = tomllib.loads((ROOT / "Tools" / "include_caps.toml").read_text(encoding="utf-8"))
    counts = tree_counts(ROOT)
    found = problems(counts, rules["max_includes"], rules.get("allowed", {}))
    for message in found:
        print(f"check_include_caps: FAIL: {message}")
    if not found:
        print(f"check_include_caps: ok, {len(counts)} files, none over {rules['max_includes']} includes except its row")
    return 1 if failures or found else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
