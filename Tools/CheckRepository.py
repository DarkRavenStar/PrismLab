# Tools/CheckRepository.py
"""The checks that compare the files or the git history of the repository with a list.

Each is one rule of the table RULES at the end of this file.
What each rule checks is written above its code.

Usage:
  python -I Tools/CheckRepository.py --list
      The rules, one line each.

  python -I Tools/CheckRepository.py --rule <name> [--selftest]
      One rule on this checkout.

  python -I Tools/CheckRepository.py --rule test-trailer <message file>
      The commit-msg hook: the staged files and the message.

  python -I Tools/CheckRepository.py --rule test-trailer --range <base>..<head>
      Every commit of a range.

  python -I Tools/CheckRepository.py --rule lint-caps|allocations [--base REVISION]
  python -I Tools/CheckRepository.py --rule links [<page.md>...] [--no-comments]
  python -I Tools/CheckRepository.py --rule names [--full]

Options:
  --selftest
      First runs the rule on fixtures that hold a fault and requires each to be reported, then checks the real tree.
      For links, names and test-trailer it runs the fixtures only.

Exit code:
  - 0: clean.
  - 1: a finding or a failed self-test.
  - 2: wrong usage.
"""

import argparse
import importlib.util
import os
import posixpath
import re
import subprocess
import sys
import tempfile
import tomllib
import urllib.parse
from pathlib import Path

# The tools share Tools/ToolCommon.py. Isolated mode (python -I) keeps this folder off sys.path, so it is loaded by path (the same
# five lines open every tool; tool_common.load_tool loads the others).
tool_common = sys.modules.get("ToolCommon")

if tool_common is None:
    _spec = importlib.util.spec_from_file_location("ToolCommon", Path(__file__).resolve().with_name("ToolCommon.py"))
    tool_common = sys.modules["ToolCommon"] = importlib.util.module_from_spec(_spec)
    _spec.loader.exec_module(tool_common)

ROOT = tool_common.ROOT
BASE_CANDIDATES = ("main", "origin/main")
GIT_TIMEOUT_SECONDS = 120
THIRD_PARTY = "ThirdParty"


def git_output(arguments):
    """The stdout of a git command in this checkout, or None when git is missing, times out or fails."""

    try:
        result = subprocess.run(
            ["git", *arguments], cwd=ROOT, capture_output=True, text=True, encoding="utf-8", errors="replace", timeout=GIT_TIMEOUT_SECONDS
        )
    except (OSError, subprocess.TimeoutExpired):
        return None

    return result.stdout if result.returncode == 0 else None


def requested_base(arguments):
    """The revision after --base, or None."""

    index = arguments.index("--base") + 1 if "--base" in arguments else len(arguments)

    return arguments[index] if index < len(arguments) else None


def base_revision(requested):
    """The revision to compare with: the requested one, else the merge base with main, else None."""

    if requested:
        return requested

    for candidate in BASE_CANDIDATES:
        merge_base = git_output(["merge-base", "HEAD", candidate])

        if merge_base and merge_base.strip():
            return merge_base.strip()

    return None


# ---- rule notices ---------------------------------------------------------------------------------------------
# Every folder of ThirdParty/ has a row in Docs/THIRD_PARTY_NOTICES.md, so that no bundled library lacks its licence entry.
#
# What counts:
#   - A folder counts as listed when the notices file names `ThirdParty/<folder>`.
#   - A longer path such as `ThirdParty/vulkan/include` counts too.
#   - A loose file next to the folders (ImGuiUserConfig.h) is ours, not a library, and is not checked.
#
# Where the folders come from:
#   - They come from git, so a build folder or an untracked scratch folder never counts.
#   - Without git the check reads the disk.

NOTICES = Path("Docs") / "THIRD_PARTY_NOTICES.md"


def library_folders(root):
    """The folder names directly below ThirdParty/ (the ones in git's index, so a folder added but not yet committed counts; else the
    ones on disk), sorted."""

    result = subprocess.run(
        ["git", "ls-files", "--stage", f"{THIRD_PARTY}/"],
        cwd=root,
        capture_output=True,
        text=True,
        encoding="utf-8",
        errors="replace",
        timeout=GIT_TIMEOUT_SECONDS,
    )

    if result.returncode == 0 and result.stdout.strip():
        folders = set()

        for line in result.stdout.splitlines():
            mode = line.split(" ", 1)[0]
            path = line.split("\t", 1)[1]
            parts = path.split("/")

            if len(parts) >= 3 or mode == "160000":  # a file inside a folder, or a submodule (a folder entry)
                folders.add(parts[1])

        return sorted(folders)

    return sorted(entry.name for entry in (root / THIRD_PARTY).iterdir() if entry.is_dir())


def unlisted_libraries(folders, notices_text):
    """The folders that no `ThirdParty/<folder>` mention of the notices text covers (HTML comments do not count)."""

    notices_text = re.sub(r"<!--.*?-->", "", notices_text, flags=re.DOTALL)

    return [folder for folder in folders if not re.search(re.escape(f"{THIRD_PARTY}/{folder}") + r"(?![\w.-])", notices_text)]


def selftest_notices():
    failures = 0

    cases = (
        ("every folder listed", ["a", "b"], "| A | `ThirdParty/a` |\n| B | `ThirdParty/b/include` |", []),
        ("a folder without a row", ["a", "b"], "| A | `ThirdParty/a` |", ["b"]),
        ("a commented-out row does not count", ["a"], "<!-- | A | `ThirdParty/a` | -->", ["a"]),
        ("a longer folder name does not cover a shorter one", ["stb"], "| x | `ThirdParty/stb_truetype` |", ["stb"]),
    )

    for name, folders, text, expected in cases:
        found = unlisted_libraries(folders, text)

        if found != expected:
            print(f"selftest failed: {name}: {found}, expected {expected}")
            failures += 1

    return failures


def run_notices(arguments):
    failures = selftest_notices() if "--selftest" in arguments else 0
    folders = library_folders(ROOT)
    missing = unlisted_libraries(folders, (ROOT / NOTICES).read_text(encoding="utf-8"))

    if missing:
        print(f"check_notices: FAIL: ThirdParty folders without a row in {NOTICES.as_posix()}: " + ", ".join(missing))
    else:
        print(f"check_notices: ok, {len(folders)} ThirdParty folders, each with a notices row")

    return 1 if failures or missing else 0


# ---- rule patches ---------------------------------------------------------------------------------------------
# Every local change to a vendored library is kept as a patch file, and each patch is applied in the tree.
# Why: a local change that lives only in the vendored file is lost by the next update without a trace.
#
# Patch files:
#   - They live in ThirdParty/Patches/<library>/NNNN-<what>.patch, where <library> is a folder of ThirdParty/.
#   - A patch describes the change from the library's upstream text to ours.
#
# How it works:
#   - A patch is applied when `git apply --reverse --check` accepts it against the tree.
#   - That means it would remove exactly the lines we added.
#
# After an update of a library from upstream:
#   - The patches are applied again (see ThirdParty/Patches/README.md).
#   - This check says which ones did not take.

PATCHES = Path(THIRD_PARTY) / "Patches"


def patch_files(root):
    """(library folder name, patch path) for every patch below ThirdParty/Patches/, sorted."""

    folder = root / PATCHES

    if not folder.is_dir():
        return []

    return sorted((patch.parent.name, patch) for patch in folder.glob("*/*.patch"))


def is_patch_applied(root, patch):
    """True when the patch is already in the tree: `git apply --reverse --check` accepts it (it is read from `root`, with
    paths relative to `root`, whether or not `root` is a git repository)."""

    result = subprocess.run(
        ["git", "apply", "--reverse", "--check", str(patch)],
        cwd=root,
        capture_output=True,
        text=True,
        encoding="utf-8",
        errors="replace",
        timeout=GIT_TIMEOUT_SECONDS,
    )

    return result.returncode == 0, result.stderr.strip()


def patch_problems(root):
    """One line per patch that is not applied or has no library folder next to it."""

    found = []

    for library, patch in patch_files(root):
        name = patch.relative_to(root).as_posix()

        if not (root / THIRD_PARTY / library).is_dir():
            found.append(f"{name}: there is no ThirdParty/{library} folder")
            continue

        applied, why = is_patch_applied(root, patch)

        if not applied:
            found.append(f"{name}: not applied ({why.splitlines()[0] if why else 'git apply refused it'})")

    return found


def write_fixture(path, text):
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_bytes(text.encode("utf-8"))


FIXTURE_PATCH = "--- a/ThirdParty/lib/file.c\n+++ b/ThirdParty/lib/file.c\n@@ -1,3 +1,3 @@\n one\n-two\n+TWO\n three\n"


