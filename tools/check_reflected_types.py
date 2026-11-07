# tools/check_reflected_types.py
"""Reflection coverage lint: settings, description, statistics and option structs must be reflected.

Usage: python -I tools/check_reflected_types.py [--selftest]
Scans the headers under source/ and engine/ (not tests, benchmarks or tools) for `struct <Name>` where Name ends in
Settings, Desc, Stats or Options. Such a struct must have META_STRUCT(...) on the line above, so the inspector, the JSON
files, the command line and the profile plots can read it, or be listed in tools/reflected_types_allow.toml as
"path:Name". Exit code = number of untagged, unlisted structs (plus self-test failures).
"""
import re
import subprocess
import sys
import tempfile
import tomllib
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
STRUCT = re.compile(r"^struct\s+(\w*(?:Settings|Desc|Stats|Options))\b\s*(?:\{|$)")
SKIPPED_PARTS = ("/tests/", "/bench/", "/tools/")


def list_headers(root):
    out = subprocess.run(["git", "-C", str(root), "ls-files", "source", "engine"], capture_output=True, text=True).stdout.split()
    if not out:
        out = [p.relative_to(root).as_posix() for folder in ("source", "engine") for p in (root / folder).rglob("*.h")]
    return [f for f in out if f.endswith(".h") and not any(part in "/" + f for part in SKIPPED_PARTS)]


def find_unreflected(root, allowed):
    problems = []
    for name in list_headers(root):
        lines = (root / name).read_text(encoding="utf-8", errors="replace").split("\n")
        for index, line in enumerate(lines):
            match = STRUCT.match(line)
            if not match:
                continue
            tagged = index > 0 and lines[index - 1].lstrip().startswith("META_STRUCT")
            if not tagged and f"{name}:{match.group(1)}" not in allowed:
                problems.append(f"{name}:{index + 1}: struct {match.group(1)} is not reflected (add META_STRUCT or list it in tools/reflected_types_allow.toml)")
    return problems


def selftest():
    with tempfile.TemporaryDirectory() as folder:
        fixture = Path(folder)
        (fixture / "source").mkdir()
        (fixture / "source" / "a.h").write_text(
            "META_STRUCT(inspect)\nstruct GoodSettings\n{\n};\nstruct BadStats\n{\n};\nstruct ListedDesc\n{\n};\n", encoding="utf-8"
        )
        found = find_unreflected(fixture, {"source/a.h:ListedDesc"})
        if len(found) != 1 or "BadStats" not in found[0]:
            print("selftest failed:", found)
            return 1
    return 0


def main():
    failures = selftest() if "--selftest" in sys.argv else 0
    allowed = set(tomllib.loads((ROOT / "tools" / "reflected_types_allow.toml").read_text(encoding="utf-8"))["allow"])
    problems = find_unreflected(ROOT, allowed)
    for problem in problems:
        print("reflection coverage:", problem)
    if not problems and not failures:
        print(f"reflection coverage ok: {len(allowed)} types allow-listed")
    return failures + len(problems)


if __name__ == "__main__":
    sys.exit(main())
