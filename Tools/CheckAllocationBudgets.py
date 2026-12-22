# Tools/CheckAllocationBudgets.py
"""The counted `operator new` budgets of the allocation tests only shrink.

Usage: python -I Tools/CheckAllocationBudgets.py [--base REVISION] [--selftest]
The allocation tests (Source/*/Tests/*AllocationTests.cpp) replace the global operator new, count the calls of one piece of work
(a warmed recompile, a drag frame, a draw list) and compare the count with a named constant such as
`WARMED_FRAME_OPERATOR_NEW_LIMIT = 0`. Those constants are the counted budgets of design rule (and 54): a budget that is
higher than at the merge base with main lets a regression hide inside the old room, so it is reported, and so is a budget
that was deleted. A budget is a `constexpr` integer whose name contains OPERATOR_NEW or ALLOCATIONS, in a file named
*AllocationTests.cpp. A new file or a new constant may start at any value: it is reviewed once. Lowering one is always fine.
The base is `git merge-base HEAD main` (then origin/main), or the --base revision, which must resolve. Without a base (no git,
no main) the check passes and says so: a clone of a release has nothing to compare with.
--selftest first runs the comparison on fixtures that raise, delete and rename budgets and requires each to be reported (a
checker that finds nothing is not a checker), then checks the real tree against its base.
Why: design rule (counted debt goes down only), the same rule Tools/CheckLintCaps.py holds for the lint caps; the allocation counter
itself is the test executables' own (Source/Editor/Tests/EditorAllocationTests.cpp), this script does not count, it compares.
Exit code: 0 clean, 1 a raised or deleted budget or a failed self-test.
"""

import re
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
TEST_FILE_PATTERN = re.compile(r"^Source/.+/Tests/[^/]*AllocationTests\.cpp$")
BUDGET_PATTERN = re.compile(r"constexpr\s+\w+\s+([A-Z0-9_]*(?:OPERATOR_NEW|ALLOCATIONS)[A-Z0-9_]*)\s*=\s*(\d+)\s*;")
BASE_CANDIDATES = ("main", "origin/main")
GIT_TIMEOUT_SECONDS = 60


def read_budgets(text):
    """The budgets of one test file as {constant name: number}."""
    return {match.group(1): int(match.group(2)) for match in BUDGET_PATTERN.finditer(text)}


def changed_budgets(base_files, head_files):
    """base_files, head_files: {path: file text}. The budgets that grew or are gone, as sorted 'path:NAME: ...' lines."""
    problems = []
    for path in sorted(base_files):
        base = read_budgets(base_files[path])
        if path not in head_files:
            problems.extend(f"{path}:{name}: deleted with its file (was {value})" for name, value in sorted(base.items()))
            continue
        head = read_budgets(head_files[path])
        for name, value in sorted(base.items()):
            if name not in head:
                problems.append(f"{path}:{name}: deleted (was {value})")
            elif head[name] > value:
                problems.append(f"{path}:{name}: {value} -> {head[name]}")
    return problems


def git_output(arguments):
    """The stdout of a git command, or None when git is missing, times out or fails (no base to compare with)."""
    try:
        result = subprocess.run(
            ["git", *arguments], cwd=ROOT, capture_output=True, text=True, encoding="utf-8", errors="replace", timeout=GIT_TIMEOUT_SECONDS
        )
    except (OSError, subprocess.TimeoutExpired):
        return None
    return result.stdout if result.returncode == 0 else None


def base_revision(requested):
    """The revision to compare with: the requested one, else the merge base with main, else None."""
    if requested:
        return requested
    for candidate in BASE_CANDIDATES:
        merge_base = git_output(["merge-base", "HEAD", candidate])
        if merge_base and merge_base.strip():
            return merge_base.strip()
    return None


def base_files_at(revision):
    """{path: text} of the allocation test files at the revision, or None when the revision cannot be listed."""
    listing = git_output(["ls-tree", "-r", "--name-only", revision])
    if listing is None:
        return None
    files = {}
    for path in listing.splitlines():
        if TEST_FILE_PATTERN.match(path):
            files[path] = git_output(["show", f"{revision}:{path}"]) or ""
    return files


def head_files_here():
    """{path: text} of the allocation test files of this tree."""
    return {
        path.relative_to(ROOT).as_posix(): path.read_text(encoding="utf-8", errors="replace")
        for path in sorted((ROOT / "Source").rglob("*AllocationTests.cpp"))
        if TEST_FILE_PATTERN.match(path.relative_to(ROOT).as_posix())
    }