def selftest_patches():
    failures = 0

    cases = (
        ("an applied patch is accepted", "one\nTWO\nthree\n", "lib", 0),
        ("a patch that is not applied is reported", "one\ntwo\nthree\n", "lib", 1),
        ("a patch without its library folder is reported", "one\nTWO\nthree\n", "other", 1),
    )

    for name, file_text, library_folder, expected in cases:
        with tempfile.TemporaryDirectory() as scratch:
            root = Path(scratch)
            write_fixture(root / THIRD_PARTY / library_folder / "file.c", file_text)
            write_fixture(root / PATCHES / "lib" / "0001-change.patch", FIXTURE_PATCH)
            count = len(patch_problems(root))

            if count != expected:
                print(f"selftest failed: {name}: {count} problem(s), expected {expected}")
                failures += 1

    return failures


def run_patches(arguments):
    failures = selftest_patches() if "--selftest" in arguments else 0
    found = patch_problems(ROOT)
    patches = patch_files(ROOT)

    if found:
        print("check_third_party_patches: FAIL:\n  " + "\n  ".join(found))
    else:
        print(f"check_third_party_patches: ok, {len(patches)} patch file(s), each applied in the tree")

    return 1 if failures or found else 0


# ---- rule test-trailer ----------------------------------------------------------------------------------------
# A commit that changes code of a module changes that module's tests, or names the test in a `Test:` trailer.
#
# A commit is in order when any of these holds:
#   - it changes no production code of Source/<Module>/;
#     a production file is .h, .hpp, .cpp, .inl, .hlsl or .hlsli outside Tests/ and Bench/;
#   - it changes a file below Source/<Module>/Tests/ of the same module, or below the top-level Tests/;
#   - its subject starts with docs, style, chore or format (no behaviour changes);
#   - its message has a `Test: <what ran>` trailer, for example `Test: ctest -R PerformancePanel` or `Test: none, comment only`.
#
# Enforcement:
#   - The hook is enabled once per clone (git config core.hooksPath .githooks).
#   - It is the only enforcement: the range mode is for a reviewer and for CI on new branches.

PRODUCTION_SUFFIXES = (".h", ".hpp", ".cpp", ".inl", ".hlsl", ".hlsli")
EXEMPT_SUBJECT = re.compile(r"^(docs|style|chore|format)\b", re.IGNORECASE)
TRAILER_LINE = re.compile(r"^[A-Za-z][\w-]*:[ \t]*\S")
TEST_TRAILER = re.compile(r"^Test:[ \t]*\S")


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


def commit_problem(paths, message):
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
    why = commit_problem(git_lines(["diff", "--cached", "--name-only"]), message)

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
        why = commit_problem(paths, message)

        if why:
            print(f"check_test_trailer: FAIL: {commit[:12]} {message.splitlines()[0] if message else ''}: {why}")
            failures += 1

    if not failures:
        print(f"check_test_trailer: ok, every commit of {revisions} has its test or trailer")

    return 1 if failures else 0


def selftest_test_trailer():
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
        ("a trailer block with other trailers", ["Source/Core/Hash.cpp"], "fix: hash\n\nwhy\n\nSigned-off-by: abc\nTest: ctest", False),
        ("a docs commit is exempt", ["Source/Core/Hash.cpp"], "docs: comment", False),
        ("a bench change is not production code", ["Source/Core/Bench/HashBench.cpp"], "perf: bench", False),
        ("a Docs-only commit has no module", ["Docs/README.md"], "fix: text", False),
        ("two modules, one tested", ["Source/Core/A.cpp", "Source/Jobs/B.cpp", "Source/Core/Tests/ATests.cpp"], "fix: x", True),
    )

    for name, paths, message, expected_problem in cases:
        found = bool(commit_problem(paths, message))

        if found != expected_problem:
            print(f"selftest failed: {name}: problem={found}, expected {expected_problem}")
            failures += 1

    return failures


def run_test_trailer(arguments):
    if arguments and not arguments[0].startswith("--"):
        return check_message_file(arguments[0])

    if "--range" in arguments:
        return check_range(arguments[arguments.index("--range") + 1])

    failures = selftest_test_trailer()
    print("check_test_trailer: " + ("FAIL" if failures else "ok (selftest)"))

    return 1 if failures else 0


# ---- rule lint-caps -------------------------------------------------------------------------------------------
# Lint caps only shrink: no cap in Tools/LintRules.toml may be higher than it is at the merge base with main.
#
# A cap is a number that lets existing debt pass:
#   - `max_uses` of a regex rule, of the header comment rule and of every hot_containers entry.
#   - `max_allowed` of the nested anonymous namespaces rule.
#   - The `max` of a control_nesting or local_types exception.
#   - The limits `max_lines` (function_length) and `max_depth` (control_nesting).
#
# What is reported:
#   - A cap that is higher than before.
#   - Each cap is read from this tree's Tools/LintRules.toml and from the same file at the base revision.
#   - A regex rule that existed at the base and is gone or has `enabled = false`.
#
# Allowed:
#   - A new rule or a new hot_containers entry may start at any value: it is reviewed once.
#   - The pre-commit hook fails a cap above the real count (`lower its max_uses`).
#   - So a rename cannot hide room for new debt.
#   - A renamed rule keeps its cap: same pattern and folders, only `id`, `max_uses`, `description` or `message` changed.
#
# Not covered:
#   - The baseline TSV files, `exempt_parts`, `dirs` and `pattern` edits (a review reads those).
#
# Base:
#   - `git merge-base HEAD main` (then origin/main), or with --base any revision.
#   - Without a base (no git, no main) the check passes and says so: a clone of a release has nothing to compare with.

RULES_PATH = "Tools/LintRules.toml"


def read_caps(text):
    """Every cap of a LintRules.toml text as {name: number}; names say where the number comes from."""

    rules = tomllib.loads(text)
    caps = {}

    for rule in rules.get("regex_rules", []):
        if "max_uses" in rule:
            caps[f"regex_rules.{rule['id']}.max_uses"] = rule["max_uses"]

    for section, key in (("function_length", "max_lines"), ("control_nesting", "max_depth")):
        if key in rules.get(section, {}):
            caps[f"{section}.{key}"] = rules[section][key]

    for section in ("header_comment_spacing", "hot_containers"):
        value = rules.get(section, {}).get("max_uses")

        if isinstance(value, int):
            caps[f"{section}.max_uses"] = value

        for entry in value if isinstance(value, list) else []:
            caps[f"hot_containers.max_uses[{entry['path']}:{entry['name']}]"] = entry["count"]

    nested = rules.get("nested_anonymous_namespaces", {})

    if "max_allowed" in nested:
        caps["nested_anonymous_namespaces.max_allowed"] = nested["max_allowed"]

    for section in ("control_nesting", "local_types"):
        for key, entry in rules.get(section, {}).get("allowed", {}).items():
            caps[f"{section}.allowed[{key}]"] = entry["max"]

    return caps


def renamed_rule(base_rule, new_rules):
    """The new rule that is base_rule under another id (every field but `id`, `max_uses` and the prose of
    `description` and `message` equal), or None."""

    def same(rule):
        return {key: value for key, value in rule.items() if key not in ("id", "max_uses", "description", "message")}

    return next((rule for rule in new_rules if same(rule) == same(base_rule)), None)


def raised_caps(base_text, head_text):
    """The caps of head_text that are higher than the same cap in base_text, as 'name: base -> head' lines (sorted)."""

    base, head = read_caps(base_text), read_caps(head_text)
    problems = [f"{name}: {base[name]} -> {head[name]}" for name in sorted(head) if name in base and head[name] > base[name]]
    head_rules = {rule["id"]: rule for rule in tomllib.loads(head_text).get("regex_rules", [])}
    base_rules = tomllib.loads(base_text).get("regex_rules", [])
    base_ids = {rule["id"] for rule in base_rules}

    for rule in base_rules:
        if not rule.get("enabled", True):
            continue

        if rule["id"] not in head_rules:
            renamed = renamed_rule(rule, [head for head in head_rules.values() if head["id"] not in base_ids])

            if renamed is None:
                problems.append(f"regex_rules.{rule['id']}: removed")
            elif renamed.get("max_uses", 0) > rule.get("max_uses", 0):
                problems.append(
                    f"regex_rules.{rule['id']} (now {renamed['id']}).max_uses: {rule.get('max_uses', 0)} -> {renamed['max_uses']}"
                )
        elif not head_rules[rule["id"]].get("enabled", True):
            problems.append(f"regex_rules.{rule['id']}: turned off (enabled = false)")

    return problems


