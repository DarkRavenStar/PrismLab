# Tools/Lint.py
"""Pass-through launcher of prismlab_lint, the C++ engine of the rules in Tools/lint_rules.toml (see Docs/Lint/README.md).

Usage: python -IB Tools/Lint.py [prismlab_lint options]            # every option goes to the engine unchanged:
       python -IB Tools/Lint.py                                     # every enabled rule; exit 0 pass, 1 rule failed, 2 usage error
       python -IB Tools/Lint.py --only acronyms,nesting             # some rules (names and aliases of lint_rules.toml)
       python -IB Tools/Lint.py --file Source/A.cpp | --staged      # some files only
       python -IB Tools/Lint.py --update-baseline | --init-baseline # baselines only shrink; --init-baseline creates a missing one
       python -IB Tools/Lint.py --benchmark                         # per-phase timings and cache hits / misses of the run
       python -IB Tools/Lint.py --no-cache                          # a cold run: Tools/bin/.lint_cache.bin is neither read nor written
       python -IB Tools/Lint.py --selftest                          # the engine starts and speaks this launcher's protocol

The engine is Tools/bin/prismlab_lint(.exe) (a Release build of Tools/Lint copies it there; git-ignored). It is built here with
CMake when it is missing or older than Tools/Lint/Src, Tools/Common, Tools/CodeFormat/Formatter/Src or the CMake files that build
it (Tools/Lint/CMakeLists.txt, Tools/Lint/CMakePresets.json, Tools/CodeFormat/Formatter/CMakeLists.txt). PRISMLAB_LINT_EXE names
another binary (never rebuilt). Tools/Check.py imports this file for its lint step (run_rules). The rules' judgements are pinned
by Tools/Lint/Tests/LintTests.cpp (lint_tests); Tools/Lint/Tests/CLITests.py runs the real programs."""

import os
import sys

sys.dont_write_bytecode = True  # only os and sys are imported up front: a pass-through run pays for nothing else
ROOT = os.path.dirname(os.path.dirname(os.path.realpath(__file__)))
ENGINE_PROTOCOL = 4  # PROTOCOL_VERSION of Tools/Lint/Src/Main.cpp: an older binary refuses to run
ENGINE_ENV = "PRISMLAB_LINT_EXE"
ENGINE = os.path.join(ROOT, "Tools", "bin", "prismlab_lint.exe" if os.name == "nt" else "prismlab_lint")
# what the binary is built from: folders (every file below) and single files (the build scripts)
SOURCES = tuple(
    os.path.join(ROOT, *parts)
    for parts in (
        ("Tools", "Lint", "Src"),
        ("Tools", "Common"),
        ("Tools", "CodeFormat", "Formatter", "Src"),
        ("Tools", "Lint", "CMakeLists.txt"),
        ("Tools", "Lint", "CMakePresets.json"),
        ("Tools", "CodeFormat", "Formatter", "CMakeLists.txt"),
    )
)
BUILD_PRESET = "msvc" if os.name == "nt" else "gcc"  # presets of Tools/Lint/CMakePresets.json
BUILD_TIMEOUT_SECONDS = 1800


def newest_source_time(sources=SOURCES):
    """Modification time of the newest file among the sources: single files, and every file below the folders (0 when none)."""
    newest, pending = 0.0, [str(source) for source in sources]
    while pending:
        source = pending.pop()
        if os.path.isfile(source):
            newest = max(newest, os.stat(source).st_mtime)
            continue
        with os.scandir(source) as entries:
            for entry in entries:
                if entry.is_dir():
                    pending.append(entry.path)
                else:
                    newest = max(newest, entry.stat().st_mtime)
    return newest


def load_toolchains():
    """Tools/Toolchains.py, loaded by path through Tools/ToolCommon.py: isolated mode keeps Tools/ off sys.path."""
    import importlib.util

    common = sys.modules.get("ToolCommon")
    if common is None:
        spec = importlib.util.spec_from_file_location("ToolCommon", os.path.join(ROOT, "Tools", "ToolCommon.py"))
        common = sys.modules["ToolCommon"] = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(common)
    return common.load_tool("Toolchains")


def run_build_step(step, folder):
    """A build step under the time limit. Over it the whole process tree ends (cmake, ninja, the compilers), not cmake alone."""
    import subprocess

    process = subprocess.Popen(
        step,
        cwd=folder,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
        errors="replace",
        start_new_session=os.name != "nt",
    )
    try:
        out, err = process.communicate(timeout=BUILD_TIMEOUT_SECONDS)
    except BaseException:  # also Ctrl-C, which does not reach a session of its own
        load_toolchains().kill_tree(process)
        raise
    return subprocess.CompletedProcess(step, process.returncode, out, err)