def check_tree(requested):
    """(exit code, message) of this tree's allocation budgets against the base revision's."""
    revision = base_revision(requested)
    base_files = base_files_at(revision) if revision else None
    if base_files is None and requested:
        return 1, f"check_allocation_budgets: FAIL: cannot read the requested base {requested!r}"
    if base_files is None:
        return 0, "check_allocation_budgets: no base revision to compare with (no main branch): passed without a comparison"
    problems = changed_budgets(base_files, head_files_here())
    if problems:
        return (
            1,
            f"check_allocation_budgets: FAIL: budgets raised or deleted since {revision[:12]} (budgets only shrink):\n  "
            + "\n  ".join(problems),
        )
    return 0, f"check_allocation_budgets: ok, no budget is higher than at {revision[:12]} ({len(base_files)} test files)"


FIXTURE_PATH = "Source/Editor/Tests/EditorAllocationTests.cpp"
FIXTURE_BASE = """
namespace
{
	constexpr u32 WARM_UP_FRAMES = 4;
	constexpr u64 UNTRACED_RECOMPILE_ALLOCATIONS = 2;
	constexpr u64 DRAG_FRAME_OPERATOR_NEW_LIMIT = 11;
	constexpr u64 WARMED_FRAME_OPERATOR_NEW_LIMIT = 0;
}
"""


def selftest():
    failures = 0
    other = "Source/Material/Tests/MaterialAllocationTests.cpp"
    cases = (
        ("an unchanged file raises nothing", {FIXTURE_PATH: FIXTURE_BASE}, []),
        ("a lower budget is fine", {FIXTURE_PATH: FIXTURE_BASE.replace("= 11;", "= 10;")}, []),
        ("a non-budget constant may change", {FIXTURE_PATH: FIXTURE_BASE.replace("WARM_UP_FRAMES = 4", "WARM_UP_FRAMES = 40")}, []),
        (
            "a budget raised",
            {FIXTURE_PATH: FIXTURE_BASE.replace("= 11;", "= 12;")},
            [f"{FIXTURE_PATH}:DRAG_FRAME_OPERATOR_NEW_LIMIT: 11 -> 12"],
        ),
        (
            "the zero budget gets room",
            {FIXTURE_PATH: FIXTURE_BASE.replace("WARMED_FRAME_OPERATOR_NEW_LIMIT = 0", "WARMED_FRAME_OPERATOR_NEW_LIMIT = 1")},
            [f"{FIXTURE_PATH}:WARMED_FRAME_OPERATOR_NEW_LIMIT: 0 -> 1"],
        ),
        (
            "a budget deleted",
            {FIXTURE_PATH: FIXTURE_BASE.replace("\tconstexpr u64 UNTRACED_RECOMPILE_ALLOCATIONS = 2;\n", "")},
            [f"{FIXTURE_PATH}:UNTRACED_RECOMPILE_ALLOCATIONS: deleted (was 2)"],
        ),
        (
            "a budget renamed counts as deleted, the new name is a new budget",
            {FIXTURE_PATH: FIXTURE_BASE.replace("UNTRACED_RECOMPILE_ALLOCATIONS", "RECOMPILE_ALLOCATIONS_NOW")},
            [f"{FIXTURE_PATH}:UNTRACED_RECOMPILE_ALLOCATIONS: deleted (was 2)"],
        ),
        (
            "a file removed",
            {},
            [
                f"{FIXTURE_PATH}:DRAG_FRAME_OPERATOR_NEW_LIMIT: deleted with its file (was 11)",
                f"{FIXTURE_PATH}:UNTRACED_RECOMPILE_ALLOCATIONS: deleted with its file (was 2)",
                f"{FIXTURE_PATH}:WARMED_FRAME_OPERATOR_NEW_LIMIT: deleted with its file (was 0)",
            ],
        ),
        ("a new file may start at any value", {FIXTURE_PATH: FIXTURE_BASE, other: FIXTURE_BASE}, []),
        ("a new budget may start at any value", {FIXTURE_PATH: FIXTURE_BASE + "constexpr u64 NEW_ALLOCATIONS = 99;\n"}, []),
    )
    for name, head_files, expected in cases:
        found = changed_budgets({FIXTURE_PATH: FIXTURE_BASE}, head_files)
        if found != expected:
            print(f"selftest failed: {name}: {found}, expected {expected}")
            failures += 1
    return failures


def main(arguments):
    requested = (
        arguments[arguments.index("--base") + 1] if "--base" in arguments and arguments.index("--base") + 1 < len(arguments) else None
    )
    failures = selftest() if "--selftest" in arguments else 0
    code, message = check_tree(requested)
    print(message)
    return 1 if failures or code else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
