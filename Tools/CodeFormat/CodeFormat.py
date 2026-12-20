r"""CodeFormat.py - build, run and enable the CodeFormat C++ formatter (and its VS Code extension) from one place.

WHAT IT IS FOR
    One machine-wide copy of PrismLab's formatter (clang-format first, then codeformat) that any project can opt into.
    A project opts in by having a `.codeformat` file at or above the source file; without it nothing extra happens.

USAGES
    Called by: CodeFormat.bat (one-line wrapper), the user, other projects' tasks (`python -I <path to this checkout>/CodeFormat.py format <paths>`).

HOW TO USE
    python -I CodeFormat.py build               build formatter\build\msvc\Release\codeformat.exe, copy it to bin\,
                                                 compile and package the extension to vscode\dist\codeformat-cpp.vsix
    python -I CodeFormat.py init <project>      copy templates\.codeformat (+ .clang-format when the project has none) into <project>
    python -I CodeFormat.py format <paths...>   clang-format then codeformat, in place; folders are searched for C/C++ files
    python -I CodeFormat.py check <paths...>    list the files that would change, exit 1 if any (CI)
    python -I CodeFormat.py install             install the extension into VS Code (code --install-extension)
    Files without a `.codeformat` above them get plain clang-format (the same fallback as the extension).

HOW TO MAKE YOUR OWN
    Add a subcommand to COMMANDS at the bottom; keep paths in the constants below.
"""

import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent
FORMATTER = ROOT / "Formatter"
EXTENSION = ROOT / "vscode"
TEMPLATES = ROOT / "Templates"
BIN = ROOT / "bin"
EXE = BIN / "codeformat.exe"
MARKER = ".codeformat"
CLANG_FORMAT_FILE = ".clang-format"
EXTENSIONS = {".c", ".cc", ".cpp", ".cxx", ".h", ".hh", ".hpp", ".hxx", ".inl"}
SKIP_DIRS = {".git", "build", "third_party", "node_modules", "out", "dist"}
VIOLATION = b"-Wclang-format-violations"  # in the stderr of `clang-format --dry-run` for a file that would change


def run(cmd, cwd=None, check=True):
    print("+", " ".join(str(c) for c in cmd))
    return subprocess.run([str(c) for c in cmd], cwd=cwd, check=check, shell=False)


def npm():
    # npm is npm.cmd on Windows; shutil.which resolves it.
    return shutil.which("npm") or "npm"


def build():
    run(["cmake", "--preset", "msvc"], cwd=FORMATTER)
    run(["cmake", "--build", "--preset", "msvc"], cwd=FORMATTER)
    BIN.mkdir(exist_ok=True)
    shutil.copy2(FORMATTER / "build" / "msvc" / "Release" / "codeformat.exe", EXE)
    run([npm(), "install", "--no-audit", "--no-fund"], cwd=EXTENSION)
    (EXTENSION / "dist").mkdir(exist_ok=True)  # vsce does not create it
    run([npm(), "run", "package"], cwd=EXTENSION)
    print("built:", EXE, "and", EXTENSION / "dist" / "codeformat-cpp.vsix")


def has_marker(path):
    return any((d / MARKER).is_file() for d in [path.parent, *path.parent.parents])


def sources(paths):
    for p in map(Path, paths):
        if p.is_dir():
            for f in sorted(p.rglob("*")):
                if f.suffix in EXTENSIONS and not (SKIP_DIRS & set(f.relative_to(p).parts)):
                    yield f.resolve()
        else:
            yield p.resolve()


def tool_error(f, result):
    stderr = result.stderr.decode(errors="replace") if isinstance(result.stderr, bytes) else result.stderr
    print("error:", f, f"exit code {result.returncode}", stderr.strip())
    return 2


def plain_clang_format(f, check):
    """Plain clang-format for one file: whether it differs from the formatted text; None when clang-format failed."""
    try:
        r = subprocess.run(["clang-format", "--dry-run", "-Werror", str(f)], capture_output=True)
        if r.returncode == 0:
            return False
        if VIOLATION not in r.stderr:  # an unreadable file or a bad .clang-format, not a difference
            tool_error(f, r)
            return None
        if not check:
            r = subprocess.run(["clang-format", "-i", str(f)], capture_output=True)
            if r.returncode != 0:
                tool_error(f, r)
                return None
    except FileNotFoundError:
        print("error:", f, "clang-format is not on PATH")
        return None
    return True


def format_files(paths, check):
    changed = []
    for f in sources(paths):
        if has_marker(f):
            cmd = [EXE, "--check" if check else "-i", "--clang-format", f]
            r = subprocess.run([str(c) for c in cmd], cwd=f.parent, capture_output=True, text=True)
            # 1 is "would change" in check mode only; anything else, a crash included, is a failure.
            if r.returncode not in ((0, 1) if check else (0,)):
                return tool_error(f, r)
            if r.stdout.strip() or (check and r.returncode == 1):
                changed.append(f)
        else:  # not opted in: plain clang-format
            differs = plain_clang_format(f, check)
            if differs is None:
                return 2
            if differs:
                changed.append(f)
    for f in changed:
        print(("would change: " if check else "formatted: ") + str(f))
    return 1 if (check and changed) else 0


def init(project):
    dest = Path(project)
    if not dest.is_dir():
        print("not a folder:", dest)
        return 2
    for name in (MARKER, CLANG_FORMAT_FILE):
        target = dest / name
        if target.exists():
            print("kept existing", target)
        else:
            shutil.copy2(TEMPLATES / name, target)
            print("created", target)
    print(
        "Next: python -I CodeFormat.py install   (once per machine), then reload VS Code; set codeformat.codeformatPath to",
        EXE,
        "if codeformat is not on PATH.",
    )
    return 0


def install():
    run(["code", "--install-extension", EXTENSION / "dist" / "codeformat-cpp.vsix"])


COMMANDS = {
    "build": lambda a: build(),
    "init": lambda a: init(a[0]),
    "format": lambda a: format_files(a, False),
    "check": lambda a: format_files(a, True),
    "install": lambda a: install(),
}

if __name__ == "__main__":
    if len(sys.argv) < 2 or sys.argv[1] not in COMMANDS:
        print(__doc__)
        sys.exit(2)
    sys.exit(COMMANDS[sys.argv[1]](sys.argv[2:]) or 0)