def build_engine():
    """Builds prismlab_lint (Release) with CMake; returns "" or why that failed. A missing doctest only drops lint_tests."""
    import shutil
    import subprocess

    cmake, folder = shutil.which("cmake"), os.path.join(ROOT, "Tools", "Lint")
    if cmake is None:
        return "cmake is not on PATH"
    print(f"lint: building prismlab_lint ({BUILD_PRESET}) ...", file=sys.stderr, flush=True)
    for extra in ([], ["-DPRISMLINT_BUILD_TESTS=OFF"]):
        for step in ([cmake, "--preset", BUILD_PRESET, *extra], [cmake, "--build", "--preset", BUILD_PRESET, "--target", "prismlab_lint"]):
            try:
                result = run_build_step(step, folder)
            except subprocess.TimeoutExpired:
                return f"building prismlab_lint took longer than {BUILD_TIMEOUT_SECONDS} s"
            if result.returncode != 0:
                break
        else:
            return ""
    return "building Tools/Lint failed:\n" + "\n".join((result.stdout + result.stderr).strip().splitlines()[-15:])


def find_engine():
    """(program, problem): PRISMLAB_LINT_EXE, else the Tools/bin copy when it is newer than its sources (built now when not)."""
    configured = os.environ.get(ENGINE_ENV)
    if configured:
        return (configured, "") if os.path.isfile(configured) else (None, f"{ENGINE_ENV}={configured} names no file")
    if os.path.isfile(ENGINE) and os.stat(ENGINE).st_mtime >= newest_source_time():
        return ENGINE, ""
    problem = build_engine()
    return (ENGINE, "") if not problem and os.path.isfile(ENGINE) else (None, problem or f"the build left no {ENGINE}")


def command(program, arguments):
    return [program, "--root", ROOT, "--protocol", str(ENGINE_PROTOCOL), *arguments]


def quote(argument):
    """One argument as the Windows command line the C runtime parses back (os.spawnv joins its arguments without quoting)."""
    if argument and not any(char in argument for char in ' \t"'):
        return argument
    text, backslashes = '"', 0
    for char in argument:
        if char == "\\":
            backslashes += 1
        elif char == '"':
            text, backslashes = text + "\\" * (2 * backslashes + 1) + '"', 0
        else:
            text, backslashes = text + "\\" * backslashes + char, 0
    return text + "\\" * (2 * backslashes) + '"'


def failed_rules(line):
    """The count of the engine's closing line `lint: PASS|FAIL (N failed rules)`, or None for any other line."""
    tail = " failed rules)"
    for prefix in ("lint: PASS (", "lint: FAIL ("):
        if line.startswith(prefix) and line.endswith(tail) and line[len(prefix) : -len(tail)].isdigit():
            return int(line[len(prefix) : -len(tail)])
    return None


def capture(arguments):
    """(exit code, stdout, stderr) of an engine run over this repository with its output captured; 2 when there is no engine."""
    import subprocess

    program, problem = find_engine()
    if program is None:
        return 2, "", f"lint: FAIL: {problem}\n"
    result = subprocess.run(
        command(program, arguments), capture_output=True, text=True, encoding="utf-8", errors="replace", timeout=BUILD_TIMEOUT_SECONDS
    )
    return result.returncode, result.stdout, result.stderr


def run_rules(only=None):
    """(failed rules, report) of a run over this repository for Tools/Check.py: the engine's report without its closing line."""
    code, out, err = capture(["--only", ",".join(only)] if only else [])
    lines = out.splitlines()
    failed = failed_rules(lines[-1]) if lines else None
    if failed is None:
        return 1, out + err + f"lint: FAIL: prismlab_lint exited {code} without its closing line\n"
    return failed, "".join(line + "\n" for line in lines[:-1])


def main(arguments):
    is_selftest = "--selftest" in arguments
    if is_selftest and arguments != ["--selftest"]:  # nothing else is run alongside it, so nothing else is silently dropped
        extra = " ".join(argument for argument in arguments if argument != "--selftest")
        print(f"lint: FAIL: --selftest takes no other option (got: {extra or '--selftest repeated'})", file=sys.stderr)
        return 2
    program, problem = find_engine()
    if program is None:
        print(f"lint: FAIL: {problem}", file=sys.stderr)
        return 2
    argv = command(program, ["--version"] if is_selftest else arguments)  # the engine speaks ENGINE_PROTOCOL or refuses
    if os.name != "nt" and not is_selftest:
        os.execv(program, argv)  # the engine's exit code is ours
    code = os.spawnv(os.P_WAIT, program, [quote(part) for part in argv] if os.name == "nt" else argv)
    if is_selftest:
        print("lint selftest: " + ("ok" if code == 0 else "failed"))
    return code


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
