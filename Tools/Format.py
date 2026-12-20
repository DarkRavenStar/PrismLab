# Tools/Format.py
# Formats first-party C++ and HLSL files with clang-format + codeformat, from any editor, a hook or a terminal.
"""Usage: python -IB Tools/Format.py --file PATH [--file PATH ...]   format these files
       python -IB Tools/Format.py --staged                           format the staged first-party files (re-stage them afterwards)
       python -IB Tools/Format.py --all                              format every file the Check.py format step covers
       python -IB Tools/Format.py ... --check                        change nothing; list the files that need formatting, exit 1 if any
       python -IB Tools/Format.py --selftest                         checks this script's own judgements; starts nothing

It runs the same pipeline as `Tools/Check.py` (the format step): clang-format first, then codeformat (`.codeformat` at the
repository root). codeformat is Tools/bin/codeformat(.exe) when that copy (a Release build of Tools/CodeFormat/Formatter puts
it there; git-ignored, kept when build/ is deleted) is newer than its sources, else the one Check.py finds or builds once below
Tools/CodeFormat/Formatter/build (`ensure_codeformat`); clang-format is `TOOLCHAINS.find_clang_format`.
Files under a folder named in `Exclude:` of `.codeformat` (ThirdParty, build, ...) are never changed, and the file lists here
skip FORMAT_SKIPPED_FOLDERS as well. A --file outside FORMAT_DIRS is formatted too (an editor may pass any open file) unless
it is in a skipped folder or has another suffix.
Exit codes: 0 done / nothing to change, 1 --check found files that need formatting, 2 a tool is missing or failed, or bad usage."""

import argparse
import importlib.util
import os
import subprocess
import sys
from pathlib import Path

sys.dont_write_bytecode = True
ROOT = Path(__file__).resolve().parent.parent

EXIT_OK = 0
EXIT_NEEDS_FORMATTING = 1
EXIT_FAILED = 2
GIT_TIMEOUT_SECONDS = 60  # `git diff --cached` on a large index
TOOLS_BIN = ROOT / "Tools" / "bin"  # Release copies of codeformat and prismlab_lint, outside build/ (Docs/TOOLS.md)
CODEFORMAT_NAME = "codeformat" + (".exe" if os.name == "nt" else "")


def load_check():
    """Tools/Check.py loaded by path: isolated mode (python -I) keeps this folder off sys.path."""
    spec = importlib.util.spec_from_file_location("Check", Path(__file__).resolve().with_name("Check.py"))
    module = sys.modules["Check"] = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def is_build_folder(name):
    """build, build-msvc, build_x: a build folder. A folder that only starts with the letters (builder) is source."""
    return name == "build" or name.startswith(("build-", "build_"))


def is_in_skipped_folder(relative_parts, skipped_folders):
    """True when a path segment is a skipped folder or a build folder; Check.py's format step asks this function too."""
    return any(part in skipped_folders or is_build_folder(part) for part in relative_parts)


def is_formattable(relative, suffixes, skipped_folders):
    """A path (relative to the repository root, `/` or `\\` separated) with a formattable suffix outside the skipped folders."""
    parts = Path(relative.replace("\\", "/")).parts
    return bool(parts) and Path(parts[-1]).suffix in suffixes and not is_in_skipped_folder(parts[:-1], skipped_folders)


def is_in_format_dirs(relative, format_dirs):
    """True when the path lies in one of Check.py's FORMAT_DIRS (the first-party code the format step covers)."""
    text = relative.replace("\\", "/")
    return any(text == d or text.startswith(d.rstrip("/") + "/") for d in format_dirs)


def all_files(check):
    """The files of the Check.py format step: FORMAT_DIRS, FORMAT_SUFFIXES, minus FORMAT_SKIPPED_FOLDERS."""
    found = []
    for folder in check.FORMAT_DIRS:
        base = ROOT / folder
        if base.is_dir():
            for path in sorted(base.rglob("*")):
                relative = path.relative_to(ROOT).as_posix()
                if path.is_file() and is_formattable(relative, check.FORMAT_SUFFIXES, check.FORMAT_SKIPPED_FOLDERS):
                    found.append(str(path))
    return found