def check_lint_caps(requested):
    """(exit code, message) of this tree's LintRules.toml against the base revision's."""

    revision = base_revision(requested)
    base_text = git_output(["show", f"{revision}:{RULES_PATH}"]) if revision else None

    if base_text is None and requested:
        return 1, f"check_lint_caps: FAIL: cannot read {RULES_PATH} at the requested base {requested!r}"

    if base_text is None:
        return 0, "check_lint_caps: no base revision to compare with (no main branch): passed without a comparison"

    raised = raised_caps(base_text, (ROOT / RULES_PATH).read_text(encoding="utf-8"))

    if raised:
        return 1, f"check_lint_caps: FAIL: caps raised since {revision[:12]} (caps only shrink):\n  " + "\n  ".join(raised)

    return 0, f"check_lint_caps: ok, no cap is higher than at {revision[:12]}"


LINT_CAPS_FIXTURE = """
[header_comment_spacing]
max_uses = 4
[hot_containers]
max_uses = [{ path = "Source/A.cpp", name = "mutex", count = 3, reason = "r" }]
[nested_anonymous_namespaces]
max_allowed = 2
[function_length]
max_lines = 100
[control_nesting]
max_depth = 3
allowed = { "Source/A.cpp:F" = { max = 4, reason = "r" } }
[[regex_rules]]
id = "rule_a"
max_uses = 10
[[regex_rules]]
id = "rule_b"
max_uses = 0
"""


def selftest_lint_caps():
    failures = 0

    cases = (
        ("an unchanged file raises nothing", LINT_CAPS_FIXTURE, []),
        ("a lower cap is fine", LINT_CAPS_FIXTURE.replace("max_uses = 10", "max_uses = 9"), []),
        ("a regex cap raised", LINT_CAPS_FIXTURE.replace("max_uses = 10", "max_uses = 11"), ["regex_rules.rule_a.max_uses: 10 -> 11"]),
        (
            "a rule that had no debt gets some",
            LINT_CAPS_FIXTURE.replace('id = "rule_b"\nmax_uses = 0', 'id = "rule_b"\nmax_uses = 1'),
            ["regex_rules.rule_b.max_uses: 0 -> 1"],
        ),
        (
            "the comment spacing cap raised",
            LINT_CAPS_FIXTURE.replace("max_uses = 4", "max_uses = 5"),
            ["header_comment_spacing.max_uses: 4 -> 5"],
        ),
        (
            "a hot container entry raised",
            LINT_CAPS_FIXTURE.replace("count = 3", "count = 4"),
            ["hot_containers.max_uses[Source/A.cpp:mutex]: 3 -> 4"],
        ),
        (
            "the nested namespace cap raised",
            LINT_CAPS_FIXTURE.replace("max_allowed = 2", "max_allowed = 3"),
            ["nested_anonymous_namespaces.max_allowed: 2 -> 3"],
        ),
        (
            "a nesting exception raised",
            LINT_CAPS_FIXTURE.replace("max = 4", "max = 5"),
            ["control_nesting.allowed[Source/A.cpp:F]: 4 -> 5"],
        ),
        (
            "a rule removed",
            LINT_CAPS_FIXTURE.replace('[[regex_rules]]\nid = "rule_b"\nmax_uses = 0\n', ""),
            ["regex_rules.rule_b: removed"],
        ),
        (
            "a rule turned off",
            LINT_CAPS_FIXTURE.replace('id = "rule_b"\nmax_uses = 0', 'id = "rule_b"\nenabled = false\nmax_uses = 0'),
            ["regex_rules.rule_b: turned off (enabled = false)"],
        ),
        (
            "the function length limit raised",
            LINT_CAPS_FIXTURE.replace("max_lines = 100", "max_lines = 200"),
            ["function_length.max_lines: 100 -> 200"],
        ),
        ("the nesting depth raised", LINT_CAPS_FIXTURE.replace("max_depth = 3", "max_depth = 4"), ["control_nesting.max_depth: 3 -> 4"]),
        (
            "a rule renamed with the same cap",
            LINT_CAPS_FIXTURE.replace('id = "rule_b"', 'id = "rule_b_renamed"\ndescription = "reworded"'),
            [],
        ),
        (
            "a rule renamed with a higher cap",
            LINT_CAPS_FIXTURE.replace('id = "rule_b"\nmax_uses = 0', 'id = "rule_b_renamed"\nmax_uses = 1'),
            ["regex_rules.rule_b (now rule_b_renamed).max_uses: 0 -> 1"],
        ),
        ("a new rule may start with debt", LINT_CAPS_FIXTURE + '[[regex_rules]]\nid = "rule_c"\nmax_uses = 50\n', []),
    )

    for name, head_text, expected in cases:
        found = raised_caps(LINT_CAPS_FIXTURE, head_text)

        if found != expected:
            print(f"selftest failed: {name}: {found}, expected {expected}")
            failures += 1

    return failures


def run_lint_caps(arguments):
    requested = requested_base(arguments)
    failures = selftest_lint_caps() if "--selftest" in arguments else 0
    code, message = check_lint_caps(requested)
    print(message)

    return 1 if failures or code else 0


# ---- rule allocations -----------------------------------------------------------------------------------------
# The counted `operator new` budgets of the allocation tests only shrink, the same rule lint-caps holds for the lint caps.
#
# How it works:
#   - The allocation tests (Source/*/Tests/*AllocationTests.cpp) replace the global operator new.
#   - They count the calls of one piece of work: a warmed recompile, a drag frame, a draw list.
#   - They compare the count with a named constant such as `WARMED_FRAME_OPERATOR_NEW_LIMIT = 0`, the budget.
#
# What counts as a budget:
#   - A `constexpr` integer whose name contains OPERATOR_NEW or ALLOCATIONS, in a file named *AllocationTests.cpp.
#
# What is reported:
#   - A budget higher than at the merge base with main, because it would let more allocations pass.
#   - A budget that was deleted.
#
# Allowed:
#   - A new file or a new constant may start at any value: it is reviewed once.
#   - Lowering one is always fine.
#
# Base:
#   - `git merge-base HEAD main` (then origin/main), or the --base revision, which must resolve.
#   - Without a base (no git, no main) the check passes and says so.
#
# Limits:
#   - This rule only compares the constants.
#   - The test executables do the counting (Source/Editor/Tests/EditorAllocationTests.cpp).

TEST_FILE_PATTERN = re.compile(r"^Source/.+/Tests/[^/]*AllocationTests\.cpp$")
BUDGET_PATTERN = re.compile(r"constexpr\s+\w+\s+([A-Z0-9_]*(?:OPERATOR_NEW|ALLOCATIONS)[A-Z0-9_]*)\s*=\s*(\d+)\s*;")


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


def check_allocation_budgets(requested):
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


ALLOCATION_FIXTURE_PATH = "Source/Editor/Tests/EditorAllocationTests.cpp"

ALLOCATION_FIXTURE = """
namespace
{
	constexpr u32 WARM_UP_FRAMES = 4;
	constexpr u64 UNTRACED_RECOMPILE_ALLOCATIONS = 2;
	constexpr u64 DRAG_FRAME_OPERATOR_NEW_LIMIT = 11;
	constexpr u64 WARMED_FRAME_OPERATOR_NEW_LIMIT = 0;
}
"""


def selftest_allocations():
    failures = 0
    other = "Source/Material/Tests/MaterialAllocationTests.cpp"

    cases = (
        ("an unchanged file raises nothing", {ALLOCATION_FIXTURE_PATH: ALLOCATION_FIXTURE}, []),
        ("a lower budget is fine", {ALLOCATION_FIXTURE_PATH: ALLOCATION_FIXTURE.replace("= 11;", "= 10;")}, []),
        (
            "a non-budget constant may change",
            {ALLOCATION_FIXTURE_PATH: ALLOCATION_FIXTURE.replace("WARM_UP_FRAMES = 4", "WARM_UP_FRAMES = 40")},
            [],
        ),
        (
            "a budget raised",
            {ALLOCATION_FIXTURE_PATH: ALLOCATION_FIXTURE.replace("= 11;", "= 12;")},
            [f"{ALLOCATION_FIXTURE_PATH}:DRAG_FRAME_OPERATOR_NEW_LIMIT: 11 -> 12"],
        ),
        (
            "the zero budget gets room",
            {
                ALLOCATION_FIXTURE_PATH: ALLOCATION_FIXTURE.replace(
                    "WARMED_FRAME_OPERATOR_NEW_LIMIT = 0", "WARMED_FRAME_OPERATOR_NEW_LIMIT = 1"
                )
            },
            [f"{ALLOCATION_FIXTURE_PATH}:WARMED_FRAME_OPERATOR_NEW_LIMIT: 0 -> 1"],
        ),
        (
            "a budget deleted",
            {ALLOCATION_FIXTURE_PATH: ALLOCATION_FIXTURE.replace("\tconstexpr u64 UNTRACED_RECOMPILE_ALLOCATIONS = 2;\n", "")},
            [f"{ALLOCATION_FIXTURE_PATH}:UNTRACED_RECOMPILE_ALLOCATIONS: deleted (was 2)"],
        ),
        (
            "a budget renamed counts as deleted, the new name is a new budget",
            {ALLOCATION_FIXTURE_PATH: ALLOCATION_FIXTURE.replace("UNTRACED_RECOMPILE_ALLOCATIONS", "RECOMPILE_ALLOCATIONS_NOW")},
            [f"{ALLOCATION_FIXTURE_PATH}:UNTRACED_RECOMPILE_ALLOCATIONS: deleted (was 2)"],
        ),
        (
            "a file removed",
            {},
            [
                f"{ALLOCATION_FIXTURE_PATH}:DRAG_FRAME_OPERATOR_NEW_LIMIT: deleted with its file (was 11)",
                f"{ALLOCATION_FIXTURE_PATH}:UNTRACED_RECOMPILE_ALLOCATIONS: deleted with its file (was 2)",
                f"{ALLOCATION_FIXTURE_PATH}:WARMED_FRAME_OPERATOR_NEW_LIMIT: deleted with its file (was 0)",
            ],
        ),
        ("a new file may start at any value", {ALLOCATION_FIXTURE_PATH: ALLOCATION_FIXTURE, other: ALLOCATION_FIXTURE}, []),
        (
            "a new budget may start at any value",
            {ALLOCATION_FIXTURE_PATH: ALLOCATION_FIXTURE + "constexpr u64 NEW_ALLOCATIONS = 99;\n"},
            [],
        ),
    )

    for name, head_files, expected in cases:
        found = changed_budgets({ALLOCATION_FIXTURE_PATH: ALLOCATION_FIXTURE}, head_files)

        if found != expected:
            print(f"selftest failed: {name}: {found}, expected {expected}")
            failures += 1

    return failures


