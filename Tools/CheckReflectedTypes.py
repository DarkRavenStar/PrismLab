# Tools/CheckReflectedTypes.py
"""Reflection coverage lint: settings, description, statistics and option structs must be reflected.

Usage: python -I Tools/CheckReflectedTypes.py [--selftest]
Scans the headers under Source/ (not tests, benchmarks or tools) for `struct <Name>` where Name ends in
Settings, Desc, Stats or Options, at any indentation (inside a namespace or another type), with or without alignas(...) or
[[attributes]] before the name, final, or a base list after it. A forward declaration is not a definition and is not
reported. Such a struct must have META_STRUCT(...) or a //[[meta::struct]] comment on the line above, so the inspector, the
JSON files, the command line and the profile plots can read it, or be listed in Tools/reflected_types_allow.toml as
"path:Name". A header with a tag (META_STRUCT, META_ENUM or a //[[meta::struct]] / //[[meta::enum]] comment) must also be in
the HEADERS of a metagen_target() call of some CMakeLists.txt, or its tags generate nothing.
The headers are git's tracked files plus the untracked ones it does not ignore, so a new header is checked before its first
commit; in a tree without git every header on disk. A listed file that is not on disk (deleted, or outside a sparse checkout)
is skipped.
Exit code: 0 clean, 1 an untagged unlisted struct, a tagged header no target generates, or a failed self-test.
"""

import os
import re
import shutil
import subprocess
import sys
import tempfile
import tomllib
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
# What may stand between `struct` and the name: alignas(...), with one level of parentheses inside, and [[attributes]].
STRUCT_ATTRIBUTE = r"(?:alignas\s*\((?:[^()]|\([^()]*\))*\)|\[\[[^\]]*\]\])"
# A definition: after the name only a body, a base list, a comment or the end of the line. `;` or `*` means it is not one.
STRUCT = re.compile(
    r"^\s*struct\s+(?:" + STRUCT_ATTRIBUTE + r"\s*)*(\w*(?:Settings|Desc|Stats|Options))\b\s*(?:final\b\s*)?(?:\{|:(?!:)|//|/\*|$)"
)
STRUCT_TAGS = ("META_STRUCT", "//[[meta::struct")
SKIPPED_PARTS = ("/Tests/", "/Bench/", "/Tools/")
TAG = re.compile(r"^\s*(?:META_(?:STRUCT|ENUM)\(|//\[\[meta::(?:struct|enum)\b)")
METAGEN_CALL = re.compile(r"\bmetagen_target\s*\((.*?)\)", re.DOTALL)
METAGEN_KEYWORDS = ("HEADERS", "TABLES", "INCLUDE_ROOT", "BATCH_SIZE")


def list_headers(root):
    command = ["git", "-C", str(root), "ls-files", "-z", "--cached", "--others", "--exclude-standard", "--", "Source"]
    try:
        listing = subprocess.run(command, capture_output=True).stdout.decode("utf-8")
    except OSError:
        listing = ""
    names = list(dict.fromkeys(name for name in listing.split("\0") if name))  # a file in a merge conflict is listed per stage
    if not names:
        names = [p.relative_to(root).as_posix() for folder in ("Source",) for p in (root / folder).rglob("*.h")]
    return [f for f in names if f.endswith(".h") and not any(part in "/" + f for part in SKIPPED_PARTS) and (root / f).is_file()]


def find_unreflected(root, allowed):
    problems = []
    for name in list_headers(root):
        lines = (root / name).read_text(encoding="utf-8", errors="replace").split("\n")
        for index, line in enumerate(lines):
            match = STRUCT.match(line)
            if not match:
                continue
            # The formatter keeps one blank line between a tag macro and its struct (SeparateDefinitionBlocks), so blank lines are skipped.
            above = index - 1
            while above >= 0 and not lines[above].strip():
                above -= 1
            tagged = above >= 0 and lines[above].lstrip().startswith(STRUCT_TAGS)
            if not tagged and f"{name}:{match.group(1)}" not in allowed:
                problems.append(
                    f"{name}:{index + 1}: struct {match.group(1)} is not reflected (add META_STRUCT or list it in Tools/reflected_types_allow.toml)"
                )
    return problems


def generated_headers(root):
    """Paths (relative to root, forward slashes) of every header named in the HEADERS of a metagen_target() call."""
    listed, problems = set(), []
    for folder, dirs, files in os.walk(root):
        dirs[:] = [name for name in dirs if name.lower() != "thirdparty" and not name.lower().startswith("build") and name != ".git"]
        if "CMakeLists.txt" not in files:
            continue
        cmake = Path(folder) / "CMakeLists.txt"
        for call in METAGEN_CALL.findall(cmake.read_text(encoding="utf-8", errors="replace")):
            words = re.sub(r"#[^\n]*", "", call).split()
            section = None
            for word in words[1:]:
                if word in METAGEN_KEYWORDS:
                    section = word
                elif section == "HEADERS" and "${" not in word:
                    try:
                        listed.add((cmake.parent / word.strip('"')).resolve().relative_to(root.resolve()).as_posix())
                    except ValueError:
                        problems.append(f"{cmake.relative_to(root).as_posix()}: header {word} is outside the repository")
    return listed, problems