def staged_files(check):
    """Staged (added, copied, modified, renamed) first-party files, or None when git failed."""
    result = subprocess.run(
        ["git", "diff", "--cached", "--name-only", "--diff-filter=ACMR", "-z"],
        cwd=ROOT,
        capture_output=True,
        text=True,
        timeout=GIT_TIMEOUT_SECONDS,
    )
    if result.returncode != 0:
        print("format: git diff --cached failed: " + result.stderr.strip(), file=sys.stderr)
        return None
    names = [name for name in result.stdout.split("\0") if name]
    return [
        str(ROOT / name)
        for name in names
        if is_in_format_dirs(name, check.FORMAT_DIRS)
        and is_formattable(name, check.FORMAT_SUFFIXES, check.FORMAT_SKIPPED_FOLDERS)
        and (ROOT / name).is_file()
    ]


def explicit_files(check, names):
    """The --file arguments that can be formatted; the others are reported on stderr. Relative names are taken from the current folder."""
    chosen = []
    for name in names:
        path = Path(name).resolve()
        try:
            relative = path.relative_to(ROOT).as_posix()
        except ValueError:
            print(f"format: skipped {name}: outside the repository", file=sys.stderr)
            continue
        if not is_formattable(relative, check.FORMAT_SUFFIXES, check.FORMAT_SKIPPED_FOLDERS):
            print(f"format: skipped {relative}: not a first-party C++/HLSL file", file=sys.stderr)
        elif not path.is_file():
            print(f"format: skipped {relative}: no such file", file=sys.stderr)
        else:
            chosen.append(str(path))
    return chosen


def is_newer_than_sources(program_time, source_times):
    """True when a program written at program_time (None: missing) is at least as new as every source time."""
    return program_time is not None and all(program_time >= time for time in source_times)


def find_codeformat(check):
    """(program, problem): Tools/bin/codeformat when it is current, else Check.py's build (built now when missing or stale);
    program is None with the reason when neither is available."""
    program = TOOLS_BIN / CODEFORMAT_NAME
    program_time = program.stat().st_mtime if program.is_file() else None
    if is_newer_than_sources(program_time, [path.stat().st_mtime for path in check.codeformat_sources() if path.exists()]):
        return program, ""
    state, detail, preset = check.ensure_codeformat()
    return (check.codeformat_program(preset), "") if state == "ok" else (None, detail or state)


def run_formatter(check, files, check_only):
    """clang-format + codeformat over `files`. Returns the exit code (see the header)."""
    if not (ROOT / ".clang-format").exists():
        print("format: no .clang-format at the repository root", file=sys.stderr)
        return EXIT_FAILED
    clang_format = check.TOOLCHAINS.find_clang_format()
    if not clang_format:
        print("format: clang-format not found (install LLVM or put clang-format on PATH)", file=sys.stderr)
        return EXIT_FAILED
    program, problem = find_codeformat(check)
    if program is None:
        print("format: codeformat is not available: " + problem, file=sys.stderr)
        return EXIT_FAILED
    arguments = [str(program), "--check" if check_only else "-i", f"--clang-format={clang_format}"]
    code, out, err = check.run_in_batches(arguments, files)
    if out.strip():
        print(out.strip())
    if err.strip():
        print(err.strip(), file=sys.stderr)
    if code == EXIT_NEEDS_FORMATTING and check_only:
        print(f"format: {len(out.split())} of {len(files)} files need formatting (run without --check)", file=sys.stderr)
        return EXIT_NEEDS_FORMATTING
    if code != 0:
        print(f"format: the formatter failed (exit code {code})", file=sys.stderr)
        return EXIT_FAILED
    print(f"format: {len(files)} files {'are formatted' if check_only else 'formatted'}")
    return EXIT_OK