def run_allocations(arguments):
    requested = requested_base(arguments)
    failures = selftest_allocations() if "--selftest" in arguments else 0
    code, message = check_allocation_budgets(requested)
    print(message)

    return 1 if failures or code else 0


# ---- rule links -----------------------------------------------------------------------------------------------
# The links of every Markdown file under Docs/ and of README.md and the code point at each other.
#
# WHAT IT CHECKS
#     1. Every relative Markdown link in the checked files resolves to an existing file.
#     2. A link ending in #L<first>[-L<last>] names lines that exist in the target file.
#     3. When the link names one identifier, that identifier occurs near the first linked line.
#        It must be within SYMBOL_WINDOW_LINES lines of code after that line.
#        A comment block that leads the definition does not count: a range may start on it.
#        This catches a page whose line numbers drifted after the code moved.
#
#     4. A link to a Markdown file with a #heading fragment names a heading that exists there.
#     5. Every `// Guide: Docs/Learn/<file>.md` comment in Source/ and Tools/ names a guide that exists.
#     6. Every guide under Docs/Learn (except README.md) is named by at least one such comment.
#     7. Every guide has a Mermaid block, balanced code fences and a "Without the VS Code extension" section.
#
# A link names an identifier in check 3 when its text is one of these:
#     - a code span of one (for example [`HandlePool`](../../Source/Core/HandlePool.h#L32));
#     - a plain CamelCase, snake_case or A::B name (for example [RebuildTopologicalOrder](../../Source/Graph/Graph.cpp#L905-L972));
#     - a source file name that follows a code span and an opening bracket (for example `CanReach` ([Graph.cpp](...#L843-L875))).
#
# HOW TO MAKE YOUR OWN
#     - A new guide is a file in Docs/Learn that follows the pattern of Docs/Learn/README.md.
#       The pattern: problem, small example, a Mermaid diagram, then the real code with links.
#     - Add `// Guide: Docs/Learn/<file>.md` to the main header of the subsystem and run this rule.

DOCS_FOLDER = ROOT / "Docs"
GUIDE_FOLDER = DOCS_FOLDER / "Learn"
ROOT_MARKDOWN_FILES = ("README.md",)
CODE_FOLDERS = ("Source", "Tools")
CODE_SUFFIXES = {".h", ".hpp", ".cpp", ".hlsl"}
SYMBOL_WINDOW_LINES = 6  # the linked identifier must appear this many lines after the first linked line, at most
LINK_SKIPPED_FOLDERS = {"build", "Build", "thirdparty", "ThirdParty", "node_modules", ".git"}
REQUIRED_SECTION = "without the vs code extension"
LINK_PATTERN = re.compile(r"\[([^\]]*)\]\(([^)\s]+)\)")
LINE_FRAGMENT_PATTERN = re.compile(r"^L(\d+)(?:-L(\d+))?$")
NAME_PATTERN = re.compile(r"^([A-Za-z_]\w*(?:::[A-Za-z_]\w*)*)(?:\(\))?$")
NAME_BEFORE_LINK_PATTERN = re.compile(r"`([A-Za-z_][\w:]*)(?:\(\))?`\s*\($")
SOURCE_FILE_NAME_PATTERN = re.compile(r"\.(?:h|hpp|cpp|hlsl|hlsli|py)$")
COMMENT_PREFIXES = ("//", "/*", "*")
GUIDE_COMMENT_PATTERN = re.compile(r"^\s*//\s*Guide:\s*(Docs/Learn/[\w.-]+\.md)\s*$")
HEADING_PATTERN = re.compile(r"^(#{1,6})\s+(.*?)\s*#*\s*$")


def heading_slug(text):
    """The anchor GitHub makes for a heading: lower case, punctuation dropped, spaces to hyphens."""

    text = re.sub(r"`", "", text.strip().lower())
    text = re.sub(r"[^\w\- ]", "", text)

    return text.replace(" ", "-")


def read_lines(path):
    return path.read_text(encoding="utf-8").splitlines()


def default_markdown_files(root):
    """Every Markdown file under root/Docs and the root-level ones (README.md), in a fixed order."""

    files = sorted((root / "Docs").rglob("*.md"))
    files.extend(root / name for name in ROOT_MARKDOWN_FILES if (root / name).exists())

    return files


def linked_symbol(line, match):
    """The identifier a link names, or None: a code span of one name, a plain CamelCase / snake_case / A::B name, or a source file
    name right after "`Name` (". Plain words such as "Renderer" name a topic, not a line, and are not checked."""

    text = match.group(1).strip()
    core = text.strip("`")
    name = NAME_PATTERN.match(core)

    if name:
        symbol = name.group(1).split("::")[-1]
        is_code_span = text.startswith("`") and text.endswith("`")
        is_code_name = any(character.isupper() for character in symbol[1:]) or "_" in symbol or "::" in core

        if is_code_span or is_code_name:
            return symbol

    before = NAME_BEFORE_LINK_PATTERN.search(line[: match.start()])

    if before and SOURCE_FILE_NAME_PATTERN.search(core):
        return before.group(1).split("::")[-1]

    return None


def symbol_window(target_lines, first):
    """The text a linked name must be in: from the first linked line (1-based) to SYMBOL_WINDOW_LINES lines after the first line
    that is not blank or comment, so a range may start on the comment block that leads a definition."""

    index = first - 1

    while index < len(target_lines) and (target_lines[index].strip() == "" or target_lines[index].strip().startswith(COMMENT_PREFIXES)):
        index += 1

    return "\n".join(target_lines[first - 1 : index + SYMBOL_WINDOW_LINES])


def collect_headings(path):
    slugs = set()
    seen = {}  # GitHub numbers a repeated heading: heading, heading-1, heading-2
    in_fence = False

    for line in read_lines(path):
        if line.startswith("```"):
            in_fence = not in_fence

        if in_fence:
            continue

        match = HEADING_PATTERN.match(line)

        if match:
            slug = heading_slug(match.group(2))
            count = seen.get(slug, 0)
            unique = slug if count == 0 else f"{slug}-{count}"

            while unique in slugs:  # "## Part 1" already took part-1: the next repeat of "Part" goes on to part-2, as on GitHub
                count += 1
                unique = f"{slug}-{count}"

            slugs.add(unique)
            seen[slug] = count + 1

    return slugs


def check_markdown(path, problems, heading_cache=None):
    lines = read_lines(path)
    in_fence = False
    fence_count = 0
    has_mermaid = False
    has_required_section = False

    for number, line in enumerate(lines, start=1):
        if line.startswith("```"):
            fence_count += 1
            in_fence = not in_fence

            if in_fence and line.strip() == "```mermaid":
                has_mermaid = True

            continue

        heading = HEADING_PATTERN.match(line) if not in_fence else None

        if heading and heading.group(2).strip().lower() == REQUIRED_SECTION:
            has_required_section = True

        if in_fence:
            continue

        for match in LINK_PATTERN.finditer(line):
            check_link(path, number, linked_symbol(line, match), match.group(2), problems, heading_cache)

    if fence_count % 2 != 0:
        problems.append(f"{path}: a code fence is never closed")

    if path.parent == GUIDE_FOLDER and path.name != "README.md":
        if not has_mermaid:
            problems.append(f"{path}: no ```mermaid block")

        if not has_required_section:
            problems.append(f'{path}: no "Without the VS Code extension" section')


