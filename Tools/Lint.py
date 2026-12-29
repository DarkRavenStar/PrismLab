# Tools/Lint.py
"""Pass-through launcher of PrismLabLint, the C++ engine of the rules in Tools/LintRules.toml (see Docs/Lint/README.md).

Usage:
  python -IB Tools/Lint.py [PrismLabLint options]            # every option goes to the engine unchanged:
  python -IB Tools/Lint.py                                   # every enabled rule; exit 0 pass, 1 rule failed, 2 usage error
  python -IB Tools/Lint.py --only acronyms,nesting           # some rules (names and aliases of LintRules.toml)
  python -IB Tools/Lint.py --file Source/A.cpp | --staged    # some files only
  python -IB Tools/Lint.py --update-baseline | --init-baseline
  python -IB Tools/Lint.py --benchmark                       # per-phase timings and cache hits / misses of the run
  python -IB Tools/Lint.py --no-cache                        # a cold run: Tools/Bin/.lint_cache.bin is neither read nor written
  python -IB Tools/Lint.py --selftest                        # the engine starts and speaks this launcher's protocol

Options:
  --update-baseline, --init-baseline
      Baselines only shrink.
      --init-baseline creates a missing one.

The engine:
  It is Tools/Bin/PrismLabLint(.exe), where a Release build of Tools/Lint copies it (git-ignored).

  It is built here with CMake when it is missing or was built from other sources than those of this checkout.
      This is judged by Tools/ToolSources.py. The dates of the files do not matter.
      So the program of a release's tools archive is used as it is.

  PRISMLAB_LINT_EXE names another binary, which is never rebuilt.

Who calls it:
  Tools/Check.py imports this file for its lint step (run_rules).

Tests:
  - Tools/Lint/Tests/LintTests.cpp (LintTests) pins the rules' judgements.
  - Tools/Lint/Tests/CLITests.py runs the real programs.
"""

import os
import sys

sys.dont_write_bytecode = True  # only os and sys are imported up front: a run pays for the other modules only where it needs them
ROOT = os.path.dirname(os.path.dirname(os.path.realpath(__file__)))
ENGINE_PROTOCOL = 4  # PROTOCOL_VERSION of Tools/Lint/Src/Main.cpp: an older binary refuses to run
ENGINE_ENV = "PRISMLAB_LINT_EXE"
ENGINE = os.path.join(ROOT, "Tools", "Bin", "PrismLabLint.exe" if os.name == "nt" else "PrismLabLint")
LINT_FOLDER = os.path.join(ROOT, "Tools", "Lint")
BUILD_TIMEOUT_SECONDS = 1800


def load_tool_sources():
    """Tools/ToolSources.py, loaded by path: isolated mode keeps Tools/ off sys.path. Without Tools/ToolCommon.py, whose imports a
    pass-through run would pay for."""

    import importlib.util

    module = sys.modules.get("ToolSources")

    if module is None:
        spec = importlib.util.spec_from_file_location("ToolSources", os.path.join(ROOT, "Tools", "ToolSources.py"))
        module = sys.modules["ToolSources"] = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(module)

    return module


def load_toolchains():
    """Tools/Toolchains.py, loaded by path through Tools/ToolCommon.py: isolated mode keeps Tools/ off sys.path."""

    import importlib.util

    common = sys.modules.get("ToolCommon")

    if common is None:
        spec = importlib.util.spec_from_file_location("ToolCommon", os.path.join(ROOT, "Tools", "ToolCommon.py"))
        common = sys.modules["ToolCommon"] = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(common)

    return common.load_tool("Toolchains")


def build_preset(build):
    """The preset of Tools/Lint/CMakePresets.json for a ToolBuild of Tools/Toolchains.py."""

    return "msvc" if build.is_visual_studio else "gcc"


def built_engine(build):
    name = os.path.basename(ENGINE)

    return os.path.join(LINT_FOLDER, "Build", *(("MSVC", "Release", name) if build.is_visual_studio else ("GCC", name)))


def target_commands(build, target, are_tests_built):
    """The cmake commands that configure Tools/Lint with a ToolBuild and build one target, to run in Tools/Lint."""

    preset = build_preset(build)
    options = [] if build.is_visual_studio else load_toolchains().ninja_tool_options(build)
    options.append("-DPRISMLINT_BUILD_TESTS=" + ("ON" if are_tests_built else "OFF"))  # the cache of the folder keeps the last value

    return [["cmake", "--preset", preset, *options], ["cmake", "--build", "--preset", preset, "--target", target]]


def missing_compiler():
    """Why the engine cannot be built here, or "" when it can, or when one that fits is there already."""

    if os.environ.get(ENGINE_ENV) or load_tool_sources().is_tool_current(ENGINE, "PrismLabLint", ROOT):
        return ""

    return load_toolchains().find_tool_build()[2]


def build_engine():
    """Builds PrismLabLint (Release) with CMake; returns (program, "") or (None, why that failed)."""

    toolchains = load_toolchains()
    build, info, missing = toolchains.find_tool_build()

    if build is None:
        return None, "no compiler for PrismLabLint (" + missing + ")"

    print(f"lint: building PrismLabLint ({build.toolchain}) ...", file=sys.stderr, flush=True)

    for step in target_commands(build, "PrismLabLint", False):
        code, out = toolchains.invoke(build.toolchain, step, LINT_FOLDER, info, BUILD_TIMEOUT_SECONDS)

        if code != 0:
            return None, "building Tools/Lint failed:\n" + "\n".join(out.strip().splitlines()[-15:])

    return built_engine(build), ""


def find_engine():
    """(program, problem): PRISMLAB_LINT_EXE, else the Tools/Bin copy when it was built from these sources (built now when not)."""

    configured = os.environ.get(ENGINE_ENV)

    if configured:
        return (configured, "") if os.path.isfile(configured) else (None, f"{ENGINE_ENV}={configured} names no file")

    tool_sources = load_tool_sources()

    if tool_sources.is_tool_current(ENGINE, "PrismLabLint", ROOT):
        return ENGINE, ""

    built, problem = build_engine()

    if problem:
        return None, problem

    if tool_sources.is_tool_current(ENGINE, "PrismLabLint", ROOT):
        return ENGINE, ""

    # A build that finds its program up to date does not copy it again over another version unpacked into Tools/Bin.
    if tool_sources.is_tool_current(built, "PrismLabLint", ROOT):
        return (ENGINE if tool_sources.publish_tool(built, ENGINE) else built), ""

    return None, "the build left no PrismLabLint of these sources (did a source change meanwhile?)"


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
        return 1, out + err + f"lint: FAIL: PrismLabLint exited {code} without its closing line\n"

    return failed, "".join(line + "\n" for line in lines[:-1])


def main(arguments):
    is_selftest = "--selftest" in arguments

    if is_selftest and arguments != ["--selftest"]:  # it runs alone: another option would have no effect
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
