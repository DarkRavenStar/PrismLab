# Tools/CheckIntegration.py
"""Integration lint: bypass rules that keep systems on the shared job system and reflection registry.

Usage: python -I Tools/CheckIntegration.py [--selftest]
Every file Tools/IntegrationRules/<topic>.toml holds [[rule]] tables, one file per topic:
    name        short id shown in the report
    pattern     regular expression searched in each line of each matching file
    paths       glob list (repository-relative, forward slashes; * crosses folders) of files to scan
    exclude     glob list of files to skip (the allowlist); optional
    extensions  optional list, default .cpp .h .hpp .hlsl .hlsli .cmake
    message     why the pattern is a bypass and what to use instead
Lines whose first non-blank characters are // are ignored (comments may name what is forbidden).
The files are git's tracked ones plus the untracked ones it does not ignore, so a new file is checked before its first commit.
A rule whose paths and extensions match no file at all is a violation too: after a folder rename it would guard nothing.
That is judged only on git's list of files: a tree without one (a source archive) may lack whole folders.
Exit code: 0 clean, 1 a violation or a failed self-test.
--selftest first proves the checker reports a fixture violation and such a rule, sees an untracked file, and honours an
allowlist and comments.
"""

import fnmatch
import re
import shutil
import subprocess
import sys
import tempfile
import tomllib
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
DEFAULT_EXTENSIONS = (".cpp", ".h", ".hpp", ".hlsl", ".hlsli", ".cmake")
FORBIDDEN = "Global" + "Registry"  # spelled in two parts so this file does not match its own rule


def list_files(root):
    """(names, is_git_list): the files git tracks under root plus the untracked ones it does not ignore, or without such a
    list every file found on disk."""
    command = ["git", "-C", str(root), "ls-files", "-z", "--cached", "--others", "--exclude-standard"]
    try:
        out = subprocess.run(command, capture_output=True, check=True).stdout
        names = list(dict.fromkeys(n for n in out.decode("utf-8").split("\0") if n))  # a merge conflict lists a file per stage
        if names:
            return names, True
    except (OSError, subprocess.CalledProcessError):
        pass
    return [p.relative_to(root).as_posix() for p in root.rglob("*") if p.is_file() and ".git" not in p.parts], False


def load_rules(root):
    rules = []
    for path in sorted((root / "Tools" / "IntegrationRules").glob("*.toml")):
        for rule in tomllib.loads(path.read_text(encoding="utf-8")).get("rule", []):
            rule["file"] = path.name
            rules.append(rule)
    return rules


def load_allowlist(root):
    """Tools/integration_allowlist.toml: [[allow]] rule = "<rule name>", path = "<file>", reason = "<why>" (all three required)."""
    path = root / "Tools" / "integration_allowlist.toml"
    if not path.is_file():
        return set()
    entries = tomllib.loads(path.read_text(encoding="utf-8")).get("allow", [])
    return {(entry["rule"], entry["path"]) for entry in entries if entry.get("reason")}


def matches(name, globs):
    return any(fnmatch.fnmatchcase(name, g) for g in globs)


def code_lines(text, name):
    """The lines of `text` with comment-only text blanked, so the numbers stay: a `//` line, the inside of a block comment, and for a
    CMake file a `#` line. A banned name that is only mentioned in a comment is no violation."""
    if name.endswith((".cmake", ".txt")):
        return ["" if line.lstrip().startswith("#") else line for line in text.splitlines()]
    # One left-to-right pass over string, character, line-comment and block-comment alternatives: a `/*` inside a `//` comment or inside
    # a string such as "Source/*" does not start a block comment that eats real code below it. Only a comment is blanked.
    # An encoding prefix (u8 u U L, also before R) is plain text before the quote, so it needs no alternative of its own. A number is
    # taken whole, so the `'` of a digit separator (1'000, 0xAB'CD) never opens a character literal.
    token = re.compile(
        r"""R"(?P<delimiter>[^()\\\s"]{0,16})\(.*?\)(?P=delimiter)"|"(?:\\.|[^"\\\n])*"|'(?:\\.|[^'\\\n])*'"""
        r"""|\b[0-9](?:[0-9A-Za-z_.]|'[0-9A-Za-z_]|[eEpP][+-])*"""
        r"""|(?P<comment>//[^\n]*|/\*.*?\*/)""",
        flags=re.DOTALL,
    )
    text = token.sub(lambda found: re.sub(r"[^\n]", " ", found.group(0)) if found.group("comment") else found.group(0), text)
    return [line if line.strip() else "" for line in text.splitlines()]


