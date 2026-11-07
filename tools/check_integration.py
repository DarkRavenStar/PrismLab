# tools/check_integration.py
"""Integration lint: bypass rules that keep systems on the shared job system and reflection registry.

Usage: python -I tools/check_integration.py [--selftest]
Every file tools/integration_rules/<topic>.toml holds [[rule]] tables (one file per topic, so topics never
edit the same file):
    name        short id shown in the report
    pattern     regular expression searched in each line of each matching file
    paths       glob list (repository-relative, forward slashes; * crosses folders) of files to scan
    exclude     glob list of files to skip (the allowlist); optional
    extensions  optional list, default .cpp .h .hpp .hlsl .hlsli .cmake
    message     why the pattern is a bypass and what to use instead
Lines whose first non-blank characters are // are ignored (comments may name what is forbidden). Exit code = violations.
--selftest first proves the checker reports a fixture violation and honours an allowlist and comments.
"""
import fnmatch
import re
import subprocess
import sys
import tempfile
import tomllib
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
DEFAULT_EXTENSIONS = (".cpp", ".h", ".hpp", ".hlsl", ".hlsli", ".cmake")
FORBIDDEN = "Global" + "Registry"  # spelled in two parts so this file does not match its own rule


def list_files(root):
    try:
        out = subprocess.run(["git", "-C", str(root), "ls-files", "-z"], capture_output=True, check=True).stdout
        names = [n for n in out.decode("utf-8").split("\0") if n]
        if names:
            return names
    except (OSError, subprocess.CalledProcessError):
        pass
    return [p.relative_to(root).as_posix() for p in root.rglob("*") if p.is_file() and ".git" not in p.parts]


def load_rules(root):
    rules = []
    for path in sorted((root / "tools" / "integration_rules").glob("*.toml")):
        for rule in tomllib.loads(path.read_text(encoding="utf-8")).get("rule", []):
            rule["file"] = path.name
            rules.append(rule)
    return rules


def load_allowlist(root):
    """tools/integration_allowlist.toml: [[allow]] rule = "<rule name>", path = "<file>", reason = "<why>" (all three required)."""
    path = root / "tools" / "integration_allowlist.toml"
    if not path.is_file():
        return set()
    entries = tomllib.loads(path.read_text(encoding="utf-8")).get("allow", [])
    return {(entry["rule"], entry["path"]) for entry in entries if entry.get("reason")}


def matches(name, globs):
    return any(fnmatch.fnmatch(name, g) for g in globs)


def check(root, files=None):
    files = files if files is not None else list_files(root)
    problems = []
    allowed = load_allowlist(root)
    for rule in load_rules(root):
        pattern = re.compile(rule["pattern"])
        extensions = tuple(rule.get("extensions", DEFAULT_EXTENSIONS))
        for name in files:
            if not name.endswith(extensions) or not matches(name, rule["paths"]) or matches(name, rule.get("exclude", [])) or (rule["name"], name) in allowed:
                continue
            path = root / name
            if not path.is_file():
                continue
            for number, line in enumerate(path.read_text(encoding="utf-8", errors="replace").splitlines(), 1):
                if line.lstrip().startswith("//"):
                    continue
                if pattern.search(line):
                    problems.append(f"{name}:{number}: [{rule['name']}] {rule['message']}")
    return problems


def selftest():
    with tempfile.TemporaryDirectory() as folder:
        fixture = Path(folder)
        (fixture / "tools" / "integration_rules").mkdir(parents=True)
        (fixture / "source").mkdir()
        (fixture / "source" / "bad.cpp").write_text(f"void F() {{ {FORBIDDEN}(); }}\n", encoding="utf-8")
        (fixture / "source" / "allowed.cpp").write_text(f"void G() {{ {FORBIDDEN}(); }}\n", encoding="utf-8")
        (fixture / "source" / "note.cpp").write_text(f"// {FORBIDDEN} is gone\n", encoding="utf-8")
        (fixture / "tools" / "integration_rules" / "t.toml").write_text(
            f'[[rule]]\nname = "x"\npattern = "{FORBIDDEN}"\npaths = ["source/*"]\nexclude = ["source/allowed.cpp"]\nmessage = "m"\n',
            encoding="utf-8",
        )
        (fixture / "source" / "listed.cpp").write_text(f"void H() {{ {FORBIDDEN}(); }}\n", encoding="utf-8")
        (fixture / "tools" / "integration_allowlist.toml").write_text(
            '[[allow]]\nrule = "x"\npath = "source/listed.cpp"\nreason = "documented exception"\n', encoding="utf-8"
        )
        found = check(fixture, ["source/bad.cpp", "source/allowed.cpp", "source/note.cpp", "source/listed.cpp"])
        if len(found) != 1 or not found[0].startswith("source/bad.cpp:1:"):
            print("selftest failed:", found)
            return 1
    return 0


def main():
    failures = selftest() if "--selftest" in sys.argv else 0
    problems = check(ROOT)
    for problem in problems:
        print("integration violation:", problem)
    if not problems and not failures:
        print(f"integration ok: {len(load_rules(ROOT))} rules")
    return failures + len(problems)


if __name__ == "__main__":
    sys.exit(main())
