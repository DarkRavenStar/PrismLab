# tools/check_layers.py
"""Layer check: a library target may link only targets of the same or a lower layer (tools/layers.toml).

Usage: python -I tools/check_layers.py [--selftest]
Reads every CMakeLists.txt in the tree (not thirdparty/ or build*/), takes each target_link_libraries(<target> ...) call,
and reports every link from a layered target to a layered target with a higher number. Exit code = number of violations.
--selftest first runs the checker on a fixture that links upward and requires it to be reported (a checker that finds
nothing is not a checker), then checks the real tree.
"""
import re
import sys
import tempfile
import tomllib
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
SKIPPED_DIRS = ("thirdparty", ".git", ".tooling")
LINK_CALL = re.compile(r"target_link_libraries\s*\(\s*([^\s)]+)([^)]*)\)", re.IGNORECASE)
KEYWORDS = {"PUBLIC", "PRIVATE", "INTERFACE"}


def load_layers(root):
    return tomllib.loads((root / "tools" / "layers.toml").read_text(encoding="utf-8"))["layers"]


def cmake_files(root):
    for path in sorted(root.rglob("CMakeLists.txt")):
        first = path.relative_to(root).parts[0]
        if first in SKIPPED_DIRS or first.startswith("build"):
            continue
        yield path


def check_tree(root, layers):
    problems = []
    for path in cmake_files(root):
        text = re.sub(r"#[^\n]*", "", path.read_text(encoding="utf-8"))
        for match in LINK_CALL.finditer(text):
            target = match.group(1)
            if target not in layers:
                continue
            for item in match.group(2).split():
                if item in KEYWORDS or item not in layers:
                    continue
                if layers[item] > layers[target]:
                    problems.append(
                        f"{path.relative_to(root).as_posix()}: {target} (layer {layers[target]}) links {item} (layer {layers[item]})"
                    )
    return problems


def selftest(layers):
    with tempfile.TemporaryDirectory() as folder:
        fixture = Path(folder)
        (fixture / "CMakeLists.txt").write_text(
            "add_library(engine_jobs STATIC a.cpp)\n"
            "target_link_libraries(engine_jobs PUBLIC engine::core\n    engine::ui)\n",  # jobs (2) -> ui (4): upward
            encoding="utf-8",
        )
        found = check_tree(fixture, layers)
        if len(found) != 1 or "engine_jobs" not in found[0]:
            print("selftest failed: the fixture's upward link was not reported:", found)
            return 1
        (fixture / "CMakeLists.txt").write_text("target_link_libraries(engine_ui PUBLIC engine::jobs)\n", encoding="utf-8")
        if check_tree(fixture, layers):
            print("selftest failed: a downward link was reported")
            return 1
    return 0


def main():
    layers = load_layers(ROOT)
    failures = selftest(layers) if "--selftest" in sys.argv else 0
    problems = check_tree(ROOT, layers)
    for problem in problems:
        print("layer violation:", problem)
    if not problems and not failures:
        print(f"layers ok: {len(layers)} targets")
    return failures + len(problems)


if __name__ == "__main__":
    sys.exit(main())