def check_link(source, line_number, symbol, target, problems, heading_cache=None):
    """One link; `symbol` is the identifier it names (linked_symbol) or None."""

    if re.match(r"^[A-Za-z][A-Za-z0-9+.-]*:", target):  # http:, https:, mailto:
        return

    shown = source.relative_to(ROOT) if source.is_relative_to(ROOT) else source
    where = f"{shown}:{line_number}"
    path_part, _, fragment = target.partition("#")
    path_part = urllib.parse.unquote(path_part)  # %20 is a space in the file name
    destination = source if path_part == "" else (source.parent / path_part).resolve()

    if not destination.exists():
        problems.append(f"{where}: link target does not exist: {target}")

        return

    if destination.is_dir() or not fragment:
        return

    line_match = LINE_FRAGMENT_PATTERN.match(fragment)

    if line_match:
        first = int(line_match.group(1))
        last = int(line_match.group(2) or first)
        target_lines = read_lines(destination)

        if first < 1 or last < first or last > len(target_lines):
            problems.append(f"{where}: lines {first}-{last} do not exist in {path_part} ({len(target_lines)} lines)")

            return

        if symbol:
            # Counted from the first linked line: a wide #L1-L500 range must not accept the symbol anywhere inside it.
            if not re.search(r"\b" + re.escape(symbol) + r"\b", symbol_window(target_lines, first)):
                problems.append(f"{where}: `{symbol}` is not at {path_part}#L{first} (the code moved?)")

        return

    if destination.suffix == ".md":
        if heading_cache is None:
            heading_cache = {}

        if destination not in heading_cache:
            heading_cache[destination] = collect_headings(destination)

        headings = heading_cache[destination]

        if heading_slug(fragment) not in headings and fragment not in headings:
            problems.append(f"{where}: no heading #{fragment} in {path_part or source.name}")


def code_files():
    for folder in CODE_FOLDERS:
        for directory, dirs, files in os.walk(ROOT / folder):
            dirs[:] = [name for name in dirs if name not in LINK_SKIPPED_FOLDERS and not name.lower().startswith("build")]

            for name in files:
                if Path(name).suffix in CODE_SUFFIXES:
                    yield Path(directory) / name


def check_comments(guides, problems):
    named = set()

    for path in code_files():
        try:
            lines = read_lines(path)[:40]  # the comment sits in the file header
        except (OSError, UnicodeDecodeError):
            continue

        for number, line in enumerate(lines, start=1):
            match = GUIDE_COMMENT_PATTERN.match(line)

            if match:
                guide = ROOT / match.group(1)
                named.add(guide.name)

                if not guide.exists():
                    problems.append(f"{path.relative_to(ROOT)}:{number}: guide does not exist: {match.group(1)}")

    for guide in guides:
        if guide.parent == GUIDE_FOLDER and guide.name != "README.md" and guide.name not in named:
            problems.append(f"{guide.relative_to(ROOT)}: no code header says `// Guide: Docs/Learn/{guide.name}`")


# The names the selftest page links to a stale line (the code of the fake tree defines each one far below the linked line).
EXPECTED_STALE_ANCHORS = ["stale_code_span", "StalePlainName", "StaleAfterSpan"]


def selftest_anchors(root):
    """A fake tree with Docs/Modules/M.md: links that are right (on the definition, on its leading comment block, a topic word)
    and links on the same names that are stale. Returns (the names reported, the default file set relative to root)."""

    (root / "Source").mkdir()
    code = ["// header"] * 3 + ["", "// A comment block", "// that leads the definition", "// and goes on", ""]
    code += ["void RightName();"] + ["void filler();"] * 11  # RightName is at line 9
    code += ["void stale_code_span();", "void StalePlainName();", "void StaleAfterSpan();"]  # 21, 22, 23: out of the window
    (root / "Source" / "A.cpp").write_text("\n".join(code) + "\n", encoding="utf-8")
    (root / "Docs" / "Modules").mkdir(parents=True)
    (root / "Docs" / "Learn").mkdir()
    (root / "Docs" / "Learn" / "G.md").write_text("# G\n", encoding="utf-8")
    (root / "README.md").write_text("# R\n", encoding="utf-8")
    page = root / "Docs" / "Modules" / "M.md"

    page.write_text(
        "[`RightName`](../../Source/A.cpp#L9) [RightName](../../Source/A.cpp#L5-L9) `RightName` ([A.cpp](../../Source/A.cpp#L5))\n"
        "[Source](../../Source/A.cpp#L1) [`stale_code_span`](../../Source/A.cpp#L1)\n"
        "[StalePlainName](../../Source/A.cpp#L1-L20)\n"
        "`StaleAfterSpan` ([A.cpp](../../Source/A.cpp#L1))\n",
        encoding="utf-8",
    )

    found = []
    check_markdown(page, found)
    names = [re.search(r"`(\w+)` is not at", problem).group(1) for problem in found if "is not at" in problem]
    default_names = [path.relative_to(root).as_posix() for path in default_markdown_files(root)]

    return names, default_names


def selftest_links():
    """The judgements of this rule on a temporary guide: no repository file is read. Returns the exit code."""

    with tempfile.TemporaryDirectory() as folder:
        root = Path(folder)
        (root / "with space.md").write_text("# Title\n\n## Part\n\n## Part\n", encoding="utf-8")
        headings = collect_headings(root / "with space.md")
        guide = root / "guide.md"
        guide.write_text("x", encoding="utf-8")
        problems = []

        for target in ("with%20space.md", "with%20space.md#part-1", "with%20space.md#part-2", "missing%20file.md"):
            check_link(guide, 1, "t", target, problems)

        cache = {}
        cached_problems = []
        check_link(guide, 1, None, "with%20space.md#part-1", cached_problems, cache)
        (root / "with space.md").write_text("# Changed\n", encoding="utf-8")
        check_link(guide, 2, None, "with%20space.md#part-1", cached_problems, cache)
        (root / "numbered.md").write_text("## Part\n\n## Part\n\n## Part 1\n\n## Part\n", encoding="utf-8")
        numbered = collect_headings(root / "numbered.md")
        anchor_problems, default_names = selftest_anchors(root)

    failures = []

    if cached_problems or len(cache) != 1:
        failures.append(f"heading links reuse the cached target: {cached_problems}")

    if numbered != {"part", "part-1", "part-1-1", "part-2"}:
        failures.append(f"a repeat never reuses a slug that a heading already has: {sorted(numbered)}")

    if headings != {"title", "part", "part-1"}:
        failures.append(f"a repeated heading is numbered like GitHub does: {sorted(headings)}")

    if anchor_problems != EXPECTED_STALE_ANCHORS:
        failures.append(f"a stale anchor in Docs/Modules is reported, a right one is not: {anchor_problems}")

    if default_names != ["Docs/Learn/G.md", "Docs/Modules/M.md", "README.md"]:
        failures.append(f"the default file set is every .md under Docs/ and README.md: {default_names}")

    if len(problems) != 2 or "part-2" not in problems[0] or "missing%20file.md" not in problems[1]:
        failures.append(f"a %20 link resolves, a repeated heading has -1, anything else is reported: {problems}")

    for failure in failures:
        print("selftest failed:", failure)

    print("check_doc_links selftest: " + ("failed" if failures else "ok"))

    return 1 if failures else 0


def run_links(arguments):
    if "--selftest" in arguments:
        return selftest_links()

    parser = argparse.ArgumentParser(
        prog="CheckRepository.py --rule links", description="Checks the links of the Markdown pages and the Guide comments in the code."
    )
    parser.add_argument("files", nargs="*", help="Markdown files to check (default: every .md under Docs/ and README.md)")
    parser.add_argument("--no-comments", action="store_true", help="skip the checks of the `// Guide:` comments")
    options = parser.parse_args(arguments)

    if options.files:
        markdown_files = [Path(name).resolve() for name in options.files]
    else:
        markdown_files = default_markdown_files(ROOT)

    if not markdown_files:
        print("no Markdown files found under Docs/", file=sys.stderr)

        return 2

    problems = []
    heading_cache = {}

    for path in markdown_files:
        if not path.exists():
            print(f"missing file: {path}", file=sys.stderr)

            return 2

        check_markdown(path, problems, heading_cache)

    if not options.no_comments:
        check_comments(sorted(GUIDE_FOLDER.glob("*.md")), problems)

    for problem in problems:
        print(problem)

    print(f"check_doc_links: {len(markdown_files)} files, {len(problems)} problems")

    return 1 if problems else 0


