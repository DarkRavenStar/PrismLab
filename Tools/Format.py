# Tools/Format.py
# Formats first-party C++ and HLSL files with clang-format + codeformat, from any editor, a hook or a terminal.
"""Usage:
  python -IB Tools/Format.py --file PATH [--file PATH ...]   format these files
  python -IB Tools/Format.py --staged                        format the staged first-party files
  python -IB Tools/Format.py --all                           format every file the Check.py format step covers
  python -IB Tools/Format.py ... --check                     change nothing
  python -IB Tools/Format.py --install-extension             install the packaged VS Code extension
  python -IB Tools/Format.py --selftest                      checks this script's own judgements; starts nothing

Options:
  --staged
      Re-stage the files yourself afterwards.

  --check
      Lists the files that need formatting, and exits 1 if there are any.

Pipeline:
  The same as `Tools/Check.py` (the format step):
      clang-format first, then codeformat (`.codeformat` at the repository root).

Which codeformat:
  Tools/Bin/CodeFormat(.exe), when that copy was built from the sources of this checkout (Tools/ToolSources.py).
      The copy is from a release's tools archive or a Release build of Tools/CodeFormat/Formatter.
      It is git-ignored and kept when Build/ is deleted.

  Else the shared `ensure_codeformat` driver finds or builds one below Tools/CodeFormat/Formatter/build.

Which clang-format:
  `TOOLCHAINS.find_clang_format`.

Skipped files:
  - Files under a folder named in `Exclude:` of `.codeformat` (ThirdParty, build, ...) are never changed.
  - The file lists here skip FORMAT_SKIPPED_FOLDERS as well.
  - A --file outside FORMAT_DIRS is formatted too (an editor may pass any open file).
    Unless it is in a skipped folder or has another suffix.

Exit code:
  - 0: done, or nothing to change.
  - 1: --check found files that need formatting.
  - 2: a tool is missing or failed, or bad usage.
"""

import argparse
import importlib.util
import os
import shutil
import subprocess
import sys
from pathlib import Path

sys.dont_write_bytecode = True
ROOT = Path(__file__).resolve().parent.parent

EXIT_OK = 0
EXIT_NEEDS_FORMATTING = 1
EXIT_FAILED = 2
GIT_TIMEOUT_SECONDS = 60  # `git diff --cached` on a large index
TOOLS_BIN = ROOT / "Tools" / "Bin"  # Release copies of codeformat and PrismLabLint, outside Build/ (Docs/TOOLS.md)
CODEFORMAT_NAME = "CodeFormat" + (".exe" if os.name == "nt" else "")
EXTENSION = ROOT / "Tools" / "CodeFormat" / "VSCode"
PACKAGE_NAME = "codeformat-cpp.vsix"
TEMPLATES = ROOT / "Tools" / "CodeFormat" / "Templates"
MARKER = ".codeformat"
CLANG_FORMAT_FILE = ".clang-format"
EXTENSIONS = {".c", ".cc", ".cpp", ".cxx", ".h", ".hh", ".hpp", ".hxx", ".inl"}
SKIP_DIRS = {".git", "build", "Build", "third_party", "ThirdParty", "node_modules", "out", "Out", "dist", "Dist"}
VIOLATION = b"-Wclang-format-violations"


def load_check():
    """Tools/Check.py loaded by path: isolated mode (python -I) keeps this folder off sys.path."""

    spec = importlib.util.spec_from_file_location("Check", Path(__file__).resolve().with_name("Check.py"))
    module = sys.modules["Check"] = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)

    return module


def is_build_folder(name):
    """build, build-msvc, build_x: a build folder. A folder that only starts with the letters (builder) is source."""

    return name.lower() == "build" or name.lower().startswith(("build-", "build_"))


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