def is_listed(name, listed):
    """Path membership by the file system's own rule: Windows ignores letter case, and there the folder's case on disk (what
    resolve() returns) can differ from the case git tracks."""
    return os.path.normcase(name) in {os.path.normcase(path) for path in listed}


def find_ungenerated(root):
    """Tagged headers that no metagen_target() generates code for."""
    listed, problems = generated_headers(root)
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
            "META_STRUCT(inspect)\nstruct GoodSettings\n{\n};\nMETA_STRUCT(inspect)\n\nstruct SpacedSettings\n{\n};\nstruct BadStats\n{\n};\nstruct ListedDesc\n{\n};\n",
            encoding="utf-8",
        )
        found = find_unreflected(fixture, {"Source/a.h:ListedDesc"})
        if len(found) != 1 or "BadStats" not in found[0]:
            print("selftest failed:", found)
            return 1
        # Indented and decorated definitions are definitions; a tag comment counts; a forward declaration and a variable do not.
        (fixture / "Source" / "nested.h").write_text(
            "namespace n\n{\n    struct IndentedSettings\n    {\n    };\n    struct alignas(64) AlignedStats\n    {\n    };\n"
            "    struct BasedOptions : Base\n    {\n    };\n    struct [[nodiscard]] MarkedDesc final {};\n"
            "    //[[meta::struct]]\n    struct CommentSettings\n    {\n    };\n    struct ForwardDesc;\n"
            "    struct UsedDesc* pointer = nullptr;\n}\n",
            encoding="utf-8",
        )
        found = find_unreflected(fixture, {"Source/a.h:ListedDesc", "Source/a.h:BadStats"})
        reported = sorted(problem.split(" struct ")[1].split()[0] for problem in found)
        if reported != ["AlignedStats", "BasedOptions", "IndentedSettings", "MarkedDesc"]:
            print("selftest failed (indented and decorated structs):", found)
            return 1
        (fixture / "Source" / "nested.h").unlink()
        # b.h is tagged and generated, c.h is tagged and in no metagen_target: only c.h is reported.
        (fixture / "Source" / "b.h").write_text("META_STRUCT()\nstruct B\n{\n};\n", encoding="utf-8")
        (fixture / "Source" / "c.h").write_text("//[[meta::struct]]\nstruct C\n{\n};\n", encoding="utf-8")
        (fixture / "Source" / "CMakeLists.txt").write_text(
            'metagen_target(lib HEADERS a.h\n    b.h INCLUDE_ROOT "${X}")\n', encoding="utf-8"
        )
        found = find_ungenerated(fixture)
        if len(found) != 1 or not found[0].startswith("Source/c.h"):
            print("selftest failed (ungenerated):", found)
            return 1
        (fixture / "Source" / "Outside").mkdir()
        (fixture / "Source" / "Outside" / "CMakeLists.txt").write_text(
            "metagen_target(lib HEADERS ../../../Other/x.h)\n", encoding="utf-8"
        )  # a header outside the repository must not abort the check
        (fixture / "build-debug").mkdir()
        (fixture / "build-debug" / "CMakeLists.txt").write_text("metagen_target(lib HEADERS ../Source/c.h)\n", encoding="utf-8")
        outside = find_ungenerated(fixture)
        if (
            len(outside) != 2
            or not any("../../../Other/x.h" in problem for problem in outside)
            or not any(problem.startswith("Source/c.h") for problem in outside)
        ):
            print("selftest failed (header outside the repository):", outside)
            return 1
        if shutil.which("git"):  # a header git has never seen is checked, one it tracks but that is gone from disk is not
            for arguments in (["init", "-q"], ["add", "-A"]):
                subprocess.run(["git", "-C", str(fixture), *arguments], capture_output=True, check=True)
            (fixture / "Source" / "b.h").unlink()
            (fixture / "Source" / "new.h").write_text("struct NewSettings\n{\n};\n", encoding="utf-8")
            found = find_unreflected(fixture, {"Source/a.h:ListedDesc", "Source/a.h:BadStats"})
            if len(found) != 1 or not found[0].startswith("Source/new.h:1:"):
                print("selftest failed (untracked header):", found)
                return 1
    ignores_case = os.path.normcase("A") == os.path.normcase("a")
    if is_listed("Source/A.h", {"source/A.h"}) != ignores_case:
        print("selftest failed: header paths must compare as the file system compares them")
        return 1
    return 0


def main():
    failures = selftest() if "--selftest" in sys.argv else 0
    allowed = set(tomllib.loads((ROOT / "Tools" / "reflected_types_allow.toml").read_text(encoding="utf-8"))["allow"])
    problems = find_unreflected(ROOT, allowed) + find_ungenerated(ROOT)
    for problem in problems:
        print("reflection coverage:", problem)
    if not problems and not failures:
        print(f"reflection coverage ok: {len(allowed)} types allow-listed")
    return 1 if failures or problems else 0


if __name__ == "__main__":
    sys.exit(main())