# ---- rule names -----------------------------------------------------------------------------------------------
# Every folder and file name of ours is PascalCase, and every path written in a text file spells it that way.
# --full also makes a tracked file that is not on disk (a sparse work tree) a problem.
#
# Kept in their native spelling:
#   - Folders that start with a dot.
#   - The names a tool or a linker looks up exactly (NATIVE_NAMES).
#   - The bundled libraries under ThirdParty and the patches for them.
#
# Rule 1:
#   - Each part of a tracked path starts with a capital and joins no lower-case word with `-` or `_`.
#
# Rule 2:
#   - A path written in a text file that names a tracked file or folder uses its spelling.
#   - Why: a case-sensitive file system finds nothing otherwise.
#   - A folder below Build/ starts with a capital (Tools/Toolchains.py, PRESET_FOLDERS).
#
# Rule 2 also covers:
#   - A bare file name (`Courtyard.exr`).
#   - The folders our tools write: `Build`, `Out`, `Tools/Bin`, `Build/<Folder>/Bin`, also in a Python join.
#   - The relative imports of TypeScript and JavaScript files.
#   - The compiled files a TypeScript project names: `Out/Source/Extension.js` is built from `Source/Extension.ts`.
#
# Rule 3:
#   - The name of a tracked file on disk is spelled as in git.
#   - Why: a case-insensitive disk keeps the old case of a renamed file until it is checked out again.
#
# Skipped:
#   - A line that holds `path-names: ignore`: it quotes a path of another repository or an old name shown as history.
#   - Without all files on disk (a sparse work tree) the text of the missing files is not checked. The run says how many.

NATIVE_NAMES = frozenset(
    (
        "package.json",
        "package-lock.json",
        "tsconfig.json",
        "c_cpp_properties.json",
        "pyproject.toml",
        "compile_flags.txt",
        "commit-msg",
        "pre-commit",
        "libmincore.a",
        "libmincore.dll.a",
        "mincore.lib",
        "basisu_miniz.h",
    )
)

ALLOWED_STEMS = frozenset(("Gcc_x86_64-pc-windows",))  # a target triple
NATIVE_BUILD_NAMES = frozenset(("vcvars64.bat",))  # VC\Auxiliary\Build\vcvars64.bat is the path of Visual Studio
# Folders beside the program and inside the phone packages, as the running program names them.
RUNTIME_FOLDERS = ("Examples/", "Fonts/", "Models/", "Shaders/", "Tours/")
URL = re.compile(r"https?://[^\s)\]\"'`<>]+")
WRITTEN_PATH = re.compile(r"[A-Za-z0-9_.\-]+(?:(?:\\\\|[/\\])[A-Za-z0-9_.\-]+)+")
BUILD_FOLDER = re.compile(r"\bBuild(?:\\\\|[/\\])([a-z][A-Za-z0-9_.\-]*)")
BUILD_JOINED = re.compile(r"\"Build\" / f?\"([a-z][A-Za-z0-9_.\-]*)")
IGNORE_MARKER = "path-names: ignore"  # on a line: its paths are quoted (another repository, an old name shown as history)

GENERATED_ROOTS = {
    "build": "Build",
    "out": "Out",
    "dist": "Dist",
}  # folders our tools write; lower case at the start of a written path is wrong

NATIVE_PATH_TAILS = ("build/cmake/",)  # a folder of an SDK (the Android NDK and the OpenHarmony/HarmonyOS SDK keep build/cmake)

# What our tools write below those folders: the first part after build/ is a preset (Tools/Toolchains.py), after out/ the compiled
# TypeScript. Anything else (build/install, build/outputs of Gradle, `out/inout` in prose) is not ours.
GENERATED_CHILDREN = {
    "build": ("msvc", "clang", "window", "zig", "gcc", "linux", "android", "ohos", "native"),
    "out": ("source", "tests"),
    "dist": ("prismlab", "codeformat", "sha256sums"),
}

SOURCE_EXTENSIONS = (".c", ".cc", ".cpp", ".h", ".hpp", ".inl", ".ts", ".tsx", ".js", ".py", ".java", ".kt")  # a single \ is an escape

STANDARD_HEADERS = frozenset(
    (
        "assert.h",
        "complex.h",
        "ctype.h",
        "errno.h",
        "fenv.h",
        "float.h",
        "inttypes.h",
        "limits.h",
        "locale.h",
        "math.h",
        "setjmp.h",
        "signal.h",
        "stdalign.h",
        "stdarg.h",
        "stdatomic.h",
        "stdbool.h",
        "stddef.h",
        "stdint.h",
        "stdio.h",
        "stdlib.h",
        "string.h",
        "threads.h",
        "time.h",
        "uchar.h",
        "wchar.h",
        "wctype.h",
        "pthread.h",
        "unistd.h",
        "windows.h",
    )
)  # headers of the system: a comment that names one is not naming a file of ours

OWN_FILE = "Tools/CheckRepository.py"
OWN_SECTION = b"# ---- rule names"  # from here on this file spells paths wrongly on purpose, in the fixtures
QUOTES_AROUND = ("\"'`<(", "\"'`>)")
PATH_START_CHARACTERS = " \t\"'`(=,:[<"  # what may stand in front of a written path that starts at one of GENERATED_ROOTS
BUILD_BIN = re.compile(r"\bBuild/[A-Za-z0-9_.\-]+/(bin)\b")  # CMake writes Build/<Folder>/Bin/<Config>
PYTHON_BUILD_BIN = re.compile(r"[A-Za-z_]*[bB]uild[A-Za-z_]*(?:\([^()]*\))?\s*/\s*\"(bin)\"")  # build_folder(preset) / "bin"
BARE_NAME = re.compile(r"(?<![A-Za-z0-9_.\-/\\])[A-Za-z0-9_][A-Za-z0-9_.\-]*\.[A-Za-z][A-Za-z0-9]{0,7}(?![A-Za-z0-9_\-/\\])")
IMPORT_SPECIFIER = re.compile(r"(?:\bfrom\s*|\brequire\(\s*|\bimport\(\s*)['\"](\.[^'\"]*)['\"]")
INCLUDE_ROOTS = ("Source", "Tools")  # the folders a quoted #include is also looked up in
IMPORT_SUFFIXES = ("", ".ts", ".tsx", ".js", ".json", "/index.ts", "/index.js")
COMPILED_OUTPUT = re.compile(r"\bOut/([A-Za-z0-9_./\-]+)\.js\b")  # tsc writes Out/<path of the source>.js


def is_bundled(path):
    """A file of a library under ThirdParty, or a patch for one: its name is the library's."""

    parts = path.split("/")

    if parts[0] != "ThirdParty" or len(parts) < 3:
        return False

    return parts[1] != "Patches" or len(parts) > 3


def name_problem(name):
    """Why one part of a path is not PascalCase, or an empty string."""

    if name.startswith(".") or name in NATIVE_NAMES:
        return ""

    stem = re.sub(r"^\d+[-_]", "", name.partition(".")[0])

    if stem in ALLOWED_STEMS:
        return ""

    return f"`{name}` is not PascalCase" if stem[:1].islower() or re.search(r"[-_][a-z]", stem) else ""


def tracked_name_problems(paths):
    problems = {}

    for path in paths:
        if path.startswith(".") or is_bundled(path):
            continue

        parts = path.split("/")

        if parts[:2] == ["ThirdParty", "Patches"]:
            parts = parts[:2]  # the folders in it are named as the libraries are
        elif parts[0] == "ThirdParty" and len(parts) == 2 and "." not in parts[1]:
            parts = parts[:1]  # a submodule is named as its library is

        for index, part in enumerate(parts):
            problem = name_problem(part)

            if problem:
                problems.setdefault("/".join(parts[: index + 1]), problem)

    return [f"{path}: {problem}" for path, problem in problems.items()]


def spellings_of(paths):
    """Lower-cased path of every tracked file and folder -> its spelling."""

    spellings = {}

    for path in paths:
        parts = path.split("/")

        for length in range(1, len(parts) + 1):
            name = "/".join(parts[:length])
            spellings[name.lower()] = name

    return spellings


def base_names_of(paths):
    """Lower-cased file name -> the set of its spellings, over the tracked files that are ours (not the bundled libraries)."""

    names = {}

    for path in paths:
        if not is_bundled(path) and not path.startswith("ThirdParty/"):
            name = posixpath.basename(path)
            names.setdefault(name.lower(), set()).add(name)

    return names


def typescript_projects(paths):
    """The folders that hold a tracked tsconfig.json; tsc writes their compiled files below <folder>/Out."""

    return sorted(posixpath.dirname(path) for path in paths if posixpath.basename(path) == "tsconfig.json")