def ensure_codeformat(context, is_for_tests=False):
    """Builds the formatter of Tools/CodeFormat (Release; with the compiler of find_tool_build() of Tools/Toolchains.py) once below
    Tools/CodeFormat/Formatter/build, which --clean-after leaves alone; later runs find the executable and build nothing.
    Returns (state, detail, preset): state ok (preset names the entry of CODEFORMAT_BUILDS that was used), skip (no compiler
    to build it with) or fail (the build failed). is_for_tests: a build folder, which holds CodeFormatTests too, goes before the
    copy in Tools/Bin."""

    tool_sources = context["tool_common"].load_tool("ToolSources")
    is_copy_current = tool_sources.is_tool_current(context["CODEFORMAT_BIN"], "CodeFormat", ROOT)

    if is_copy_current and not is_for_tests:
        return "ok", "", context["CODEFORMAT_BIN_PRESET"]

    state, detail, preset = ensure_built_codeformat(context, tool_sources, is_for_tests)

    if state == "skip" and is_copy_current:
        return "ok", "", context["CODEFORMAT_BIN_PRESET"]

    if state == "ok" and not is_copy_current:  # editors start the copy in Tools/Bin, so replace another version
        if not tool_sources.publish_tool(context["codeformat_program"](preset), context["CODEFORMAT_BIN"]):
            print(f"format: {context['CODEFORMAT_BIN']} was not replaced: close the editor that runs it and try again", file=sys.stderr)

    return state, detail, preset


def has_current_tests(context, preset, build):
    """True when the build folder of `preset` registers the golden tests (a release build leaves them out) and holds a
    CodeFormatTests that is as new as its sources: the tests have no source hash of their own."""

    registered = context["CODEFORMAT_FOLDER"] / "Build" / build["folder"] / "CTestTestfile.cmake"

    if not registered.is_file() or "golden" not in registered.read_text(encoding="utf-8", errors="replace"):
        return False

    program = context["codeformat_program"](preset)
    tests = program.with_name("CodeFormatTests" + program.suffix)
    source_times = [path.stat().st_mtime for path in context["codeformat_sources"]() if path.exists()]

    return is_newer_than_sources(tests.stat().st_mtime if tests.is_file() else None, source_times)


def ensure_built_codeformat(context, tool_sources, is_for_tests):
    """ensure_codeformat below Tools/CodeFormat/Formatter/build: a program there is judged by its source hash too."""

    for preset, build in context["CODEFORMAT_BUILDS"].items():
        program = context["codeformat_program"](preset)
        # A program of other sources is rebuilt, so a new pass is never missing.
        is_current = tool_sources.is_tool_current(program, "CodeFormat", ROOT)

        if is_current and (not is_for_tests or has_current_tests(context, preset, build)):
            return "ok", "", preset

    toolchains = context["TOOLCHAINS"]
    tool_build, info, missing = toolchains.find_tool_build()

    if tool_build is None:
        return "skip", f"codeformat is not built and no compiler is available to build it ({missing})", None

    preset = context["CODEFORMAT_VISUAL_STUDIO_BUILD"] if tool_build.is_visual_studio else context["CODEFORMAT_NINJA_BUILD"]
    build = context["CODEFORMAT_BUILDS"][preset]
    # The formatter looks for doctest two folders up from its own (its default fits a repository that holds it directly under Tools/), so the folder is passed explicitly.
    doctest = f"-DTOOLS_DOCTEST_DIR={(ROOT / 'ThirdParty' / 'doctest').as_posix()}"
    options = [doctest, "-DCODEFORMAT_BUILD_TESTS=ON"]  # a release build leaves OFF in the cache of the same folder

    if not tool_build.is_visual_studio:
        options += toolchains.ninja_tool_options(tool_build)

    output = ""

    for command in (["cmake", *build["configure"], *options], ["cmake", *build["build"]]):
        code, out = toolchains.invoke(
            tool_build.toolchain, command, context["CODEFORMAT_FOLDER"], info, context["STEP_TIMEOUT_SECONDS"]["build"]
        )
        output += out

        if code != 0:
            context["write_log"]("CodeFormat", "build", output)

            return (
                "fail",
                f"building Tools/CodeFormat/Formatter with {tool_build.toolchain} failed (Build/CheckLogs/CodeFormat-build.log):\n"
                + "\n".join(output.strip().splitlines()[-15:]),
                preset,
            )

    context["write_log"]("CodeFormat", "build", output)
    program = context["codeformat_program"](preset)

    if tool_sources.is_tool_current(program, "CodeFormat", ROOT):
        return "ok", "", preset

    return "fail", f"codeformat build finished but {program} is missing or of other sources (did a source change meanwhile?)", preset


