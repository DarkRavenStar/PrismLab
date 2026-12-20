# Tools/CheckTestTrailer.py
"""A commit that changes code of a module changes that module's tests, or names the test in a `Test:` trailer.

Usage: python -I Tools/CheckTestTrailer.py --commit-msg <message file>   # the commit-msg hook: the staged files and the message
       python -I Tools/CheckTestTrailer.py --range <base>..<head>        # every commit of a range (a branch since its merge base)
       python -I Tools/CheckTestTrailer.py [--selftest]                  # the fixtures below; they must be caught
A commit is in order when any of these holds:
  - it changes no production code of Source/<Module>/ (a production file is .h, .hpp, .cpp, .inl, .hlsl or .hlsli outside Tests/ and Bench/);
  - it changes a file below Source/<Module>/Tests/ of the same module, or below the top-level Tests/;
  - its subject starts with docs, style, chore or format (no behaviour changes);
  - its message has a `Test: <what ran>` trailer, for example `Test: ctest -R PerformancePanel` or `Test: none, comment only`.
The hook is enabled once per clone (git config core.hooksPath .githooks); it is the only enforcement: the range mode is for a
reviewer and for CI on new branches, because the history before 2026-12-20 does not follow the rule.
Why: design rule (tests guard fixes): a fix without a test is a decision, written down.
Exit code: 0 in order, 1 a commit without a test or trailer, or a failed self-test.
"""

import re
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
PRODUCTION_SUFFIXES = (".h", ".hpp", ".cpp", ".inl", ".hlsl", ".hlsli")
EXEMPT_SUBJECT = re.compile(r"^(docs|style|chore|format)\b", re.IGNORECASE)
TRAILER_LINE = re.compile(r"^[A-Za-z][\w-]*:[ \t]*\S")
TEST_TRAILER = re.compile(r"^Test:[ \t]*\S")
GIT_TIMEOUT_SECONDS = 120


def module_of(path):
    """The module of a Source/<Module>/... path, or None."""
    parts = path.split("/")
    return parts[1] if len(parts) > 2 and parts[0] == "Source" else None


def is_test_path(path):
    parts = path.split("/")
    return parts[0] == "Tests" or "Tests" in parts


def is_production_path(path):
    parts = path.split("/")
    return module_of(path) is not None and path.endswith(PRODUCTION_SUFFIXES) and "Tests" not in parts and "Bench" not in parts


def has_test_trailer(message):
    """True when the last paragraph of the message is a trailer block (every line `Key: value`) with a `Test: <what ran>` line."""
    paragraphs = [block for block in re.split(r"\n\s*\n", message.strip()) if block.strip()]
    if len(paragraphs) < 2:
        return False
    lines = [line for line in paragraphs[-1].splitlines() if line.strip()]
    return all(TRAILER_LINE.match(line) for line in lines) and any(TEST_TRAILER.match(line) for line in lines)


def problem(paths, message):
    """Why this commit is not in order (a sentence), or "" when it is."""
    subject = message.strip().splitlines()[0] if message.strip() else ""
    if EXEMPT_SUBJECT.match(subject) or has_test_trailer(message):
        return ""
    changed = sorted({module_of(path) for path in paths if is_production_path(path)})
    if not changed:
        return ""
    if any(path.split("/")[0] == "Tests" for path in paths):
        return ""
    tested = {module_of(path) for path in paths if is_test_path(path)}
    untested = [module for module in changed if module not in tested]
    return f"module(s) {', '.join(untested)} changed without a change in their Tests/ folder" if untested else ""


def git_lines(arguments):
    result = subprocess.run(
        ["git", *arguments], cwd=ROOT, capture_output=True, text=True, encoding="utf-8", errors="replace", timeout=GIT_TIMEOUT_SECONDS
    )
    if result.returncode != 0:
        raise SystemExit(f"check_test_trailer: git {' '.join(arguments)} failed: {result.stderr.strip()}")
    return result.stdout.splitlines()


def check_message_file(path):
    message = Path(path).read_text(encoding="utf-8", errors="replace")
    message = "\n".join(line for line in message.splitlines() if not line.startswith("#"))
    why = problem(git_lines(["diff", "--cached", "--name-only"]), message)
    if why:
        print(
            f"check_test_trailer: FAIL: {why}.\n  Change a test of the module, or add a trailer line `Test: <what ran>` (or `Test: none, <why>`)."
        )
    return 1 if why else 0


def check_range(revisions):
    failures = 0
    for commit in git_lines(["rev-list", "--no-merges", revisions]):
        paths = git_lines(["diff-tree", "--no-commit-id", "--name-only", "-r", commit])
        message = "\n".join(git_lines(["show", "-s", "--format=%B", commit]))
        why = problem(paths, message)
        if why:
            print(f"check_test_trailer: FAIL: {commit[:12]} {message.splitlines()[0] if message else ''}: {why}")
            failures += 1
    if not failures:
        print(f"check_test_trailer: ok, every commit of {revisions} has its test or trailer")
    return 1 if failures else 0


def selftest():
    failures = 0
    cases = (
        ("production change without a test is caught", ["Source/Core/Hash.cpp"], "fix: hash", True),
        ("the module's test change passes", ["Source/Core/Hash.cpp", "Source/Core/Tests/HashTests.cpp"], "fix: hash", False),
        ("another module's test does not cover it", ["Source/Core/Hash.cpp", "Source/Jobs/Tests/JobsTests.cpp"], "fix: hash", True),
        ("the top-level Tests/ folder covers any module", ["Source/Core/Hash.cpp", "Tests/SceneTests.cpp"], "fix: hash", False),
        ("a Test: trailer covers it", ["Source/Core/Hash.cpp"], "fix: hash\n\nwhy\n\nTest: ctest -R Hash", False),
        ("an empty Test: trailer does not", ["Source/Core/Hash.cpp"], "fix: hash\n\nTest:", True),
        ("Test: inside a prose paragraph is no trailer", ["Source/Core/Hash.cpp"], "fix: hash\n\nTest: ran it.\nMore prose here.", True),
        ("Test: before the last paragraph is no trailer", ["Source/Core/Hash.cpp"], "fix: hash\n\nTest: ran\n\nBecause reasons.", True),
        ("a trailer block with other trailers", ["Source/Core/Hash.cpp"], "fix: hash\n\nwhy\n\nMain-Commit: abc\nTest: ctest", False),
        ("a docs commit is exempt", ["Source/Core/Hash.cpp"], "docs: comment", False),
        ("a bench change is not production code", ["Source/Core/Bench/HashBench.cpp"], "perf: bench", False),
        ("a Docs-only commit has no module", ["Docs/README.md"], "fix: text", False),
        ("two modules, one tested", ["Source/Core/A.cpp", "Source/Jobs/B.cpp", "Source/Core/Tests/ATests.cpp"], "fix: x", True),
    )
    for name, paths, message, expected_problem in cases:
        found = bool(problem(paths, message))
        if found != expected_problem:
            print(f"selftest failed: {name}: problem={found}, expected {expected_problem}")
            failures += 1
    return failures


def main(arguments):
    if "--commit-msg" in arguments:
        return check_message_file(arguments[arguments.index("--commit-msg") + 1])
    if "--range" in arguments:
        return check_range(arguments[arguments.index("--range") + 1])
    failures = selftest()
    print("check_test_trailer: " + ("FAIL" if failures else "ok (selftest)"))
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