def generated_folder_problems(path, number, line):
    """Our output folders written in the wrong case: build/..., out/..., Tools/bin, Build/<Folder>/bin, `build_folder(x) / "bin"`."""

    problems = []

    for match in WRITTEN_PATH.finditer(line):
        raw = match.group(0)
        parts = re.sub(r"\\\\|\\", "/", raw).split("/")

        if "\\" in raw and "\\\\" not in raw and "/" not in raw and path.endswith(SOURCE_EXTENSIONS):
            continue  # `build\nthen` in a C string is a word and an escape, not a folder

        before = line[match.start() - 1] if match.start() > 0 else " "
        written = "/".join(parts)
        wanted = GENERATED_ROOTS.get(parts[0])
        children = GENERATED_CHILDREN.get(parts[0], ())
        is_ours = len(parts) > 1 and parts[1].lower().startswith(children)

        if wanted and is_ours and before in PATH_START_CHARACTERS and not written.startswith(NATIVE_PATH_TAILS):
            problems.append(f"{path}:{number}: `{written}`: the folder is `{wanted}`")

        if parts[0] == "Tools" and len(parts) > 1 and parts[1] == "bin":
            problems.append(f"{path}:{number}: `{written}`: the folder is `Tools/Bin`")

    for pattern in (BUILD_BIN, PYTHON_BUILD_BIN):
        for match in pattern.finditer(line):
            problems.append(f"{path}:{number}: `{match.group(0)}`: the folder CMake writes is `Bin`")

    return problems


def is_quoted(line, match):
    """True when the match stands directly between quotes, backticks, <> or ()."""

    before = line[match.start() - 1] if match.start() > 0 else " "
    after = line[match.end()] if match.end() < len(line) else " "

    return before in QUOTES_AROUND[0] and after in QUOTES_AROUND[1]


def bare_name_problems(path, number, line, base_names):
    """A file name without a folder (`courtyard.exr`) whose only tracked spelling has another case."""

    problems = []

    if re.match(r"\s*#\s*include\s*<", line):
        return problems  # <assert.h>: a header of the system

    for match in BARE_NAME.finditer(line):
        token = match.group(0).rstrip(".")

        if token in STANDARD_HEADERS:
            continue

        if len(token.rsplit(".", 1)[-1]) == 1 and not is_quoted(line, match):
            continue  # `color.h` and `device.w` in code are member accesses; a header is named in quotes, backticks or <>

        spelled = base_names.get(token.lower())

        if spelled and token not in spelled:
            problems.append(f"{path}:{number}: `{token}` is spelled `{sorted(spelled)[0]}`")

    return problems


def import_problems(path, text, spellings):
    """The relative imports of a TypeScript or JavaScript file: each names a tracked file with exactly this spelling."""

    problems = []

    if not path.endswith((".ts", ".tsx", ".js")):
        return problems

    for number, line in enumerate(text.splitlines(), 1):
        if IGNORE_MARKER in line:
            continue

        for match in IMPORT_SPECIFIER.finditer(line):
            wanted = posixpath.normpath(posixpath.join(posixpath.dirname(path), match.group(1)))
            found = [spellings.get((wanted + suffix).lower()) for suffix in IMPORT_SUFFIXES]

            if any(spelled == wanted + suffix for spelled, suffix in zip(found, IMPORT_SUFFIXES)):
                continue

            real = next((spelled for spelled in found if spelled), None)

            if real:
                problems.append(f"{path}:{number}: the import `{match.group(1)}` is the file `{real}`")

    return problems


def compiled_output_problems(path, text, spellings, projects):
    """`Out/Source/Extension.js` in a TypeScript project names the source `Source/Extension.ts` with exactly this spelling."""

    project = next((folder for folder in projects if path.startswith(folder + "/")), None)
    problems = []

    if project is None:
        return problems

    for number, line in enumerate(text.splitlines(), 1):
        if IGNORE_MARKER in line:
            continue

        for match in COMPILED_OUTPUT.finditer(line.replace("\\", "/")):
            stem = f"{project}/{match.group(1)}"
            sources = [spellings.get((stem + extension).lower()) for extension in (".ts", ".tsx", ".js")]

            if stem + ".ts" in sources or stem + ".tsx" in sources or stem + ".js" in sources:
                continue

            real = next((spelled for spelled in sources if spelled), None)

            if real:
                problems.append(f"{path}:{number}: `Out/{match.group(1)}.js` is built from `{real}`")

    return problems


def disk_spelling_problems(paths, root=ROOT, listdir=os.listdir):
    """A tracked path whose folder on disk holds the same name in another case (a case-insensitive disk keeps the old case)."""

    problems = {}
    listings = {}

    for path in paths:
        if path.startswith(".") or path.startswith("ThirdParty/") or is_bundled(path):
            continue

        folder = str(root)

        for index, part in enumerate(path.split("/")):
            if folder not in listings:
                try:
                    listings[folder] = listdir(folder)
                except OSError:
                    listings[folder] = None  # not on disk: a sparse work tree

            names = listings[folder]

            if names is None:
                break

            if part not in names:
                other = next((name for name in names if name.lower() == part.lower()), None)

                if other:
                    where = "/".join(path.split("/")[: index + 1])

                    problems.setdefault(
                        where,
                        f"{where}: the name on disk is `{other}`, git has `{part}` (rename the folder on disk; Out, build and other ignored folders: delete them and build again)",
                    )

                break

            folder = os.path.join(folder, part)

    return list(problems.values())


def case_collision_problems(paths):
    """Two tracked paths that differ only in case: a case-insensitive disk (Windows, macOS) cannot hold both."""

    seen = {}

    for path in paths:
        seen.setdefault(path.lower(), []).append(path)

    return [f"{names[0]}: also tracked as `{names[1]}` (the paths differ only in case)" for names in seen.values() if len(names) > 1]


def written_path_problems(path, text, spellings, base_names=None, projects=()):
    problems = []
    folder = posixpath.dirname(path)

    if base_names is not None:
        problems += import_problems(path, text, spellings)
        problems += compiled_output_problems(path, text, spellings, projects)

    for number, line in enumerate(text.splitlines(), 1):
        if IGNORE_MARKER in line:
            continue

        line = URL.sub("", line)
        problems += generated_folder_problems(path, number, line)

        if base_names is not None:
            problems += bare_name_problems(path, number, line, base_names)

        for match in WRITTEN_PATH.finditer(line):
            written = re.sub(r"\\\\|\\", "/", match.group(0)).rstrip(".")

            if written.startswith(RUNTIME_FOLDERS):
                continue

            candidates = [posixpath.normpath(written), posixpath.normpath(posixpath.join(folder, written))]

            if re.match(r"\s*#\s*include\s*\"", line):
                candidates += [posixpath.normpath(posixpath.join(root, written)) for root in INCLUDE_ROOTS]  # -I Source, -I Tools

            for candidate in candidates:
                spelled = spellings.get(candidate.lower())

                if spelled is None:
                    continue

                if spelled != candidate:
                    problems.append(f"{path}:{number}: `{written}` is spelled `{spelled}`")

                break

        for pattern in (BUILD_FOLDER, BUILD_JOINED):
            for match in pattern.finditer(line):
                name = match.group(1).rstrip(".")

                if name not in NATIVE_BUILD_NAMES:
                    problems.append(f"{path}:{number}: `{name}` below Build/ is not PascalCase")

    return problems


def tracked_files():
    """The paths git tracks, or None without git or outside a git checkout (sources from an archive)."""

    listed = git_output(["ls-files", "-z"])

    return None if listed is None else [name for name in listed.split("\0") if name]


def check_path_names(is_full=False):
    paths = tracked_files()

    if paths is None:
        print("path names: git lists no files here, and the rule judges the files git tracks")

        return 1

    spellings = spellings_of(paths)
    base_names = base_names_of(paths)
    projects = typescript_projects(paths)
    problems = tracked_name_problems(paths) + disk_spelling_problems(paths) + case_collision_problems(paths)
    not_on_disk = []

    for path in paths:
        source = ROOT / path

        if is_bundled(path) or path.endswith((".patch", "package-lock.json")):
            continue

        if not source.is_file():
            if not source.is_dir() and not path.startswith("ThirdParty/"):  # a folder is a submodule
                not_on_disk.append(path)

            continue

        data = source.read_bytes()

        if path == OWN_FILE:
            data = data.split(OWN_SECTION, 1)[0]

        if b"\0" in data[:65536]:
            continue

        problems += written_path_problems(path, data.decode("utf-8", errors="replace"), spellings, base_names, projects)

    if not_on_disk:
        note = f"{len(not_on_disk)} tracked files are not on disk (a sparse work tree), so their text was not checked"

        if is_full:
            problems.append(f"{not_on_disk[0]}: {note}")
        else:
            print(f"path names: note: {note}; --full makes that a problem")

    for problem in problems:
        print(problem)

    print(f"path names: {len(problems)} problems")

    return 1 if problems else 0