def find_codeformat(check):
    """Resolve or build codeformat through the one freshness check used by every caller."""

    state, detail, preset = ensure_codeformat(vars(check))

    return (check.codeformat_program(preset), "") if state == "ok" else (None, detail or state)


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


def plain_clang_format(f, check, clang_format):
    """Plain clang-format for one file: whether it differs from the formatted text; None when clang-format failed."""

    try:
        r = subprocess.run([str(clang_format), "--dry-run", "-Werror", str(f)], capture_output=True)

        if r.returncode == 0:
            return False

        if VIOLATION not in r.stderr:  # an unreadable file or a bad .clang-format, not a difference
            tool_error(f, r)

            return None

        if not check:
            r = subprocess.run([str(clang_format), "-i", str(f)], capture_output=True)

            if r.returncode != 0:
                tool_error(f, r)

                return None
    except FileNotFoundError:
        print("error:", f, "clang-format is not on PATH")

        return None

    return True


def run_formatter(check, files, check_only):
    """clang-format + codeformat over `files`. Returns the exit code (see the header)."""

    if not (ROOT / ".clang-format").exists():
        print("format: no .clang-format at the repository root", file=sys.stderr)

        return EXIT_FAILED

    clang_format = check.TOOLCHAINS.find_clang_format()

    if not clang_format:
        print("format: clang-format not found (install LLVM or put clang-format on PATH)", file=sys.stderr)

        return EXIT_FAILED

    opted_in = [Path(file) for file in files if has_marker(Path(file))]
    plain = [Path(file) for file in files if not has_marker(Path(file))]
    needs_formatting = False

    if opted_in:
        program, problem = find_codeformat(check)

        if program is None:
            print("format: codeformat is not available: " + problem, file=sys.stderr)

            return EXIT_FAILED

        arguments = [str(program), "--check" if check_only else "-i", f"--clang-format={clang_format}"]
        code, out, err = check.run_in_batches(arguments, [str(file) for file in opted_in])

        if out.strip():
            print(out.strip())

        if err.strip():
            print(err.strip(), file=sys.stderr)

        if code != EXIT_OK and not (check_only and code == EXIT_NEEDS_FORMATTING):
            print(f"format: the formatter failed (exit code {code})", file=sys.stderr)

            return EXIT_FAILED

        needs_formatting = code == EXIT_NEEDS_FORMATTING

    for file in plain:
        differs = plain_clang_format(file, check_only, clang_format)

        if differs is None:
            return EXIT_FAILED

        if differs:
            print(("would change: " if check_only else "formatted: ") + str(file))
            needs_formatting = True

    if check_only and needs_formatting:
        return EXIT_NEEDS_FORMATTING

    print(f"format: {len(files)} files {'are formatted' if check_only else 'formatted'}")

    return EXIT_OK


def build_extension(check):
    """Build codeformat through the shared driver and package the VS Code extension."""

    program, problem = find_codeformat(check)

    if program is None:
        print("format: " + problem, file=sys.stderr)

        return EXIT_FAILED

    TOOLS_BIN.mkdir(exist_ok=True)
    destination = TOOLS_BIN / CODEFORMAT_NAME

    if program.resolve() != destination.resolve():
        shutil.copy2(program, destination)

    npm = shutil.which("npm") or "npm"
    subprocess.run([npm, "install", "--no-audit", "--no-fund"], cwd=EXTENSION, check=True)
    (EXTENSION / "Dist").mkdir(exist_ok=True)
    subprocess.run([npm, "run", "package"], cwd=EXTENSION, check=True)
    print(f"built: {destination} and {EXTENSION / 'Dist' / PACKAGE_NAME}")

    return EXIT_OK


