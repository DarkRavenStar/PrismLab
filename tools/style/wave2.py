"""wave2.py - the coordinated format pass for the coding standard, as one command per step.

  python -I wave2.py report [--repos engine,tools,prismlab]   per rule: files and lines it would change (changes nothing)
  python -I wave2.py apply  [--repos ...]                     copy .clang-format and .codeformat to each repository root,
                                                              then format every file in place (clang-format, codeformat, repeated
                                                              until stable); commits nothing
  python -I wave2.py check  [--repos ...]                     list files that are not yet in the standard's form (exit 1 if any)

The repositories are siblings of the tools checkout (override with --root). Files: `git ls-files` with the extensions below,
minus the excluded folders (test inputs and expected outputs that must stay as written, generated copies, build output).
Needs clang-format 19 and a built codeformat (CODEFORMAT_EXE, else `codeformat` on PATH, else tools/codeformat/build/msvc/Release).
The rules are the proposed ones in tools/style/proposed (.clang-format and .codeformat); `report` and `check` use them without
copying.

`report` works on copies in a temporary folder: step 0 is clang-format alone; every following step adds the next rule from
proposed/.codeformat, and its row counts the lines that differ from the step before. The last row compares the end result with
the files as they are now, so it is the size of the diff that `apply` would produce.
"""
import argparse
import difflib
import os
import pathlib
import re
import shutil
import subprocess
import sys
import tempfile

HERE = pathlib.Path(__file__).resolve().parent
PROPOSED = HERE / "proposed"
SOURCE_EXTENSIONS = (".cpp", ".hpp", ".h", ".cc", ".c", ".inl", ".cxx")
DEFAULT_REPOS = ["engine", "tools", "prismlab"]
FILES_PER_CALL = 40  # keeps the Windows command line short
# Paths (regular expressions on the repository-relative path) that must keep their exact text.
EXCLUDED = [
    r"^docs/",  # prismlab: style and review examples are `clang-format off`, annotated copies are generated
    r"^(build|thirdparty|external)/",
    r"(^|/)(node_modules|out|dist)/",
    r"^codeformat/tests/golden/",  # tools: inputs and expected outputs of the formatter tests
    r"^metagen/tests/(golden|malformed)/",
    r"^style/(examples|expected)/",
    r"^vscode/prismlab-cpp/test/fixtures/",
]
RULES_FILES = [".clang-format", ".codeformat"]
NEWLINE = chr(10)
CARRIAGE_RETURN = chr(13)


def find_codeformat():
    candidates = [os.environ.get("CODEFORMAT_EXE", ""), shutil.which("codeformat") or ""]
    candidates.append(str(HERE.parent / "codeformat" / "build" / "msvc" / "Release" / "codeformat.exe"))
    for candidate in candidates:
        if candidate and pathlib.Path(candidate).exists():
            return candidate
    sys.exit("codeformat not found: set CODEFORMAT_EXE, put it on PATH, or build tools/codeformat")


def repo_files(repo):
    listed = subprocess.run(["git", "-C", str(repo), "ls-files"], capture_output=True, text=True, check=True).stdout.split(NEWLINE)
    return [n for n in listed if n.endswith(SOURCE_EXTENSIONS) and not any(re.search(p, n) for p in EXCLUDED)]


def run_codeformat(codeformat, cwd, args, files, explicit_rules):
    """Runs codeformat in `cwd`; the proposed rule files are passed explicitly unless the folder holds them."""
    command = [codeformat, "--clang-format"]
    if explicit_rules:
        command += ["--clang-format-style=" + str(PROPOSED / ".clang-format"), "--config=" + str(PROPOSED / ".codeformat")]
    return [subprocess.run(command + args + files[i:i + FILES_PER_CALL], cwd=cwd, capture_output=True, text=True)
            for i in range(0, len(files), FILES_PER_CALL)]


def read_text(path):
    return path.read_bytes().decode("utf-8", "replace").replace(CARRIAGE_RETURN + NEWLINE, NEWLINE)


