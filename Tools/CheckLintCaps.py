# Tools/CheckLintCaps.py
"""Lint caps only shrink: no cap in Tools/lint_rules.toml may be higher than it is at the merge base with main.

Usage: python -I Tools/CheckLintCaps.py [--base REVISION] [--selftest]
A cap is a number that lets existing debt pass: `max_uses` of a regex rule, of the header comment rule and of every
hot_containers entry, `max_allowed` of the nested anonymous namespaces rule, the `max` of a control_nesting or local_types
exception, and the limits `max_lines` (function_length) and `max_depth` (control_nesting). A regex rule that existed at the base
and is gone or has `enabled = false` is reported too. Every one of them is read from this tree's Tools/lint_rules.toml and from the same file at the base revision, and a
cap that is higher than before is reported. A new rule or a new hot_containers entry may start at any value: it is reviewed once,
and the pre-commit hook fails a cap above the real count (`lower its max_uses`), so a rename cannot hide room for new debt; a renamed rule (same pattern and
folders; only `id`, `max_uses`, `description` or `message` changed) keeps its cap.
Not covered: the baseline TSV files, `exempt_parts`, `dirs` and `pattern` edits (a review reads those). The base is `git merge-base HEAD main` (then origin/main); with --base it is any revision.
Without a base (no git, no main) the check passes and says so: a clone of a release has nothing to compare with.
--selftest first runs the comparison on fixtures that raise a cap and requires each raise to be reported (a checker that
finds nothing is not a checker), then checks the real tree against its base.
Why: counted debt must only go down; a comment in lint_rules.toml cannot enforce that, a check can.
Exit code: 0 clean, 1 a raised cap or a failed self-test.
"""

import subprocess
import sys
import tomllib
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
RULES_PATH = "Tools/lint_rules.toml"
BASE_CANDIDATES = ("main", "origin/main")
GIT_TIMEOUT_SECONDS = 60


def read_caps(text):
    """Every cap of a lint_rules.toml text as {name: number}; names say where the number comes from."""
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


def git_output(arguments):
    """The stdout of a git command, or None when git is missing, times out or fails (no base to compare with)."""
    try:
        result = subprocess.run(
            ["git", *arguments], cwd=ROOT, capture_output=True, text=True, encoding="utf-8", errors="replace", timeout=GIT_TIMEOUT_SECONDS
        )
    except (OSError, subprocess.TimeoutExpired):
        return None
    return result.stdout.strip() if result.returncode == 0 else None


def base_revision(requested):
    """The revision to compare with: the requested one, else the merge base with main, else None."""
    if requested:
        return requested
    for candidate in BASE_CANDIDATES:
        merge_base = git_output(["merge-base", "HEAD", candidate])
        if merge_base:
            return merge_base
    return None


def check_tree(requested):
    """(exit code, message) of this tree's lint_rules.toml against the base revision's."""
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


FIXTURE_BASE = """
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


def selftest():
    failures = 0
    cases = (
        ("an unchanged file raises nothing", FIXTURE_BASE, []),
        ("a lower cap is fine", FIXTURE_BASE.replace("max_uses = 10", "max_uses = 9"), []),
        ("a regex cap raised", FIXTURE_BASE.replace("max_uses = 10", "max_uses = 11"), ["regex_rules.rule_a.max_uses: 10 -> 11"]),
        (
            "a rule that had no debt gets some",
            FIXTURE_BASE.replace('id = "rule_b"\nmax_uses = 0', 'id = "rule_b"\nmax_uses = 1'),
            ["regex_rules.rule_b.max_uses: 0 -> 1"],
        ),
        (
            "the comment spacing cap raised",
            FIXTURE_BASE.replace("max_uses = 4", "max_uses = 5"),
            ["header_comment_spacing.max_uses: 4 -> 5"],
        ),
        (
            "a hot container entry raised",
            FIXTURE_BASE.replace("count = 3", "count = 4"),
            ["hot_containers.max_uses[Source/A.cpp:mutex]: 3 -> 4"],
        ),
        (
            "the nested namespace cap raised",
            FIXTURE_BASE.replace("max_allowed = 2", "max_allowed = 3"),
            ["nested_anonymous_namespaces.max_allowed: 2 -> 3"],
        ),
        ("a nesting exception raised", FIXTURE_BASE.replace("max = 4", "max = 5"), ["control_nesting.allowed[Source/A.cpp:F]: 4 -> 5"]),
        ("a rule removed", FIXTURE_BASE.replace('[[regex_rules]]\nid = "rule_b"\nmax_uses = 0\n', ""), ["regex_rules.rule_b: removed"]),
        (
            "a rule turned off",
            FIXTURE_BASE.replace('id = "rule_b"\nmax_uses = 0', 'id = "rule_b"\nenabled = false\nmax_uses = 0'),
            ["regex_rules.rule_b: turned off (enabled = false)"],
        ),
        (
            "the function length limit raised",
            FIXTURE_BASE.replace("max_lines = 100", "max_lines = 200"),
            ["function_length.max_lines: 100 -> 200"],
        ),
        ("the nesting depth raised", FIXTURE_BASE.replace("max_depth = 3", "max_depth = 4"), ["control_nesting.max_depth: 3 -> 4"]),
        (
            "a rule renamed with the same cap",
            FIXTURE_BASE.replace('id = "rule_b"', 'id = "rule_b_renamed"\ndescription = "reworded"'),
            [],
        ),
        (
            "a rule renamed with a higher cap",
            FIXTURE_BASE.replace('id = "rule_b"\nmax_uses = 0', 'id = "rule_b_renamed"\nmax_uses = 1'),
            ["regex_rules.rule_b (now rule_b_renamed).max_uses: 0 -> 1"],
        ),
        ("a new rule may start with debt", FIXTURE_BASE + '[[regex_rules]]\nid = "rule_c"\nmax_uses = 50\n', []),
    )
    for name, head_text, expected in cases:
        found = raised_caps(FIXTURE_BASE, head_text)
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