def initialize_project(project):
    if not project.is_dir():
        print("format: not a folder: " + str(project), file=sys.stderr)

        return EXIT_FAILED

    for name in (MARKER, CLANG_FORMAT_FILE):
        target = project / name

        if target.exists():
            print("kept existing", target)
        else:
            shutil.copy2(TEMPLATES / name, target)
            print("created", target)

    return EXIT_OK


def install_extension():
    package = EXTENSION / "Dist" / PACKAGE_NAME
    subprocess.run([shutil.which("code") or "code", "--install-extension", str(package)], check=True)

    return EXIT_OK


def build_parser():
    parser = argparse.ArgumentParser(prog="Format.py", description="Format first-party C++/HLSL files (clang-format + codeformat).")
    parser.add_argument("command", nargs="?", choices=("build", "init", "format", "check", "install"), help="external-project commands")
    parser.add_argument("paths", nargs="*", help="project folder or external C/C++ files and folders")
    parser.add_argument("--install-extension", action="store_true", help="install the packaged VS Code extension")
    parser.add_argument("--file", action="append", default=[], metavar="PATH", help="format this file (repeatable)")
    parser.add_argument("--staged", action="store_true", help="format the staged first-party files")
    parser.add_argument("--all", action="store_true", help="format every file the Check.py format step covers")
    parser.add_argument("--check", action="store_true", help="change nothing; exit 1 when a file needs formatting")
    parser.add_argument("--selftest", action="store_true", help="check this script's own judgements")

    return parser


def is_check_only(options):
    """The `check` command and --check change nothing, also `format PATH --check`."""

    return options.command == "check" or options.check


def formatter_result_selftest(expect):
    """Regression cases for both pipelines; every process is replaced by a tool result."""

    import contextlib
    import io
    import tempfile
    from types import SimpleNamespace
    from unittest import mock

    def format_with(results, check_only, opted_in):
        calls = []
        pending = list(results)

        def answer(command, **options):
            calls.append([str(part) for part in command])
            result = pending.pop(0)

            if isinstance(result, BaseException):
                raise result

            code, stderr = result
            empty = "" if options.get("text") else b""

            return subprocess.CompletedProcess(command, code, empty, stderr.decode() if options.get("text") else stderr)

        def batches(arguments, files):
            result = answer([*arguments, *files], text=True)

            return result.returncode, result.stdout, result.stderr

        check = SimpleNamespace(TOOLCHAINS=SimpleNamespace(find_clang_format=lambda: "clang-format"), run_in_batches=batches)

        with tempfile.TemporaryDirectory() as folder:
            root = Path(folder)
            file = root / "a.cpp"
            file.write_bytes(b"int   x;\n")
            (root / CLANG_FORMAT_FILE).write_bytes(b"BasedOnStyle: LLVM\n")

            if opted_in:
                (root / MARKER).write_bytes(b"Version: 1\n")

            with mock.patch.dict(globals(), ROOT=root, find_codeformat=lambda _: (Path("codeformat"), "")):
                with (
                    mock.patch.object(subprocess, "run", answer),
                    contextlib.redirect_stdout(io.StringIO()),
                    contextlib.redirect_stderr(io.StringIO()),
                ):
                    code = run_formatter(check, [str(file)], check_only)

        return code, calls

    crash_exit_code = -1073741819  # Windows access violation
    violation = b"a.cpp:1:4: error: code should be clang-formatted [-Wclang-format-violations]\n"

    for check_only in (True, False):
        code, _ = format_with([(crash_exit_code, b"")], check_only, True)
        expect("a codeformat crash is a failure", code == EXIT_FAILED)
        code, _ = format_with([(1, b"error: cannot read a.cpp\n")], check_only, False)
        expect("a clang-format error is a failure", code == EXIT_FAILED)
        code, _ = format_with([FileNotFoundError("clang-format")], check_only, False)
        expect("a missing clang-format is a failure", code == EXIT_FAILED)

    code, _ = format_with([(1, b"")], True, True)
    expect("codeformat exit 1 in check mode means a difference", code == EXIT_NEEDS_FORMATTING)
    code, _ = format_with([(1, b"")], False, True)
    expect("codeformat exit 1 in format mode is a failure", code == EXIT_FAILED)
    code, calls = format_with([(1, violation)], True, False)
    expect("a clang-format violation means a difference", code == EXIT_NEEDS_FORMATTING and len(calls) == 1)
    code, calls = format_with([(1, violation), (0, b"")], False, False)
    expect("a clang-format violation rewrites the file", code == EXIT_OK and len(calls) == 2 and "-i" in calls[1])
    code, _ = format_with([(1, violation), (1, b"error: cannot write a.cpp\n")], False, False)
    expect("a failing clang-format write is a failure", code == EXIT_FAILED)