def changed_lines(before, after):
    """Lines that differ between two texts: for every differing block the larger of the removed and added line counts."""
    a, b = before.split(NEWLINE), after.split(NEWLINE)
    total = 0
    for tag, i1, i2, j1, j2 in difflib.SequenceMatcher(None, a, b, autojunk=False).get_opcodes():
        if tag != "equal":
            total += max(i2 - i1, j2 - j1)
    return total


def formatted_tree(codeformat, files, passes, source_root, destination):
    """Copies `files` (from `source_root`) to `destination` and formats the copies with exactly `passes`."""
    for name in files:
        target = destination / name
        target.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(source_root / name, target)
    args = ["--no-config", "--passes=" + ",".join(passes), "--clang-format-style=" + str(PROPOSED / ".clang-format"), "-i"]
    for i in range(0, len(files), FILES_PER_CALL):
        result = subprocess.run([codeformat, "--clang-format"] + args + files[i:i + FILES_PER_CALL], cwd=destination, capture_output=True, text=True)
        if result.returncode not in (0, 1):
            print(result.stdout + result.stderr, file=sys.stderr)


def compare(files, now, before):
    changed_files = 0
    lines = 0
    for name in files:
        a, b = read_text(before / name), read_text(now / name)
        if a != b:
            changed_files += 1
            lines += changed_lines(a, b)
    return changed_files, lines


def report_repo(codeformat, name, repo, files):
    config = (PROPOSED / ".codeformat").read_text(encoding="utf-8")
    rules = [r.strip() for r in re.search(r"^passes *= *(.*)$", config, re.M).group(1).split(",")]
    print(f"== {name}: {len(files)} files")
    with tempfile.TemporaryDirectory() as scratch:
        scratch = pathlib.Path(scratch)
        previous = scratch / "step0"
        formatted_tree(codeformat, files, [], repo, previous)  # clang-format only: no codeformat pass
        rows = [("clang-format alone (against the current files)", previous, repo)]
        for k, rule in enumerate(rules, start=1):
            current = scratch / f"step{k}"
            formatted_tree(codeformat, files, rules[:k], repo, current)
            rows.append((rule + " (added to the rules before it)", current, previous))
            previous = current
        for label, now, before in rows:
            changed_files, lines = compare(files, now, before)
            print(f"  {label:58} files {changed_files:4}  lines {lines:5}")
        changed_files, lines = compare(files, previous, repo)
        print(f"  {'ALL RULES, against the current files':58} files {changed_files:4}  lines {lines:5}")


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("action", choices=["report", "apply", "check"])
    parser.add_argument("--repos", default=",".join(DEFAULT_REPOS))
    parser.add_argument("--root", default=str(HERE.parent.parent), help="folder that holds the repositories")
    options = parser.parse_args()
    codeformat = find_codeformat()
    root = pathlib.Path(options.root)
    failed = False
    for name in [r for r in options.repos.split(",") if r]:
        repo = root / name
        if not (repo / ".git").exists():
            print(f"{name}: not a repository at {repo}", file=sys.stderr)
            failed = True
            continue
        files = repo_files(repo)
        if options.action == "report":
            report_repo(codeformat, name, repo, files)
        elif options.action == "check":
            listed = []
            for result in run_codeformat(codeformat, repo, ["--check"], files, True):
                listed += [line for line in result.stdout.splitlines() if line]
            print(f"{name}: {len(listed)} of {len(files)} files need formatting")
            for line in listed:
                print("  " + line)
            failed = failed or bool(listed)
        else:
            for rules in RULES_FILES:
                shutil.copyfile(PROPOSED / rules, repo / rules)
            for result in run_codeformat(codeformat, repo, ["-i"], files, False):
                if result.returncode not in (0, 1):
                    print(result.stdout + result.stderr, file=sys.stderr)
                    failed = True
            changed = subprocess.run(["git", "-C", str(repo), "status", "--short"], capture_output=True, text=True).stdout.splitlines()
            print(f"{name}: {len(files)} files formatted, {len(changed)} paths changed (nothing committed)")
    sys.exit(1 if failed else 0)


if __name__ == "__main__":
    main()
