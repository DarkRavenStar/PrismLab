# tools/check_reflected_types.py
"""Reflection coverage lint: settings, description, statistics and option structs must be reflected.

Usage: python -I tools/check_reflected_types.py [--selftest]
Scans the headers under Source/ and Engine/ (not tests, benchmarks or tools) for `struct <Name>` where Name ends in
Settings, Desc, Stats or Options. Such a struct must have META_STRUCT(...) on the line above, so the inspector, the JSON
files, the command line and the profile plots can read it, or be listed in tools/reflected_types_allow.toml as
"path:Name". A header with a tag (META_STRUCT, META_ENUM or a //[[meta::struct]] / //[[meta::enum]] comment) must also be in
the HEADERS of a metagen_target() call of some CMakeLists.txt, or its tags generate nothing.
Exit code = number of untagged, unlisted structs plus tagged headers no target generates (plus self-test failures).
"""
import os
import re
import subprocess
import sys
import tempfile
import tomllib
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
STRUCT = re.compile(r"^struct\s+(\w*(?:Settings|Desc|Stats|Options))\b\s*(?:\{|$)")
SKIPPED_PARTS = ("/Tests/", "/Bench/", "/Tools/")
TAG = re.compile(r"^\s*(?:META_(?:STRUCT|ENUM)\(|//\[\[meta::(?:struct|enum)\b)")
METAGEN_CALL = re.compile(r"\bmetagen_target\s*\((.*?)\)", re.DOTALL)
METAGEN_KEYWORDS = ("HEADERS", "TABLES", "VARIANT", "INCLUDE_ROOT", "BATCH_SIZE")


def list_headers(root):
    out = subprocess.run(["git", "-C", str(root), "ls-files", "Source", "Engine"], capture_output=True, text=True).stdout.split()
    if not out:
        out = [p.relative_to(root).as_posix() for folder in ("Source", "Engine") for p in (root / folder).rglob("*.h")]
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


def generated_headers(root):
    """Paths (relative to root, forward slashes) of every header named in the HEADERS of a metagen_target() call."""
    listed = set()
    for cmake in root.rglob("CMakeLists.txt"):
        if "thirdparty" in cmake.parts or "build" in cmake.relative_to(root).parts:
            continue
        for call in METAGEN_CALL.findall(cmake.read_text(encoding="utf-8", errors="replace")):
            words = re.sub(r"#[^\n]*", "", call).split()
            section = None
            for word in words[1:]:
                if word in METAGEN_KEYWORDS:
                    section = word
                elif section == "HEADERS" and "${" not in word:
                    listed.add((cmake.parent / word.strip('"')).resolve().relative_to(root.resolve()).as_posix())
    return listed


def is_listed(name, listed):
    """Path membership by the file system's own rule: Windows ignores letter case, and there the folder's case on disk (what
    resolve() returns) can differ from the case git tracks."""
    return os.path.normcase(name) in {os.path.normcase(path) for path in listed}


def find_ungenerated(root):
    """Tagged headers that no metagen_target() generates code for."""
    listed = generated_headers(root)
    problems = []
    for name in list_headers(root):
        text = (root / name).read_text(encoding="utf-8", errors="replace")
        if any(TAG.match(line) for line in text.split("\n")) and not is_listed(name, listed):
            problems.append(f"{name}: has reflection tags but is in no metagen_target(... HEADERS ...); its tags generate nothing")
    return problems


def selftest():
    with tempfile.TemporaryDirectory() as folder:
        fixture = Path(folder)
        (fixture / "Source").mkdir()
        (fixture / "Source" / "a.h").write_text(
            "META_STRUCT(inspect)\nstruct GoodSettings\n{\n};\nstruct BadStats\n{\n};\nstruct ListedDesc\n{\n};\n", encoding="utf-8"
        )
        found = find_unreflected(fixture, {"Source/a.h:ListedDesc"})
        if len(found) != 1 or "BadStats" not in found[0]:
            print("selftest failed:", found)
            return 1
        # b.h is tagged and generated, c.h is tagged and in no metagen_target: only c.h is reported.
        (fixture / "Source" / "b.h").write_text("META_STRUCT()\nstruct B\n{\n};\n", encoding="utf-8")
        (fixture / "Source" / "c.h").write_text("//[[meta::struct]]\nstruct C\n{\n};\n", encoding="utf-8")
        (fixture / "Source" / "CMakeLists.txt").write_text("metagen_target(lib HEADERS a.h\n    b.h INCLUDE_ROOT \"${X}\")\n", encoding="utf-8")
        found = find_ungenerated(fixture)
        if len(found) != 1 or not found[0].startswith("Source/c.h"):
            print("selftest failed (ungenerated):", found)
            return 1
    ignores_case = os.path.normcase("A") == os.path.normcase("a")
    if is_listed("Engine/A.h", {"engine/A.h"}) != ignores_case:
        print("selftest failed: header paths must compare as the file system compares them")
        return 1
    return 0


def main():
    failures = selftest() if "--selftest" in sys.argv else 0
    allowed = set(tomllib.loads((ROOT / "tools" / "reflected_types_allow.toml").read_text(encoding="utf-8"))["allow"])
    problems = find_unreflected(ROOT, allowed) + find_ungenerated(ROOT)
    for problem in problems:
        print("reflection coverage:", problem)
    if not problems and not failures:
        print(f"reflection coverage ok: {len(allowed)} types allow-listed")
    return failures + len(problems)


if __name__ == "__main__":
    sys.exit(main())