def build_message_selftest(expect):
    """The build names what it made (Docs/MANUAL_TESTING.md, formatter step 1); no compiler and no npm runs."""

    import contextlib
    import io
    import tempfile
    from unittest import mock

    with tempfile.TemporaryDirectory() as folder:
        tools_bin = Path(folder) / "Bin"
        tools_bin.mkdir()
        program = tools_bin / CODEFORMAT_NAME
        program.touch()
        output = io.StringIO()
        replaced = {"find_codeformat": lambda check: (program, ""), "TOOLS_BIN": tools_bin, "EXTENSION": Path(folder)}

        with mock.patch.dict(globals(), replaced), mock.patch.object(subprocess, "run"), contextlib.redirect_stdout(output):
            code = build_extension(None)

        names_both = CODEFORMAT_NAME in output.getvalue() and PACKAGE_NAME in output.getvalue()
        expect("a finished build names the program and the package", code == EXIT_OK and "built:" in output.getvalue() and names_both)


def selftest():
    """Checks selection, arguments and tool results with mocked processes; starts no process."""

    suffixes = (".h", ".cpp", ".hlsl", ".hlsli")
    skipped = ("ThirdParty", "Build", "Golden")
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
    expect("a current program of a build folder is used", is_newer_than_sources(10.0, [5.0, 10.0]))
    expect("a stale or missing one is not", not is_newer_than_sources(4.0, [5.0]) and not is_newer_than_sources(None, []))
    parser = build_parser()
    expect("--file is repeatable", parser.parse_args(["--file", "a.cpp", "--file", "b.h"]).file == ["a.cpp", "b.h"])
    expect("--check combines with --all", parser.parse_args(["--all", "--check"]).check)
    expect("format PATH --check changes nothing", is_check_only(parser.parse_args(["format", "src", "--check"])))
    expect("format PATH formats", not is_check_only(parser.parse_args(["format", "src"])))
    expect("modes default to off", not any([parser.parse_args([]).staged, parser.parse_args([]).all, parser.parse_args([]).file]))
    expect("extension flag parses", parser.parse_args(["--install-extension"]).install_extension)
    expect("external command parses", parser.parse_args(["check", "src"]).paths == ["src"])

    formatter_result_selftest(expect)
    build_message_selftest(expect)

    for failure in failures:
        print("FAIL " + failure)

    print(f"format selftest: {'FAILED' if failures else 'ok'}")

    return EXIT_FAILED if failures else EXIT_OK


def main(argv):
    parser = build_parser()
    options = parser.parse_args(argv)

    if options.selftest:
        return selftest()

    if options.install_extension or options.command == "install":
        return install_extension()

    if options.command == "init":
        if len(options.paths) != 1:
            print("format: init requires one project folder", file=sys.stderr)

            return EXIT_FAILED

        return initialize_project(Path(options.paths[0]))

    if options.command == "build":
        return build_extension(load_check())

    if options.command in ("format", "check"):
        if not options.paths:
            print("format: the command requires files or folders", file=sys.stderr)

            return EXIT_FAILED

        return run_formatter(load_check(), [str(file) for file in sources(options.paths)], is_check_only(options))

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
    try:
        sys.exit(main(sys.argv[1:]))
    except (subprocess.CalledProcessError, OSError) as error:
        print("format: " + str(error), file=sys.stderr)
        sys.exit(EXIT_FAILED)