def build_parser():
    parser = argparse.ArgumentParser(prog="Format.py", description="Format first-party C++/HLSL files (clang-format + codeformat).")
    parser.add_argument("--file", action="append", default=[], metavar="PATH", help="format this file (repeatable)")
    parser.add_argument("--staged", action="store_true", help="format the staged first-party files")
    parser.add_argument("--all", action="store_true", help="format every file the Check.py format step covers")
    parser.add_argument("--check", action="store_true", help="change nothing; exit 1 when a file needs formatting")
    parser.add_argument("--selftest", action="store_true", help="check this script's own judgements")
    return parser


def selftest():
    """Pure checks of the file selection and the argument rules; starts no process."""
    suffixes = (".h", ".cpp", ".hlsl", ".hlsli")
    skipped = ("ThirdParty", "build", "Golden")
    failures = []

    def expect(name, condition):
        if not condition:
            failures.append(name)

    expect("a Source file is formattable", is_formattable("Source/Render/Foo.cpp", suffixes, skipped))
    expect("HLSL includes are formattable", is_formattable("Source/Render/Foo.hlsli", suffixes, skipped))
    expect("backslashes work", is_formattable("Source\\Render\\Foo.h", suffixes, skipped))
    expect("ThirdParty is skipped", not is_formattable("ThirdParty/foo/bar.cpp", suffixes, skipped))
    expect("a nested ThirdParty is skipped", not is_formattable("Source/ThirdParty/bar.h", suffixes, skipped))
    expect("a build folder prefix is skipped", not is_formattable("Source/build-msvc/x.cpp", suffixes, skipped))
    expect("a folder that only starts with build is formatted", is_formattable("Source/Render/builder/a.h", suffixes, skipped))
    expect("a file named like a skipped folder is not skipped", is_formattable("Source/build.cpp", suffixes, skipped))
    expect("Golden test data is skipped", not is_formattable("Tools/Tests/Golden/a.in.cpp", suffixes, skipped))
    expect("other suffixes are not formattable", not is_formattable("Source/notes.md", suffixes, skipped))
    expect("a path without a name is not formattable", not is_formattable("", suffixes, skipped))
    dirs = ("Source", "Tools/Metagen")
    expect("a path in FORMAT_DIRS", is_in_format_dirs("Source/Core/A.h", dirs) and is_in_format_dirs("Tools/Metagen/x.cpp", dirs))
    expect("a path outside FORMAT_DIRS", not is_in_format_dirs("Tools/other/x.cpp", dirs) and not is_in_format_dirs("SourceX/a.h", dirs))
    expect("a current Tools/bin program is used", is_newer_than_sources(10.0, [5.0, 10.0]))
    expect("a stale or missing Tools/bin program is not", not is_newer_than_sources(4.0, [5.0]) and not is_newer_than_sources(None, []))
    parser = build_parser()
    expect("--file is repeatable", parser.parse_args(["--file", "a.cpp", "--file", "b.h"]).file == ["a.cpp", "b.h"])
    expect("--check combines with --all", parser.parse_args(["--all", "--check"]).check)
    expect("modes default to off", not any([parser.parse_args([]).staged, parser.parse_args([]).all, parser.parse_args([]).file]))
    for failure in failures:
        print("FAIL " + failure)
    print(f"format selftest: {'FAILED' if failures else 'ok'}")
    return EXIT_FAILED if failures else EXIT_OK


def main(argv):
    parser = build_parser()
    options = parser.parse_args(argv)
    if options.selftest:
        return selftest()
    if not (options.file or options.staged or options.all):
        parser.print_usage(sys.stderr)
        print("format: choose --file PATH, --staged or --all", file=sys.stderr)
        return EXIT_FAILED
    check = load_check()
    files = []
    if options.all:
        files += all_files(check)
    if options.staged:
        staged = staged_files(check)
        if staged is None:
            return EXIT_FAILED
        files += staged
    files += explicit_files(check, options.file)
    files = sorted(set(files))
    if not files:
        print("format: no files to format")
        return EXIT_OK
    return run_formatter(check, files, options.check)


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