def selftest_generated_names(check_equal):
    """The folders our tools write, a bare file name, and the marker that skips a quoted line."""

    tracked = ["Tools/Check.py", "Assets/Courtyard.exr", "Source/Editor/Tours/AllFeatures.tour.json", "Source/App/EngineContext.h"]
    tracked += ["Source/Core/Color.h", "Source/Core/Assert.h", "Source/Render/Device.h"]
    spellings = spellings_of(tracked)
    names = base_names_of([*tracked, "ThirdParty/x/Readme.txt"])

    def problems(text):
        return written_path_problems("Docs/A.md", text, spellings, names, ())

    check_equal("a bare name in another case is reported", len(problems('load("courtyard.exr"); see allfeatures.tour.json')), 2)
    check_equal("a system include and a C escape pass", problems('#include <check.py>\nstd::printf("not in this build\\n");'), [])
    check_equal("a bare name in its spelling passes", problems("Courtyard.exr and Check.py, even readme.txt and main.cpp"), [])
    check_equal("lower-case build and out folders are reported", len(problems("run build/msvc/x.exe and `out/Source/a.js`")), 2)

    check_equal(
        "an SDK's build/cmake, a path inside another folder and a bare word pass",
        problems("(`build/cmake/a.cmake`, app/build/outputs, $env{X}/build/cmake/b.cmake) build/"),
        [],
    )

    check_equal(
        "Tools/bin is reported, Tools/Bin passes",
        [len(problems("copy Tools/bin/codeformat")), len(problems("copy Tools/Bin/CodeFormat"))],
        [1, 0],
    )

    check_equal("Build/<Folder>/bin is reported", len(problems("Build/Window/bin/Debug/x.exe")), 1)
    check_equal("Build/<Folder>/Bin passes", problems("Build/Window/Bin/Debug/x.exe"), [])

    check_equal(
        "a Python join with build ... / bin is reported",
        len(problems('call([build / "bin" / configuration, build_folder(preset) / "bin"])')),
        2,
    )

    check_equal("a Python join with an SDK folder passes", problems('java = Path(home) / "bin" / "java"'), [])
    check_equal(
        "member access and a system header in a comment pass", problems("a = color.w * color.h; // device.h hash.h graph.h, assert.h"), []
    )
    check_equal(
        "a header in quotes, backticks or an include is reported", len(problems('see `color.h`, "device.h" and #include "color.h"')), 3
    )
    check_equal("the folders of other tools pass", problems("build/install, Gradle's build/outputs and `out/inout` in prose"), [])

    check_equal(
        "a C string with build and an escape passes",
        written_path_problems("Source/A.cpp", 'puts("a build\\nthen");', spellings, names, ()),
        [],
    )

    check_equal("a quoted include is also looked up below Source", len(problems('#include "app/enginecontext.h"')), 1)
    check_equal("a quoted include in its spelling passes", problems('#include "App/EngineContext.h"'), [])
    check_equal("a quoted line is skipped", problems("upstream keeps docs/testing.md and build/x.exe  # path-names: ignore"), [])


def selftest_other_files(check_equal):
    """Imports, the compiled files of a TypeScript project, the spelling on disk and the names of files."""

    spellings = spellings_of(
        ["Tools/E/Source/Resolver.ts", "Tools/E/Source/Format.ts", "Tools/E/Tests/Unit/A.test.ts", "Tools/E/tsconfig.json"]
    )
    projects = typescript_projects(["Tools/E/tsconfig.json", "Docs/A.md"])
    check_equal("a TypeScript project is a tracked tsconfig.json", projects, ["Tools/E"])
    test = "Tools/E/Tests/Unit/A.test.ts"
    check_equal("an import in its spelling passes", import_problems(test, "import { a } from '../../Source/Resolver';", spellings), [])
    check_equal(
        "an import in another case is reported", len(import_problems(test, "import { a } from '../../Source/resolver';", spellings)), 1
    )
    check_equal(
        "a require in another case is reported", len(import_problems(test, "const f = require('../../Source/format');", spellings)), 1
    )

    check_equal(
        "a package import and a missing file are not judged",
        import_problems(test, "import x from 'node:fs'; import y from './Missing';", spellings),
        [],
    )

    check_equal(
        "the marker skips an import",
        import_problems(test, "import { a } from '../../Source/resolver'; // path-names: ignore", spellings),
        [],
    )

    manifest = "Tools/E/package.json"

    check_equal(
        "the compiled file of an existing source passes",
        compiled_output_problems(manifest, '"main": "./Out/Source/Resolver.js"', spellings, projects),
        [],
    )

    check_equal(
        "the compiled file named in another case is reported",
        len(compiled_output_problems(manifest, '"main": "./Out/Source/resolver.js"', spellings, projects)),
        1,
    )

    check_equal(
        "a glob and a file outside a project are not judged",
        compiled_output_problems(manifest, "node --test Out/Tests/Unit/*.test.js", spellings, projects)
        + compiled_output_problems("Docs/A.md", "Out/Source/resolver.js", spellings, projects),
        [],
    )

    marked = '"main": "./Out/Source/resolver.js" // path-names: ignore'
    check_equal("the marker skips a compiled file name", compiled_output_problems(manifest, marked, spellings, projects), [])
    check_equal("two paths that differ only in case are reported", len(case_collision_problems(["Docs/A.md", "docs/a.md", "Docs/B.md"])), 1)
    listing = {"/r": ["Tools", "build"], "/r/Tools": ["Bin", "check.py"]}

    def listdir(folder):
        folder = folder.replace("\\", "/")

        if folder in listing:
            return listing[folder]

        raise OSError(folder)

    check_equal("a tracked name that is lower case on disk is reported", len(disk_spelling_problems(["Tools/Check.py"], "/r", listdir)), 1)

    check_equal(
        "the right case and a folder missing on disk pass",
        disk_spelling_problems(["Tools/Bin", "Docs/A.md", "Tools/check.py"], "/r", listdir),
        [],
    )

    check_equal(
        "names: a capital after an underscore passes",
        tracked_name_problems(["Tools/PrismLab_Editor.cpp", "Samples/PbrMaterial.prismdoc"]),
        [],
    )

    check_equal(
        "names: a lower-case first letter is reported",
        len(tracked_name_problems(["Tools/iOSHelper.cpp", "Samples/pbrMaterial.prismdoc"])),
        2,
    )


def selftest_path_names():
    failures = []

    def check_equal(label, actual, wanted):
        if actual != wanted:
            failures.append(f"{label}: got {actual!r}, wanted {wanted!r}")

    good = ["Tools/Check.py", ".github/workflows/ci.yml", "ThirdParty/sdl", "ThirdParty/Patches/stb/0001-a-fix.patch"]
    check_equal("native and bundled names pass", tracked_name_problems([*good, "ThirdParty/libktx/lib/a_b.c"]), [])
    bad = ["tools/Check.py", "Docs/read-me.md", "Docs/01-some_page.md", "ThirdParty/my_config.h"]
    check_equal("lower case and joined words are reported", len(tracked_name_problems(bad)), 4)
    spellings = spellings_of(["Tools/Check.py", "Docs/Testing.md"])
    check_equal("a right path passes", written_path_problems("Docs/A.md", "run Tools/Check.py, see Testing.md", spellings), [])
    wrong = "run tools/check.py, see [this](../Docs/testing.md) and https://example.org/tools/check.py"
    check_equal("a wrong spelling is reported once each", len(written_path_problems("Docs/A.md", wrong, spellings)), 2)
    built = 'Build/msvc Build\\\\window ROOT / "Build" / "trace" VC\\Auxiliary\\Build\\vcvars64.bat Build/<PresetFolder>'
    check_equal("lower-case build folders are reported", len(written_path_problems("A.md", built, spellings)), 3)
    selftest_generated_names(check_equal)
    selftest_other_files(check_equal)

    for failure in failures:
        print(f"path names selftest: {failure}")

    print(f"path names selftest: {'FAILED' if failures else 'ok'}")

    return 1 if failures else 0


def run_names(arguments):
    return selftest_path_names() if "--selftest" in arguments else check_path_names("--full" in arguments)


RULES = (
    tool_common.Rule("notices", run_notices, "every bundled library has its licence row"),
    tool_common.Rule("patches", run_patches, "each local change to a bundled library is kept as a patch and is applied"),
    tool_common.Rule("test-trailer", run_test_trailer, "a commit that changes code changes its tests too, or names the test"),
    tool_common.Rule("lint-caps", run_lint_caps, "the limits of the lint only go down"),
    tool_common.Rule("allocations", run_allocations, "the memory-allocation budgets of the tests only go down"),
    tool_common.Rule("links", run_links, "every link in the documentation points at something that exists"),
    tool_common.Rule("names", run_names, "our folder and file names, and the paths written in text, are PascalCase"),
)


if __name__ == "__main__":
    sys.exit(tool_common.run_rule("Tools/CheckRepository.py", RULES, sys.argv[1:]))