def check(root, files=None):
    """Violations in `files`. None checks the whole tree, and then, on git's list, also reports a rule that matches no file."""
    reports_unmatched = False
    if files is None:
        files, reports_unmatched = list_files(root)
    problems = []
    allowed = load_allowlist(root)
    for rule in load_rules(root):
        pattern = re.compile(rule["pattern"])
        extensions = tuple(rule.get("extensions", DEFAULT_EXTENSIONS))
        scope = [name for name in files if name.endswith(extensions) and matches(name, rule["paths"])]
        if reports_unmatched and not scope:
            problems.append(f"Tools/IntegrationRules/{rule['file']}: rule {rule['name']} matches no file")
        for name in scope:
            if matches(name, rule.get("exclude", [])) or (rule["name"], name) in allowed:
                continue
            path = root / name
            if not path.is_file():
                continue
            for number, line in enumerate(code_lines(path.read_text(encoding="utf-8", errors="replace"), name), 1):
                if pattern.search(line):
                    problems.append(f"{name}:{number}: [{rule['name']}] {rule['message']}")
    return problems


def selftest():
    if not matches("Source/A.cpp", ["Source/*.cpp"]) or matches("source/A.cpp", ["Source/*.cpp"]):
        print("selftest failed: glob matching must be case-sensitive on every host")
        return 1
    with tempfile.TemporaryDirectory() as folder:
        fixture = Path(folder)
        (fixture / "Tools" / "IntegrationRules").mkdir(parents=True)
        (fixture / "Source").mkdir()
        (fixture / "Source" / "bad.cpp").write_text(f"void F() {{ {FORBIDDEN}(); }}\n", encoding="utf-8")
        (fixture / "Source" / "allowed.cpp").write_text(f"void G() {{ {FORBIDDEN}(); }}\n", encoding="utf-8")
        (fixture / "Source" / "note.cpp").write_text(f"// {FORBIDDEN} is gone\n", encoding="utf-8")
        (fixture / "Tools" / "IntegrationRules" / "t.toml").write_text(
            f'[[rule]]\nname = "x"\npattern = "{FORBIDDEN}"\npaths = ["Source/*"]\nexclude = ["Source/allowed.cpp"]\nmessage = "m"\n',
            encoding="utf-8",
        )
        (fixture / "Source" / "listed.cpp").write_text(f"void H() {{ {FORBIDDEN}(); }}\n", encoding="utf-8")
        (fixture / "Tools" / "integration_allowlist.toml").write_text(
            '[[allow]]\nrule = "x"\npath = "Source/listed.cpp"\nreason = "documented exception"\n', encoding="utf-8"
        )
        (fixture / "Source" / "block.cpp").write_text(f"/* {FORBIDDEN} was here\n   and {FORBIDDEN} there */\nint x;\n", encoding="utf-8")
        (fixture / "Source" / "same_line.cpp").write_text(f"/* {FORBIDDEN} */ void J() {{ {FORBIDDEN}(); }}\n", encoding="utf-8")
        (fixture / "Source" / "slash_star.cpp").write_text(
            f"// paths: Source/*\nvoid K() {{ {FORBIDDEN}(); }}\n/* a comment */\n", encoding="utf-8"
        )
        (fixture / "Source" / "string_slash_star.cpp").write_text(
            f'const char* kPaths = "Source/*";\nvoid L() {{ {FORBIDDEN}(); }}\nchar c = \'"\';\n/* a comment */\n', encoding="utf-8"
        )
        (fixture / "Source" / "prefixed_literals.cpp").write_text(
            f'auto a = u8\'"\'; auto s = "// text"; {FORBIDDEN}();\n'  # a prefixed char literal holding a quote
            f"auto b = u'\\''; auto s = \"// text\"; {FORBIDDEN}();\n"  # an escaped quote
            f'auto c = U\'"\'; auto s = L"// text"; {FORBIDDEN}();\n'
            f"auto d = 1'000 + 0xAB'CD + 0b1'0; auto s = \"// text\"; {FORBIDDEN}();\n"  # digit separators
            f'auto e = u8R"x(" // )x"; {FORBIDDEN}();\n'  # a prefixed raw string
            f"auto f = L'x'; /* {FORBIDDEN} */ // {FORBIDDEN}\n",  # comments after a prefixed char are still blanked
            encoding="utf-8",
        )
        (fixture / "Source" / "Part.cmake").write_text(f"# {FORBIDDEN}\n{FORBIDDEN}()\n", encoding="utf-8")
        found = check(fixture, ["Source/bad.cpp", "Source/allowed.cpp", "Source/note.cpp", "Source/listed.cpp", "Source/block.cpp"])
        if len(found) != 1 or not found[0].startswith("Source/bad.cpp:1:"):
            print("selftest failed:", found)
            return 1
        found = check(fixture, ["Source/same_line.cpp", "Source/Part.cmake", "Source/slash_star.cpp"])
        wanted = ["Source/same_line.cpp:1:", "Source/Part.cmake:2:", "Source/slash_star.cpp:2:"]  # a `/*` in a `//` line hides nothing
        if [problem.split(" ")[0] for problem in found] != wanted:
            print("selftest failed (a comment next to code, a CMake comment):", found)
            return 1
        found = check(fixture, ["Source/string_slash_star.cpp"])  # a `/*` inside a string hides nothing either
        if [problem.split(" ")[0] for problem in found] != ["Source/string_slash_star.cpp:2:"]:
            print("selftest failed (a `/*` inside a string literal):", found)
            return 1
        found = check(fixture, ["Source/prefixed_literals.cpp"])  # a prefix before a quote hides nothing
        if [problem.split(" ")[0] for problem in found] != [f"Source/prefixed_literals.cpp:{line}:" for line in range(1, 6)]:
            print("selftest failed (prefixed character and string literals):", found)
            return 1
        (fixture / "Tools" / "IntegrationRules" / "u.toml").write_text(
            f'[[rule]]\nname = "empty"\npattern = "{FORBIDDEN}"\npaths = ["Nowhere/*"]\nmessage = "m"\n', encoding="utf-8"
        )
        expected = ["Tools/IntegrationRules/u.toml: rule empty matches no file"]
        # The fixture without a git list first, then the same files tracked by git, where git is installed.
        cases = ((False, []), (True, expected)) if shutil.which("git") else ((False, []),)
        for is_tracked, wanted in cases:
            if is_tracked:
                for arguments in (["init", "-q"], ["add", "-A"]):
                    subprocess.run(["git", "-C", str(fixture), *arguments], capture_output=True, check=True)
            found = check(fixture)
            unmatched = [problem for problem in found if problem.endswith("matches no file")]
            if unmatched != wanted:
                print(f"selftest failed (rule that matches no file, git list {is_tracked}):", found)
                return 1
            if is_tracked:  # a file git has never seen is checked too
                (fixture / "Source" / "new.cpp").write_text(f"void I() {{ {FORBIDDEN}(); }}\n", encoding="utf-8")
                if not any(problem.startswith("Source/new.cpp:1:") for problem in check(fixture)):
                    print("selftest failed: an untracked file was not checked")
                    return 1
    return 0


def main():
    failures = selftest() if "--selftest" in sys.argv else 0
    problems = check(ROOT)
    for problem in problems:
        print("integration violation:", problem)
    if not problems and not failures:
        print(f"integration ok: {len(load_rules(ROOT))} rules")
    return 1 if failures or problems else 0


if __name__ == "__main__":
    sys.exit(main())
