# Tools/Check.py
# One command: configure, build, test, smoke run and manifest check per compiler, plus clang-format; prints a matrix.
"""Usage:
  python -I Tools/Check.py --fast             while you work: one compiler, plus the format step
  python -I Tools/Check.py                    the default compiler
  python -I Tools/Check.py --compilers all    once before committing
  python -I Tools/Check.py --everything       every installed compiler, sanitizers, Android emulator, three benchmarks

Options:
  --compilers a,b
      The compilers to test (see "Compilers").

  --config Debug
      The build configuration.

  --skip step,...
      Leaves these steps out.

  --skip-missing
      Lists what is not installed under "Not tested" instead of failing.
      --everything does this too.

  --allow-missing a,b
      These compilers may be missing without a failure.

  --require gpu,dxc,extension
      A skip of these fails the run (see "Skipped tests").
      Default with --compilers all: all three, unless --skip-missing is given.
      "--require none" turns it off.

  --no-enforce-format
      A file with another format is a WARN instead of a FAIL.

  --clean-after
      Deletes a compiler's build folder when all its steps passed.

  --sanitizers
      Also runs Tools/Sanitize.py: ASan, UBSan and TSan on the stress and fuzz tests.
      Slow, so never a default. --everything turns it on.

  --tidy
      Also runs clang-tidy over Source/ with the checks in .clang-tidy.
      What it finds is a WARN, but a batch of files that clang-tidy crashes on fails. Never a default.

  --selftest
      Checks this script's own judgements. Starts nothing.

  --function-baseline
      Prints the rows of Tools/FunctionLengthBaseline.tsv for today's sources.
      "Tools/Lint.py --update-baseline" rewrites that file, and only ever shrinks it.

  -v, --verbose
      Also prints the full output of the steps that pass.

  --help
      Lists every option.

Compilers:
  The names are CMake presets (Tools/Toolchains.py).

  - Windows: window, msvc, clang-cl, clang, zig
  - Linux: linux-gcc, linux-clang
  - Android: android-arm64, android-x86_64
  - OpenHarmony/HarmonyOS: ohos-arm64 (short name: ohos), ohos-x86_64

  Default on Windows:
      window (MinGW GCC, Ninja and ccache, in Build/Window).
      With --fast: msvc.

  Default elsewhere:
      linux-gcc

  "all":
      Every preset except zig, which is rarely used. Run that one by name: --compilers zig.

  Not installed:
      A compiler that you ask for and that is missing fails the run. Its cell reads MISSING.

  Android and OpenHarmony/HarmonyOS:
      These only configure and build the native libraries.
      Configure first builds Tools/Metagen for this machine (Tools/Toolchains.py host-metagen).
      The smoke step checks that the material library holds the generated list of nodes.

Steps for each compiler:
  configure, build, test, smoke, manifest

Steps once per run:
  format
      Uses the clang-format that Tools/Toolchains.py finds.
      Fails when the formatter would change a file.
      Fails when it could check nothing: no clang-format, or no compiler for codeformat.
      With --no-enforce-format that is a SKIP.
      Fails when the formatter crashed on one batch of files, whatever the other batches returned.

  lint
      Runs the rules of Tools/LintRules.toml. "python -IB Tools/Lint.py" runs them alone.
      They look for:
      - banned containers and mutexes in the hot modules
      - functions over the line limit that grew, or that Tools/FunctionLengthBaseline.tsv does not list
      - a struct, class or union inside a function
      - control flow that is nested too deep
      - acronyms in title case in new names, like UiPanel (Tools/AcronymBaseline.tsv lists the old ones)
      - the patterns under [[regex_rules]]
      - more .cpp files with an anonymous namespace inside a named one than allowed (that number only goes down)
      The last one is only noted without a compiler for codeformat.
      The baselines may only shrink. A row that is too generous is a note.

  tools
      The unit tests of codeformat, and TestCLI.py.
      The unit tests of the VS Code extension, when Node is installed.

  spirv
      Runs spirv-val on the SPIR-V shaders of the built presets. SKIP without the Vulkan SDK.

  windows
      Fails when a build or a test opened a visible window on the desktop.
      The checks run in the background only (Tools/WindowWatch.py).
      "--skip windows" turns it off.

Skipped tests:
  A test that skips (exit code 77) is not a pass.
  Its cell reads PASS+nSKIP, and the names are listed.

  With --require gpu:
      A skipped GPU test on a Windows preset fails the step.
      The Linux presets in WSL and the Android presets may skip GPU tests.

  With --require dxc:
      The shader step fails without DXC.
      The spirv step fails without spirv-val, or when a built Windows preset holds no SPIR-V shaders.

  With --require extension:
      The tools step fails when the tests of the VS Code extension cannot run.
      They need node and npm, and node_modules in Tools/CodeFormat/VSCode.
      "npm ci --offline" fills that folder when the npm cache has the packages.

Limits:
  Time:
      Every step has a limit (STEP_TIMEOUT_SECONDS).
      A step that runs over is stopped with everything it started, and fails.

  Memory (Windows presets):
      No process of a test may commit more than 1 GB (Tools/TestMemoryCap.py).
      A test that commits more, or that Windows would not put under the limit, fails and is named.
      The test step also fails when a registered test runs without the limit.
      CMake before 3.29 ignores the setting. UNCAPPED_TESTS names the known exceptions.

  Crash dumps (Linux presets in WSL, and the sanitizers):
      The step fails when one of its programs leaves a dump in %TEMP%/wsl-crashes.
      The dump is named and deleted (Tools/WSLCrashDumps.py).

  Sample models:
      Checked again after a passing test step, when Deps.local.tsv has a gltf_samples row.
      Fails when the folder of that row is missing, or when the run did not import the samples.
      Without the row it is only noted.

Output:
  Build/CheckLogs/<compiler>-<step>.log    the log of every step
  Build/CheckLogs/Report.txt               the tables and texts from the end of the run

  A second table prints the seconds of every step.
  A failed step prints the last lines of its output.

Exit code:
  The number of failed steps.
"""

import argparse
import importlib.util
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
import time
from pathlib import Path

if sys.version_info < (3, 11):
    sys.exit("This script needs Python 3.11 or newer; it runs with " + sys.version.split()[0] + ".")

import tomllib

sys.dont_write_bytecode = True
ROOT = Path(__file__).resolve().parent.parent

# The tools share Tools/ToolCommon.py. Isolated mode (python -I) keeps this folder off sys.path, so it is loaded by path (the same
# five lines open every tool; tool_common.load_tool loads the others).
tool_common = sys.modules.get("ToolCommon")

if tool_common is None:
    _spec = importlib.util.spec_from_file_location("ToolCommon", Path(__file__).resolve().with_name("ToolCommon.py"))
    tool_common = sys.modules["ToolCommon"] = importlib.util.module_from_spec(_spec)
    _spec.loader.exec_module(tool_common)

TOOLCHAINS = tool_common.load_tool("Toolchains")
STEP_TIMEOUT_SECONDS = TOOLCHAINS.STEP_TIMEOUT_SECONDS
MEMORY_CAP_MB = tool_common.load_tool(
    "TestMemoryCap"
).DEFAULT_LIMIT_MB  # per-process commit cap of every test: a runaway test must not exhaust memory
# extra ctest arguments of the test step; --shuffle-tests SEED fills them with a seeded random order and a second run of each test
CTEST_EXTRA_ARGUMENTS = []
TEST_JOBS = max(1, min(os.cpu_count() or 1, 8))  # ctest -j; the GPU tests share the "gpu" RESOURCE_LOCK so they stay serial
# ctest --timeout: the default limit of a test with no TIMEOUT property of its own. The slowest test takes about a minute;
# without a limit, a test stuck on a dialog or a deadlock would block the whole run for hours.
TEST_TIMEOUT_SECONDS = 600
# Time limit of each step in seconds: a hung step (a deadlock, a dialog, a stuck compiler) would block the whole run for hours.
EXTRA_STEP_TIMEOUT_SECONDS = 1800  # format, lint, tools, spirv and the single commands inside them
ANDROID_TIMEOUT_SECONDS = 5400  # one command of Tools/Android.py: it builds the app first
# The sanitizer step runs configure, build and test of every preset in one script: its limit is the sum of theirs
# (Tools/Sanitize.py has the per-command limits).
SANITIZER_STEP_TIMEOUT_SECONDS = len(TOOLCHAINS.SANITIZER_PRESETS) * (1800 + 5400 + 3600)
MEMORY_CAP_LAUNCHER = ROOT / "Tools" / "TestMemoryCap.py"
CELL_WIDTH = 13  # fits PASS+12SKIP
REQUIRABLE = ("gpu", "dxc", "extension")
GPU_RESOURCE_LOCK = "gpu"  # the ctest RESOURCE_LOCK every GPU test carries
LOGS = ROOT / "Build" / "CheckLogs"
FORBIDDEN_NAME = re.compile(r"setup|install|update|patch|upgrade", re.IGNORECASE)
# The lint rules and the file set of the format step live in Tools/LintRules.toml (Tools/Format.py reads these three names). The
# lint rules run in PrismLabLint (Tools/Lint.py launches it and validates nothing here); only [format] and the function limit are read.
LINT = tool_common.load_tool("Lint")
RULES = tomllib.loads((ROOT / "Tools" / "LintRules.toml").read_text(encoding="utf-8"))
FORMAT_DIRS = tuple(RULES["format"]["dirs"])
FORMAT_SUFFIXES = tuple(RULES["format"]["suffixes"])
FORMAT_SKIPPED_FOLDERS = tuple(RULES["format"]["skip_folders"])
ANONYMOUS_NAMESPACE_LINE = "anonymous namespaces: "  # starts the line of PrismLabLint's report that report_lint shows
FORMAT_TOOL_FAILED = 2  # format_step code: the formatter could not be built (1 = files differ)
BUILD_STEPS = ("configure", "build", "test", "smoke", "manifest")
WINDOWS_PRESETS = TOOLCHAINS.WINDOWS_PRESETS
# presets that --compilers all leaves out (the preset stays; name it: --compilers zig)
ALL_EXCLUDED_PRESETS = ("zig",)

# Tools/Test*.py: the unittest files the tools step runs, and the test scripts that are not (they build or have their own selftest).
UNITTEST_FILES = (
    "TestAndroid.py",
    "TestOHOS.py",
    "TestToolSources.py",
    "TestTools.py",
)

OTHER_TEST_SCRIPTS = ("TestMatrix.py", "TestMemoryCap.py")

# The scripts and rules whose --selftest the lint step runs, in this order. A rule of CheckSource.py or CheckRepository.py checks
# the tree after its self-test, except links and names (the lint step runs those two on the tree itself) and test-trailer (the
# commit-msg hook runs it). What a rule holds: `python -I Tools/CheckSource.py --list`, and the same for the other two files.
LINT_SELFTESTS = (
    ("CheckSource.py", "--rule", "layers"),
    ("CheckSource.py", "--rule", "integration"),
    ("CheckSource.py", "--rule", "reflected"),
    ("CheckSource.py", "--rule", "comments"),
    ("IncludeOrder.py",),
    ("CheckRepository.py", "--rule", "links"),
    ("CheckRepository.py", "--rule", "names"),
    ("GenCompileCommands.py",),
    ("WindowWatch.py",),
    ("WSLCrashDumps.py",),
    ("Lint.py",),
    ("SceneScreenshots.py",),
    ("SymbolizeCrash.py",),
    ("PackageRelease.py",),
    ("../Source/Reflect/Bench/Measure.py",),
    ("CheckRepository.py", "--rule", "lint-caps"),  # the caps of LintRules.toml only shrink
    ("CheckBinaries.py", "--rule", "alignment"),
    ("CheckBinaries.py", "--rule", "dlls"),
    ("CheckRepository.py", "--rule", "notices"),
    ("CheckRepository.py", "--rule", "patches"),
    ("CheckRepository.py", "--rule", "test-trailer"),
    ("CheckSource.py", "--rule", "includes"),
    ("CheckSource.py", "--rule", "views"),
    ("CheckRepository.py", "--rule", "allocations"),  # the operator new budgets of the allocation tests only shrink
)

NO_MANIFEST = ("zig",)  # zig has no resource compiler, so its exes carry no manifest
ANDROID_PRESETS = TOOLCHAINS.CROSS_PRESETS  # cross builds: nothing to run here (Tools/Android.py run and render)
PRESET_ALIASES = {"ohos": "ohos-arm64"}
EVERY_PRESET = "every"  # --compilers of --everything: every preset, zig too
# --fast --skip-missing takes the first of these that is installed.
FAST_PRESETS = ("msvc", "window", "clang-cl", "clang", "zig") if os.name == "nt" else ("linux-gcc", "linux-clang")
REPORT = LOGS / "Report.txt"

# What Tools/Android.py needs to run the app on an emulator, by the names of its discover().
ANDROID_NEEDS = {
    "sdk": "the Android SDK",
    "ndk": "the NDK",
    "jdk": "a JDK 17 or 21",
    "adb": "the SDK platform tools",
    "emulator": "the SDK emulator",
    "avds": "an emulator image",
}

# `render` with this PC's GPU: the software GPU of the emulator gives native Vulkan no device.
ANDROID_COMMANDS = (("editor", ("run",)), ("renderer", ("render", "--gpu", "host")))

# The benchmarks of --everything (Docs/TESTING.md, "Benchmarks", has all of them): log name and command below Build/MSVC/Bin/Release.
SPEED_COMMANDS = (
    ("renderer", ("PrismLabRender", "--scene", "stress", "--bench", "--instances", "10000", "--frames", "200")),
    ("jobs", ("JobsBench",)),
    ("material", ("PrismLabMaterialBench",)),
)

EXIT_SKIPPED = 77  # a program that cannot run here, for example without a GPU
# Cross builds cannot run what they build; their smoke step reads the symbols of this library instead (CMAKE_NM of the build)
# and requires the generated registration of the node catalogue (metagen output of Source/Material/Nodes/MaterialNodes.meta).
GENERATED_CATALOGUE_LIBRARY = "libprismlab_material.a"
GENERATED_CATALOGUE_SYMBOL = "MetaRegisterFile_prismlab_material_MaterialNodes"
GLTF_SAMPLES_ROW = "gltf_samples"  # row in the untracked Deps.local.tsv: the Models folder of a glTF-Sample-Assets clone
GLTF_SAMPLES_ENV = "PRISMLAB_GLTF_SAMPLES"  # read by Source/Render/Tests/GLTFImportTests.cpp
GLTF_SAMPLES_SKIPPED = f"gltf samples: not exercised (no {GLTF_SAMPLES_ROW} row in Deps.local.tsv)"
GLTF_SAMPLES_TEST = "^prismlab_render_tests$"  # the ctest entry that holds the sample-model test
GLTF_SAMPLES_NOT_EXERCISED = "sample-model import not exercised"  # the line that test prints without the variable
GLTF_SAMPLES_PROOF = "Box/glTF-Binary/Box.glb: ok"  # the line it prints for the first model that imported

# Tests registered with a program that is no target and without ${CMAKE_TEST_LAUNCHER}, so they run without the memory cap: the
# natvis checks and the configure test of Source/Reflect.
UNCAPPED_TESTS = re.compile(
    r"^(engine_core_natvis|engine_jobs_natvis|prismlab_render_natvis"
    r"|engine_reflect_requires_metagen)$"
)


WINDOW_WATCH = tool_common.load_tool("WindowWatch")
WSL_DUMPS = tool_common.load_tool("WSLCrashDumps")
SKIP_NOTE = "SKIP (allowed): "  # starts the note of a preset that is not installed and may be absent
REPORTED_DUMPS = set()  # names of the dump files this run has reported as its own; the end-of-run sweep skips them
NOTED_DUMPS = set()  # names of other programs' dump files this run has listed once


def exe_name(preset, name):
    return name + (".exe" if preset in WINDOWS_PRESETS and os.name == "nt" else "")


def exe_dir(preset, config):
    return TOOLCHAINS.build_folder(preset) / "Bin" / config


def gltf_samples_row():
    """The gltf_samples folder as written in the machine config (Deps.local.tsv); "" without the row."""

    return tool_common.load_tool("Deps").local_references().get(GLTF_SAMPLES_ROW, "")


def gltf_samples_folder():
    """The sample models folder of that row, or None when the row is absent or the folder is missing."""

    folder = gltf_samples_row()

    return folder if folder and Path(folder).is_dir() else None


def judge_gltf_samples(row, has_folder, is_exercised):
    """(failure or "", note) of the sample-model check: without the row it is only noted; a row naming no folder, or a test run
    that did not import the samples, fails."""

    if not row:
        return "", GLTF_SAMPLES_SKIPPED

    if not has_folder:
        return f"the {GLTF_SAMPLES_ROW} row of Deps.local.tsv names a folder that does not exist: {row}", "gltf samples: NOT exercised"

    if not is_exercised:
        return f"the {GLTF_SAMPLES_ROW} row is set but {GLTF_SAMPLES_TEST} did not import the sample models", "gltf samples: NOT exercised"

    return "", "gltf samples: exercised"


def gltf_samples_check(preset, test_preset, info, samples):
    """Runs the render core tests verbosely once more to see whether the sample models were imported. Returns (failure, note)."""

    is_exercised = False

    if samples is not None:
        code, out = TOOLCHAINS.invoke(
            preset,
            with_samples(
                info, samples, ["ctest", "--preset", test_preset, "-R", GLTF_SAMPLES_TEST, "-V", "--timeout", str(TEST_TIMEOUT_SECONDS)]
            ),
            ROOT,
            info,
            EXTRA_STEP_TIMEOUT_SECONDS,
        )

        is_exercised = code == 0 and GLTF_SAMPLES_PROOF in out and GLTF_SAMPLES_NOT_EXERCISED not in out

    return judge_gltf_samples(gltf_samples_row(), samples is not None, is_exercised)


def with_samples(info, samples, args):
    """Adds the sample folder to a command: Windows-native presets inherit the process environment, WSL ones need it spelled out."""

    if samples is None or not info["wsl"]:
        return args

    return ["env", f"{GLTF_SAMPLES_ENV}={TOOLCHAINS.wsl_path(samples)}", *args]


def memory_cap_report(preset):
    return LOGS / f"memory-cap-{preset}.txt"


def memory_cap_init_cache(preset):
    """Writes a CMake initial-cache file that makes every test target run through the memory-cap launcher; returns its path.
    A file, not -D on the command line: the list holds paths with spaces and passes through cmd.exe and VSDev.cmd."""

    LOGS.mkdir(parents=True, exist_ok=True)

    launcher = ";".join(
        [
            Path(sys.executable).as_posix(),
            "-I",
            MEMORY_CAP_LAUNCHER.as_posix(),
            "--limit-mb",
            str(MEMORY_CAP_MB),
            "--report",
            memory_cap_report(preset).as_posix(),
            "--",
        ]
    )

    path = LOGS / f"memory-cap-{preset}.cmake"
    path.write_text(f'set(CMAKE_TEST_LAUNCHER "{launcher}" CACHE STRING "memory cap launcher (Tools/Check.py)" FORCE)\n', encoding="utf-8")

    return path


SKIPPED_LINE = re.compile(r"^\s*\d+\s*-\s*(\S+)\s*\((?:Skipped|Not Run)\)", re.MULTILINE)


def skipped_tests(ctest_output):
    """Names of the tests ctest lists under 'The following tests did not run' (exit code 77 = SKIP_RETURN_CODE counts as skipped)."""

    return SKIPPED_LINE.findall(ctest_output)


def registered_tests(preset, info, test_preset=None):
    """The tests of a build folder as ctest --show-only=json-v1 describes them; None when the list cannot be read."""

    code, out = TOOLCHAINS.invoke(
        preset, ["ctest", "--preset", test_preset or preset, "--show-only=json-v1"], ROOT, info, EXTRA_STEP_TIMEOUT_SECONDS
    )
    start = out.find("{")

    if code != 0 or start < 0:
        return None

    try:
        return json.loads(out[start:]).get("tests", [])
    except json.JSONDecodeError:
        return None


def uncapped_tests(tests):
    """Names of the tests whose command does not hold the memory-cap launcher, less UNCAPPED_TESTS. A test without a command (one
    that is not built for this configuration) cannot run and is left out."""

    return [
        test["name"]
        for test in tests
        if test.get("command")
        and not any(part.endswith(MEMORY_CAP_LAUNCHER.name) for part in test["command"])
        and not UNCAPPED_TESTS.match(test["name"])
    ]


def judge_cap_coverage(preset, tests):
    """The failure text of a test step whose tests do not all run under the memory cap, or "" when they do."""

    if tests is None:
        return f"--- {preset} test: the test list could not be read, so the memory cap of the tests is not confirmed"

    names = uncapped_tests(tests)

    if not names:
        return ""

    return (
        f"--- {preset} test: {len(names)} test(s) ran without the memory cap (it needs CMake 3.29 or newer, and "
        "${CMAKE_TEST_LAUNCHER} in front of a command that is no target): " + ", ".join(names[:12]) + (" ..." if len(names) > 12 else "")
    )


def gpu_test_names(preset, info):
    """Names of the tests that hold the gpu RESOURCE_LOCK (ctest --show-only=json-v1); None when the list cannot be read (the
    caller must not read that as "no GPU tests", which would switch --require gpu off)."""

    tests = registered_tests(preset, info)

    if tests is None:
        return None

    names = set()

    for test in tests:
        for prop in test.get("properties", []):
            if prop.get("name") == "RESOURCE_LOCK" and GPU_RESOURCE_LOCK in prop.get("value", []):
                names.add(test["name"])

    return names


def gpu_skip_reason(is_dxc_found):
    """Why GPU tests skip on this machine, in one sentence: no DXC (the shader step was skipped, so there are no blobs), else a missing
    adapter or blobs. The first one is the usual cause on a fresh clone, so it is named instead of left to a guess."""

    if not is_dxc_found:
        return (
            "DXC (Vulkan SDK) was not found, so the shaders were not compiled and the GPU tests had nothing to run"
            " (install the Vulkan SDK or set PRISMLAB_DXC, see Docs/BUILDING.md)"
        )

    return "no suitable GPU adapter, or the shader blobs are missing from the build folder"


def test_step_result(preset, info, out, code, require):
    """Judges a finished ctest run. Returns (code, cell, text): skips make the cell PASS+nSKIP, a required capability that
    skipped fails, and a test that went over the memory cap fails and is named. Text lines starting with '---' are failures."""

    skipped = skipped_tests(out)
    report = memory_cap_report(preset)
    capped = report.read_text(encoding="utf-8").strip().splitlines() if report.exists() else []
    text = []

    if capped:
        code = code or 1
        text.append(f"--- {preset} test: memory cap ({MEMORY_CAP_MB} MB commit per process) exceeded or not applied:\n" + "\n".join(capped))

    cell = "PASS" if code == 0 else "FAIL"

    if skipped:
        is_gpu_required = "gpu" in require and preset in WINDOWS_PRESETS
        gpu_names = gpu_test_names(preset, info)

        if gpu_names is None:
            gpu_names = set()

            if is_gpu_required:
                code, cell = code or 1, "FAIL"
                text.append(f"--- {preset} test: --require gpu, but the list of GPU tests could not be read (ctest --show-only=json-v1)")

        gpu = [name for name in skipped if name in gpu_names]
        cell = f"PASS+{len(skipped)}SKIP" if code == 0 else cell
        text.append(
            f"{preset} test: {len(skipped)} skipped ({len(gpu)} gpu): " + ", ".join(skipped[:12]) + (" ..." if len(skipped) > 12 else "")
        )

        if gpu:
            has_dxc = tool_common.load_tool("CompileShaders").find_dxc(None) is not None
            text.append(f"{preset} test: {len(gpu)} GPU test(s) skipped: {gpu_skip_reason(has_dxc)}")

        if gpu and is_gpu_required:
            code, cell = code or 1, "FAIL"

            text.append(
                f"--- {preset} test: --require gpu, but {len(gpu)} GPU test(s) skipped (no adapter, no DXC or no shaders): "
                + ", ".join(gpu[:12])
            )

    return code, cell, "\n".join(text)


def judge_wsl_dumps(seen, build_folders, code, label):
    """(code, texts) after a step that ran programs of `build_folders` under WSL: wsl_crash_dumps.judge_step on the files of
    the dump folder that are not in `seen`. The judged names are added to `seen`, so a later step of the same preset judges
    only what appeared since. The texts that start with '---' are failures, the others notes."""

    prefixes = tuple(WSL_DUMPS.program_prefix(TOOLCHAINS.wsl_path(build)) for build in build_folders)
    code, failure, note = WSL_DUMPS.judge_step(WSL_DUMPS.dump_folder(), seen, prefixes, code, label, REPORTED_DUMPS, NOTED_DUMPS)

    return code, [text for text in (failure, note) if text]


def late_dumps_step(before_run, presets):
    """(code, output) at the end of a run: the dumps of the run's own programs that are still there, written after the step
    that crashed had been judged, and a note on other programs' files that no step has listed. A dump a step already
    reported (one that could not be deleted) and a file a step already listed are not named again."""

    folders = [TOOLCHAINS.build_folder(preset) for preset in presets]
    code, texts = judge_wsl_dumps(set(before_run) | REPORTED_DUMPS, folders, 0, "late dumps")

    return code, "\n".join(texts)


def build_preset(preset, config):
    """The build and test preset that serves `config`: msvc has a Release pair (msvc-release); the other presets build and test their
    own configuration only, and check_config rejects a --config they cannot serve instead of building one and testing another."""

    return "msvc-release" if (preset == "msvc" and config == "Release") else preset


def config_problem(preset, config):
    """None when the preset can serve --config, else why not."""

    if config == "Debug" or (preset == "msvc" and config == "Release"):
        return None

    return f"{preset} has no {config} build and test preset (only Debug, and Release for msvc): leave out --config"


def free_gigabytes():
    """Free space of the disk that holds the tree: the build folders grow on it, and the step logs record what each one took."""

    return shutil.disk_usage(ROOT).free / 1024**3


def write_log(preset, step, text):
    LOGS.mkdir(parents=True, exist_ok=True)
    (LOGS / f"{preset}-{step}.log").write_text(text, encoding="utf-8")


def manifest_problems(preset, config):
    exes = sorted(exe_dir(preset, config).glob("*.exe"))

    if not exes:
        return 1, "no executables found"

    problems = []

    for exe in exes:
        data = exe.read_bytes()

        if b"asInvoker" not in data:
            problems.append(f"{exe.name}: no asInvoker manifest")

        if b"requireAdministrator" in data or b"highestAvailable" in data:
            problems.append(f"{exe.name}: requests elevation")

        if FORBIDDEN_NAME.search(exe.stem):
            problems.append(f"{exe.name}: name triggers installer detection")

    return (1 if problems else 0), "\n".join(problems) or f"{len(exes)} executables ok"


def generated_catalogue_check(preset):
    """Smoke step of a cross build: the material library must define the generated node catalogue registration. Returns
    (code, text). The symbol reader is the one the build itself uses (CMAKE_NM from its CMakeCache.txt: the NDK's llvm-nm)."""

    build = TOOLCHAINS.build_folder(preset)
    cache = build / "CMakeCache.txt"
    nm = None

    if cache.exists():
        match = re.search(r"^CMAKE_NM:FILEPATH=(.+)$", cache.read_text(encoding="utf-8", errors="replace"), re.MULTILINE)
        nm = match.group(1).strip() if match else None

    if not nm or not Path(nm).exists():
        return 1, f"no symbol reader: CMAKE_NM missing from {cache}"

    libraries = sorted(build.rglob(GENERATED_CATALOGUE_LIBRARY))

    if not libraries:
        return 1, f"{GENERATED_CATALOGUE_LIBRARY} not found under {build}"

    result = run_limited([nm, "--defined-only", str(libraries[0])], cwd=ROOT)
    defined = [line for line in result.stdout.splitlines() if GENERATED_CATALOGUE_SYMBOL in line]

    if result.returncode != 0 or not defined:
        return 1, f"{libraries[0].name}: {GENERATED_CATALOGUE_SYMBOL} is not defined (nm exit {result.returncode})\n{result.stderr}"

    return 0, f"generated catalogue in {libraries[0].relative_to(ROOT).as_posix()}: {defined[0].strip()}"


def reconfigure_stale_cache(preset, info, arguments, out):
    """After a successful configure of an MSVC-family preset: when CMakeCache.txt names a linker, librarian or compiler of another
    Visual Studio than the pinned one, deletes the preset's build folder and configures once more (logged in the step output), so a
    stale cache can never link objects of one MSVC with the linker of another (LNK1107). Returns
    (exit code, output, note with the MSVC version used)."""

    foreign, version = TOOLCHAINS.stale_cache_report(preset)

    if foreign:
        listing = "; ".join(f"{name}={path}" for name, path in foreign.items())
        out += f"\n--- {preset}: the cache names tools outside the pinned Visual Studio ({listing}); deleting Build/{TOOLCHAINS.PRESET_FOLDERS[preset]} and configuring again\n"
        TOOLCHAINS.remove_build_folder(preset)
        code, again = TOOLCHAINS.invoke(preset, arguments, ROOT, info, STEP_TIMEOUT_SECONDS["configure"])
        out += again

        if code != 0:
            return code, out, ""

        foreign, version = TOOLCHAINS.stale_cache_report(preset)

        if foreign:
            listing = "; ".join(f"{name}={path}" for name, path in foreign.items())

            return (
                1,
                out
                + f"\n--- {preset}: tools outside the pinned Visual Studio remain after a clean configure ({listing}); see Build/VSInstall.txt\n",
                "",
            )

    return 0, out, f"MSVC {version}" if version else ""


def is_folder_done(cells):
    """Whether --clean-after may delete the folder of a preset: this run built it, and no step failed. A preset that did not run
    (toolchain missing, steps left out) keeps the folder of an earlier run."""

    return cells["build"] == "PASS" and "FAIL" not in cells.values()


def check_compiler(preset, config, skip, verbose, samples=None, require=(), allow_missing=()):
    """Returns (cells {step: PASS|FAIL|SKIP|n/a}, seconds, failure output text, note, step seconds {step: s})."""

    cells = {step: "SKIP" for step in BUILD_STEPS}
    info = TOOLCHAINS.resolve(preset)

    if not info["found"]:
        # A requested toolchain that is absent is a failure unless the run allows it.
        if preset in allow_missing:
            return cells, 0.0, "", SKIP_NOTE + info["detail"], {}

        cells = {step: "MISSING" for step in BUILD_STEPS}

        return (
            cells,
            0.0,
            f"--- {preset}: toolchain missing: {info['detail']} (--allow-missing {preset} to skip it)",
            f"MISSING: {info['detail']}",
            {},
        )

    start = time.time()
    failures = []
    broken = False  # an earlier step failed: later ones cannot run
    step_seconds = {}
    wsl = bool(info["wsl"])
    note = ""
    toolchain_note = ""  # the MSVC version the configured folder uses (reconfigure_stale_cache)
    test_cell = "PASS"
    extra_text = []  # the skipped-test note (not a failure) and failure blocks the test judgement added (start with '---')
    # WSL dump files that were there before this preset ran a program, plus those a step has judged since.
    seen_dumps = WSL_DUMPS.list_dumps(WSL_DUMPS.dump_folder()) if wsl else set()

    for step in BUILD_STEPS:
        if step in skip:
            continue

        if broken:
            continue

        code, out = None, ""
        log_only = []  # texts that go into the step's log and are printed through extra_text, so not in the failure tail
        step_start = time.time()
        free_before = free_gigabytes()

        if step == "configure":
            arguments = ["cmake", "--preset", preset]

            if preset in WINDOWS_PRESETS and os.name == "nt":
                memory_cap_report(preset).unlink(missing_ok=True)
                arguments += ["-C", memory_cap_init_cache(preset).as_posix()]

            if "dxc" in require and preset in WINDOWS_PRESETS:
                arguments.append("-DPRISMLAB_REQUIRE_DXC=ON")

            # Cross builds: metagen for this machine first, passed to the preset through the environment (Toolchains.py).
            is_ready, host_log = TOOLCHAINS.cross_environment(preset, info)

            if is_ready:
                code, out = TOOLCHAINS.invoke(preset, arguments, ROOT, info, STEP_TIMEOUT_SECONDS[step])
                out = host_log + "\n" + out if host_log else out

                if code == 0:
                    code, out, toolchain_note = reconfigure_stale_cache(preset, info, arguments, out)
            else:
                code, out = 1, host_log
        elif step == "build":
            code, out = TOOLCHAINS.invoke(
                preset, ["cmake", "--build", "--preset", build_preset(preset, config)], ROOT, info, STEP_TIMEOUT_SECONDS[step]
            )
        elif step == "smoke" and preset in ANDROID_PRESETS:
            code, out = generated_catalogue_check(preset)
        elif step in ("test", "manifest") and preset in ANDROID_PRESETS:
            cells[step] = "n/a"
            continue
        elif step == "test":
            # --no-tests=error: ctest exits 0 when nothing is registered (a stale cache with the tests off would read PASS).
            code, out = TOOLCHAINS.invoke(
                preset,
                with_samples(
                    info,
                    samples,
                    [
                        "ctest",
                        "--preset",
                        build_preset(preset, config),
                        "-j",
                        str(TEST_JOBS),
                        "--timeout",
                        str(TEST_TIMEOUT_SECONDS),
                        "--no-tests=error",
                        *CTEST_EXTRA_ARGUMENTS,
                    ],
                ),
                ROOT,
                info,
                STEP_TIMEOUT_SECONDS[step],
            )  # CTEST_EXTRA_ARGUMENTS

            code, test_cell, test_text = test_step_result(preset, info, out, code, require)

            if test_text:
                extra_text.append(test_text)

            if preset in WINDOWS_PRESETS and os.name == "nt":
                cap_text = judge_cap_coverage(preset, registered_tests(preset, info, build_preset(preset, config)))

                if cap_text:
                    code, test_cell = code or 1, "FAIL"
                    extra_text.append(cap_text)

            if code == 0 and preset not in ANDROID_PRESETS:
                failure, note = gltf_samples_check(preset, build_preset(preset, config), info, samples)

                if failure:
                    code, test_cell = 1, "FAIL"
                    extra_text.append(f"--- {preset} test: {failure}")

            if wsl:
                code, dump_texts = judge_wsl_dumps(seen_dumps, [TOOLCHAINS.build_folder(preset)], code, f"{preset} test")
                extra_text.extend(dump_texts)  # a failure block prints whole, however many dumps it lists
                log_only = dump_texts
        elif step == "smoke":
            exe = exe_dir(preset, config) / exe_name(preset, "PrismLabEditor")
            target = "./" + exe.relative_to(ROOT).as_posix() if wsl or os.name != "nt" else str(exe)

            if not exe.exists():
                code, out = 1, f"{exe} was not built (stale build folder with the apps off? delete it and run again)"
            else:
                code, out = TOOLCHAINS.invoke(preset, [target, "--smoke"], ROOT, info, STEP_TIMEOUT_SECONDS[step])

            if code == 0 and "smoke ok: 3 frames" not in out:
                code = 1

            if wsl:
                code, dump_texts = judge_wsl_dumps(seen_dumps, [TOOLCHAINS.build_folder(preset)], code, f"{preset} smoke")
                extra_text.extend(text for text in dump_texts if not text.startswith("---"))
                out = "\n".join([out, *dump_texts])
        elif step == "manifest":
            if wsl or os.name != "nt" or preset in NO_MANIFEST:
                cells[step] = "n/a"
                continue

            code, out = manifest_problems(preset, config)

        step_seconds[step] = time.time() - step_start
        disk_line = f"disk: {free_before:.1f} GB free before, {free_gigabytes():.1f} GB after"
        write_log(preset, step, "\n".join([out, *log_only, disk_line]))
        cells[step] = (test_cell if step == "test" else "PASS") if code == 0 else "FAIL"

        if step == "test" and code != 0:
            failures.extend(t for t in extra_text if t.startswith("---"))

        if code != 0:
            failures.append(
                f"--- {preset} {step} (last 25 lines; full log Build/CheckLogs/{preset}-{step}.log)\n"
                + "\n".join(out.strip().splitlines()[-25:])
            )

            broken = step in ("configure", "build")
        elif verbose:
            print(out)

    note = "; ".join(part for part in (toolchain_note, note) if part)

    return cells, time.time() - start, "\n".join(failures + [t for t in extra_text if not t.startswith("---")]), note, step_seconds


CODEFORMAT_FOLDER = (
    ROOT / "Tools" / "CodeFormat" / "Formatter"
)  # the formatter inside Tools/CodeFormat (that folder also holds the VS Code extension)
CODEFORMAT_EXTENSION = ROOT / "Tools" / "CodeFormat" / "VSCode"  # the formatter's VS Code extension, in the same folder
CODEFORMAT_CLI_TEST = (
    CODEFORMAT_FOLDER / "Tests" / "TestCLI.py"
)  # the folder is "Tests": a lowercase spelling fails on a case-sensitive file system
CODEFORMAT_VISUAL_STUDIO_BUILD = "msvc"
CODEFORMAT_NINJA_BUILD = "ninja"

# The two ways to build the formatter; find_tool_build() of Tools/Toolchains.py says which one, and with which compiler.
# "folder" and "program" are below CODEFORMAT_FOLDER/Build; "configure" and "build" are cmake arguments. The Ninja build uses
# the formatter's own "window" preset in a folder of its own, so the IDE database in Build/Window stays.
CODEFORMAT_BUILDS = {
    CODEFORMAT_VISUAL_STUDIO_BUILD: {
        "folder": "MSVC",
        "program": "MSVC/Release/CodeFormat.exe",
        "configure": ["--preset", "msvc"],
        "build": ["--build", "--preset", "msvc", "--config", "Release"],
    },
    CODEFORMAT_NINJA_BUILD: {
        "folder": "GateGCC",
        "program": "GateGCC/CodeFormat" + (".exe" if os.name == "nt" else ""),
        "configure": ["--preset", "window", "-B", "Build/GateGCC", "-DCMAKE_BUILD_TYPE=Release"],
        "build": ["--build", "Build/GateGCC"],
    },
}


CODEFORMAT_BIN_PRESET = "bin"  # pseudo preset: the copy in Tools/Bin, taken when it fits the checkout
CODEFORMAT_BIN = ROOT / "Tools" / "Bin" / ("CodeFormat.exe" if os.name == "nt" else "CodeFormat")


def codeformat_program(preset):
    if preset == CODEFORMAT_BIN_PRESET:
        return CODEFORMAT_BIN

    return CODEFORMAT_FOLDER / "Build" / CODEFORMAT_BUILDS[preset]["program"]


def codeformat_sources():
    """The files the programs of a codeformat build folder are built from, the tests' too: a program older than any of them is
    stale. Tools/Common holds headers and a library the formatter is built from."""

    return [
        *CODEFORMAT_FOLDER.glob("Src/*"),
        *CODEFORMAT_FOLDER.glob("Tests/*.cpp"),
        CODEFORMAT_FOLDER / "CMakeLists.txt",
        *(ROOT / "Tools" / "Common").glob("*"),
    ]


def ensure_codeformat(is_for_tests=False):
    """Use the shared formatter build driver."""

    return tool_common.load_tool("Format").ensure_codeformat(globals(), is_for_tests)


COMMAND_LINE_LIMIT = 24000  # characters of file names per formatter run: Windows refuses a command line over 32767
SIGNAL_EXIT_BASE = 128  # a shell reports a program killed by signal N as 128 + N; subprocess reports it as -N


def worse_exit_code(first, second):
    """The worse of two tool exit codes: a crash or any failure other than 1 (files differ, findings) beats 1, which beats 0.
    A negative code (killed by a signal, POSIX) counts as 128 + the signal."""

    codes = [code if code >= 0 else SIGNAL_EXIT_BASE - code for code in (first, second)]

    return max(codes, key=lambda code: (code not in (0, 1), code))


def run_in_batches(tool_arguments, files):
    """Runs the formatter over `files` in batches whose command line stays under the OS limit (the gate covers Source/ and the
    tools, which is too many paths for one command on Windows). Returns (worst exit code, stdout, stderr)."""

    code, out, err, batch, size = 0, "", "", [], 0

    for path in files + [None]:
        if path is None or size + len(path) + 1 > COMMAND_LINE_LIMIT:
            if batch:
                result = run_limited([*tool_arguments, *batch], cwd=ROOT)
                code = worse_exit_code(code, result.returncode)
                out += result.stdout
                err += result.stderr

            batch, size = [], 0

        if path is not None:
            batch.append(path)
            size += len(path) + 1

    return code, out, err


CLANG_FORMAT_MAJOR = 19  # the version that wrote the tree; another one breaks lines in other places
CLANG_FORMAT_VERSION = re.compile(r"version (\d+)\.")


def judge_clang_format(path, version_text, skip_missing):
    """(clang-format or None, why it is None). With --skip-missing a clang-format of another major version counts as not installed;
    without it the step runs and shows what differs."""

    if path is None:
        return None, "clang-format not found"

    version = CLANG_FORMAT_VERSION.search(version_text)

    if skip_missing and (version is None or int(version.group(1)) != CLANG_FORMAT_MAJOR):
        return None, f"clang-format {CLANG_FORMAT_MAJOR} not found; {path} is {version_text.strip() or 'of an unknown version'}"

    return path, ""


def find_clang_format(skip_missing):
    path = TOOLCHAINS.find_clang_format()

    return judge_clang_format(path, run_limited([str(path), "--version"]).stdout if path else "", skip_missing)


def format_step(use_codeformat=True, skip_missing=False):
    if not (ROOT / ".clang-format").exists():
        return FORMAT_TOOL_FAILED, "no .clang-format"

    files = [
        str(p)
        for d in FORMAT_DIRS
        if (ROOT / d).is_dir()
        for p in (ROOT / d).rglob("*")
        if p.suffix in FORMAT_SUFFIXES
        and not tool_common.load_tool("Format").is_in_skipped_folder(p.relative_to(ROOT).parts[:-1], FORMAT_SKIPPED_FOLDERS)
    ]

    if not files:  # a renamed folder or a wrong FORMAT_DIRS would otherwise pass with nothing checked
        return FORMAT_TOOL_FAILED, f"no files to format under {', '.join(FORMAT_DIRS)}: the gate checked nothing"

    clang_format, no_clang_format = find_clang_format(skip_missing)

    if use_codeformat:
        # clang-format, then codeformat (long call layout: '(' on its own line). clang-format alone would flag files in that form.
        state, detail, preset = ensure_codeformat()

        if state != "ok":
            return (None if state == "skip" else FORMAT_TOOL_FAILED), detail

        # A PC with Visual Studio is expected to have clang-format; one without may not.
        if not clang_format:
            is_failure = preset == CODEFORMAT_VISUAL_STUDIO_BUILD and not skip_missing

            return (FORMAT_TOOL_FAILED if is_failure else None), no_clang_format + " (codeformat runs it)"

        code, out, err = run_in_batches([str(codeformat_program(preset)), "--check", f"--clang-format={clang_format}"], files)
        listed = out.strip()

        return code, (
            f"{len(listed.splitlines())} of {len(files)} files need formatting (run codeformat -i --clang-format <file>):\n" + listed
            if code == 1
            else listed + err
        )

    if not clang_format:
        return None, no_clang_format

    code, out, err = run_in_batches([str(clang_format), "--dry-run", "--Werror"], files)

    return code, out + err


def run_limited(command, cwd=None, timeout=EXTRA_STEP_TIMEOUT_SECONDS):
    """Runs a command with a time limit and captured text; a run over the limit kills the whole process tree (cmake, ninja, the
    compilers and tests it started, not just the direct child) and returns code 124 saying so."""

    process = subprocess.Popen(
        command,
        cwd=cwd,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
        encoding="utf-8",
        errors="replace",
        start_new_session=os.name != "nt",
    )  # a process group kill_tree can end

    try:
        out, err = process.communicate(timeout=timeout)
    except subprocess.TimeoutExpired:
        TOOLCHAINS.kill_tree(process)

        try:
            out, err = process.communicate(timeout=30)
        except subprocess.TimeoutExpired:
            out, err = "", ""

        return subprocess.CompletedProcess(
            command,
            TOOLCHAINS.EXIT_TIMEOUT,
            stdout=out or "",
            stderr=(err or "") + f"TIMEOUT: killed after {timeout} s ({' '.join(command[:3])} ...)\n",
        )
    except BaseException:  # Ctrl-C does not reach a session of its own: end the tree before passing the exception on
        TOOLCHAINS.kill_tree(process)
        raise

    return subprocess.CompletedProcess(command, process.returncode, stdout=out, stderr=err)


LINT_FOLDER = ROOT / "Tools" / "Lint"  # a CMake project of its own (presets msvc, clang-cl, gcc): ctest of the main build does not reach it
DOCTEST_MISSING = "doctest not found"  # the line Tools/Lint/CMakeLists.txt prints when ThirdParty/doctest is not checked out


def lint_tests_commands(build):
    """The commands that build and run LintTests (Tools/Lint/Tests/LintTests.cpp) with a ToolBuild of Tools/Toolchains.py, in order,
    to run inside Tools/Lint: configure, build the LintTests target, run it."""

    return [
        *LINT.target_commands(build, "LintTests", True),
        [
            "ctest",
            "--preset",
            LINT.build_preset(build),
            "--timeout",
            str(TEST_TIMEOUT_SECONDS),
            "--output-on-failure",
            "--no-tests=error",
        ],
    ]


def lint_tests_step(found, invoke=TOOLCHAINS.invoke):
    """Builds and runs LintTests, which pin the judgements of every lint rule and which no other step builds (Tools/Lint.py builds
    only PrismLabLint). `found` is the result of find_tool_build(). Returns (code, output, skipped): skipped is the reason when it
    could not run (no compiler, no cmake, or no doctest to build it with), else "". A failed configure of another kind, a failed
    build and a failed test are failures."""

    build, info, missing = found

    if build is None:
        return 0, "", f"LintTests ({missing})"

    output = ""

    for number, command in enumerate(lint_tests_commands(build)):
        code, out = invoke(build.toolchain, command, LINT_FOLDER, info, EXTRA_STEP_TIMEOUT_SECONDS)
        output += out

        if code != 0:
            if number == 0 and DOCTEST_MISSING in output:  # the configure step: the same case Tools/Lint.py drops the tests for
                return 0, "", "LintTests (doctest is not checked out)"

            return 1, output, ""

    return 0, output, ""


def tools_step(require=(), skip_missing=False):
    """Runs the tests of the tools in this repository that the test step does not reach.

    What runs:
      - the golden tests of codeformat and TestCLI.py, with the codeformat that ensure_codeformat built
      - LintTests (Tools/Lint)
      - Tools/Style/TestGolden.py
      - the selftest of Tools/Toolchains.py, and the one of this script
      - the unit tests of the VS Code extension, when Node and the extension's packages are installed

    MetagenTests are not here: they run in the test step.

    What is missing:
      - Without codeformat, the parts that do not need it still run.
      - With "extension" in `require`, the step fails when the extension's tests cannot run.

    Returns (code, output).
    The first line of the output says which parts ran, and which were skipped and why. partial_status reads that line.
    """

    state, detail, preset = ensure_codeformat(is_for_tests=True)

    if state == "fail":
        return 1, detail

    output, code, ran, skipped = "", 0, [], []
    tool_build = TOOLCHAINS.find_tool_build()
    clang_format, no_clang_format = find_clang_format(skip_missing)
    is_clang_format_skipped = clang_format is None and skip_missing

    if state == "ok":
        formatter = CODEFORMAT_FOLDER
        build_folder = formatter / "Build" / CODEFORMAT_BUILDS[preset]["folder"] if preset in CODEFORMAT_BUILDS else None

        if build_folder is None or not build_folder.is_dir():
            skipped.append("codeformat ctest (no build folder, only the Tools/Bin copy)")
        elif tool_build[0] is None:
            skipped.append(f"codeformat ctest ({tool_build[2]})")
        else:
            command = ["ctest", "--test-dir", str(build_folder), "-C", "Release", "--timeout", str(TEST_TIMEOUT_SECONDS)]
            command += ["--output-on-failure", "--no-tests=error"]
            test_code, out = TOOLCHAINS.invoke(tool_build[0].toolchain, command, ROOT, tool_build[1], EXTRA_STEP_TIMEOUT_SECONDS)
            output += out
            code += test_code != 0
            ran.append("codeformat tests")

        if is_clang_format_skipped:
            skipped.append(f"codeformat TestCLI.py ({no_clang_format})")
        else:
            # An empty folder outside the repository as the working directory: codeformat reads the nearest .codeformat at or above
            # it, and these tests expect the default passes, not this repository's settings.
            with tempfile.TemporaryDirectory() as empty_folder:
                result = run_limited([sys.executable, "-I", str(CODEFORMAT_CLI_TEST), str(codeformat_program(preset))], cwd=empty_folder)

            output += result.stdout + result.stderr
            code += result.returncode != 0
            ran.append("codeformat TestCLI.py")
    else:
        skipped.append(f"codeformat tests and TestCLI.py ({detail})")

    golden = ROOT / "Tools" / "Style" / "TestGolden.py"

    # TestGolden.py needs clang-format, not codeformat. A host that can build codeformat must have it too.
    if golden.exists() and clang_format is None and (state != "ok" or skip_missing):
        skipped.append(f"style TestGolden.py ({no_clang_format})")
    elif golden.exists():
        result = run_limited([sys.executable, "-I", str(golden)], cwd=ROOT)
        output += result.stdout + result.stderr
        code += result.returncode != 0
        ran.append("style TestGolden.py")

    node = shutil.which("node")
    npm = shutil.which("npm")
    no_extension_tests = ""  # why they cannot run

    if not CODEFORMAT_EXTENSION.is_dir():
        pass  # VS Code extension is not bundled in this checkout
    elif not node or not npm:
        no_extension_tests = "node or npm not on PATH"
    elif not (CODEFORMAT_EXTENSION / "node_modules").is_dir():
        # npm ci --offline fills node_modules from the npm cache and downloads nothing; without the cached packages it fails
        result = run_limited([npm, "ci", "--offline"], cwd=CODEFORMAT_EXTENSION)
        output += result.stdout + result.stderr

        if result.returncode != 0:
            no_extension_tests = "npm ci --offline failed in Tools/CodeFormat/VSCode (the packages are not in the npm cache)"

    if not CODEFORMAT_EXTENSION.is_dir():
        pass
    elif no_extension_tests:
        skipped.append(f"VS Code extension tests ({no_extension_tests})")
    else:
        result = run_limited([npm, "run", "test:unit"], cwd=CODEFORMAT_EXTENSION)
        output += result.stdout + result.stderr
        code += result.returncode != 0
        ran.append("vscode unit tests")

    lint_code, lint_output, lint_skipped = lint_tests_step(tool_build)
    output += lint_output
    code += lint_code != 0

    if lint_skipped:
        skipped.append(lint_skipped)
    else:
        ran.append("LintTests")

    result = run_limited([sys.executable, "-I", str(ROOT / "Tools" / "Toolchains.py"), "selftest"], cwd=ROOT)
    output += result.stdout + result.stderr
    code += result.returncode != 0
    ran.append("toolchains selftest")
    result = run_limited([sys.executable, "-I", str(Path(__file__).resolve()), "--selftest"], cwd=ROOT)
    output += result.stdout + result.stderr
    code += result.returncode != 0
    ran.append("Check.py selftest")

    for test_file in UNITTEST_FILES:
        result = run_limited([sys.executable, "-I", "-m", "unittest", "discover", "-s", str(ROOT / "Tools"), "-p", test_file], cwd=ROOT)
        output += result.stdout + result.stderr
        code += result.returncode != 0
        ran.append(test_file)

    if no_extension_tests and "extension" in require:
        code += 1
        output += f"--require extension: the VS Code extension tests did not run ({no_extension_tests})\n"  # last: in the failure tail

    return code, ran_and_skipped(ran, skipped) + "\n" + output


def lint_step(skip_missing=False):
    """Runs every lint rule of the repository.

    What runs:
      - the self-tests in LINT_SELFTESTS, and then each of their rules on the sources
        (Tools/CheckSource.py, CheckRepository.py and CheckBinaries.py are among them)
      - the include rule: Tools/IncludeOrder.py --selftest and --check
      - the links of the learning guide: CheckRepository.py --rule links
      - PascalCase for paths: CheckRepository.py --rule names
      - Tools/Lint.py with Tools/LintRules.toml:
        containers in the hot modules, function length, local types, control nesting, acronyms, patterns
      - the count of anonymous namespaces

    Without a compiler for the lint program, or without Git data, the parts that need them are skipped only with skip_missing.

    Returns (number of failed parts, output).
    The first line of the output says which parts ran and which were skipped.
    """

    output, code, ran, skipped = "", 0, ["the Python rules"], []
    no_engine = LINT.missing_compiler() if skip_missing else ""
    is_git_checkout = tool_common.load_tool("CheckRepository").git_output(["rev-parse", "--git-dir"]) is not None
    # Every option the documentation promises must be on the parser.
    helped = run_limited([sys.executable, "-I", str(Path(__file__).resolve()), "--help"])

    missing = [
        name
        for name in ("--require", "--allow-missing", "--sanitizers", "--compilers", "--everything", "--skip-missing")
        if name not in helped.stdout
    ]

    if helped.returncode != 0 or missing:
        output += f"check --help is missing options {missing} (exit {helped.returncode})\n"
        code += 1

    for script, *arguments in LINT_SELFTESTS:
        if script == "Lint.py" and no_engine:
            continue

        result = run_limited([sys.executable, "-I", str(ROOT / "Tools" / script), *arguments, "--selftest"])
        output += result.stdout + result.stderr
        code += result.returncode != 0

    # the engine's command line and a bad and a good sample for every lint rule (Tools/Lint/Tests/CLITests.py).
    if not no_engine:
        result = run_limited([sys.executable, "-I", str(ROOT / "Tools" / "Lint" / "Tests" / "CLITests.py")])
        output += result.stdout + result.stderr
        code += result.returncode != 0

    # The include rule ([header.incl.order]): quoted project and third-party headers, six groups (Tools/IncludeOrder.py).
    result = run_limited([sys.executable, "-I", str(ROOT / "Tools" / "IncludeOrder.py"), "--check"])
    output += result.stdout + result.stderr
    code += result.returncode != 0
    # The learning guides (Docs/Learn): every link resolves and a link on a code name still finds it at its line.
    result = run_limited([sys.executable, "-I", str(ROOT / "Tools" / "CheckRepository.py"), "--rule", "links"], cwd=ROOT)
    output += result.stdout + result.stderr
    code += result.returncode != 0

    # Folder and file names of ours are PascalCase, and written paths spell them so (CheckRepository.py --rule names).
    # --full: a build folder holds every tracked file, so a file missing on disk would hide its text from the check.
    if skip_missing and not is_git_checkout:
        skipped.append("the names of files and folders (not a git checkout, or git is not installed)")
    else:
        result = run_limited([sys.executable, "-I", str(ROOT / "Tools" / "CheckRepository.py"), "--rule", "names", "--full"], cwd=ROOT)
        output += result.stdout + result.stderr
        code += result.returncode != 0

    # ruff (settings in pyproject.toml) over the Python of the repository; skipped when ruff is not installed.
    # no -I below: it would hide the per-user site-packages ruff is installed in
    ruff_version = run_limited([sys.executable, "-m", "ruff", "--version"], cwd=ROOT)

    if ruff_version.returncode != 0 and "No module named ruff" in ruff_version.stderr:  # only a missing module skips
        skipped.append("ruff on the Python files (not installed: python -m pip install ruff)")
    elif ruff_version.returncode != 0:  # a broken install is a failure and its message is shown
        output += ruff_version.stdout + ruff_version.stderr
        code += 1
    else:
        for arguments in (["check", "--quiet"], ["format", "--check", "--quiet"]):
            result = run_limited([sys.executable, "-m", "ruff", *arguments], cwd=ROOT)
            output += result.stdout + result.stderr
            code += result.returncode != 0

        ran.append("ruff")

    if output and not output.endswith("\n"):
        output += "\n"

    # The rules of Tools/LintRules.toml, run by PrismLabLint (nested_anonymous_namespaces included); its anonymous-namespace line comes
    # last: report_lint finds it by its start, and a failure shows in the tail.
    failed, lines = 0, ""

    if no_engine:
        skipped.append(f"the C++ rules of PrismLabLint ({no_engine})")
    else:
        failed, lines = LINT.run_rules()
        ran.append("the C++ rules of PrismLabLint")

    return code + failed, ran_and_skipped(ran, skipped) + "\n" + output + lines


def find_spirv_val():
    """spirv-val from the Vulkan SDK ($VULKAN_SDK/Bin) or PATH; None when not installed."""

    return tool_common.find_vulkan_tool("spirv-val")


def requires_blobs(preset, cells, require, skip):
    """Whether the spirv step must find blobs of this preset: with --require dxc, a Windows preset that was built (or, with the
    build step skipped, has a build folder)."""

    if "dxc" not in require or preset not in WINDOWS_PRESETS:
        return False

    return cells["build"] == "PASS" or ("build" in skip and (TOOLCHAINS.build_folder(preset)).is_dir())


def spirv_problems(tool, blob_counts, required):
    """Why the validation that the `required` presets ask for cannot happen: one line per reason, none when nothing is missing."""

    if not required:
        return []

    problems = [] if tool else ["--require dxc: spirv-val not found (install the Vulkan SDK, set VULKAN_SDK, or put spirv-val on PATH)"]

    return problems + [f"--require dxc: {preset} was built but holds no .spv files" for preset in required if not blob_counts.get(preset)]


def spirv_step(presets, config, required=()):
    """spirv-val on every .spv that CompileShaders.py wrote into the build folders of `presets` (SPIR-V target env from the
    '// shader: ... vulkan1.3' header lines of Source/Render/Shaders). SKIP with a reason without the Vulkan SDK or without blobs,
    except that a preset in `required` makes both a failure."""

    tool = find_spirv_val()

    blobs_of = {
        preset: sorted(TOOLCHAINS.build_folder(preset).glob(f"**/{config}/Shaders/*.spv"))
        for preset in presets
        if preset not in ANDROID_PRESETS
    }

    problems = spirv_problems(tool, {preset: len(found) for preset, found in blobs_of.items()}, required)

    if problems:
        return 1, "\n".join(problems) + "\n"

    if tool is None:
        return None, "spirv-val not found (install the Vulkan SDK, set VULKAN_SDK, or put spirv-val on PATH)"

    entry_pattern = re.compile(r"^\s*//\s*shader:\s*(\w+)\s+(?:vs|ps|cs)\s+vulkan1\.3\s*$", re.MULTILINE)
    vulkan13 = set()

    for source in (ROOT / "Source" / "Render" / "Shaders").glob("*.hlsl"):
        vulkan13.update(f"{source.stem}.{entry}.spv" for entry in entry_pattern.findall(source.read_text(encoding="utf-8")))

    blobs = [blob for found in blobs_of.values() for blob in found]

    if not blobs:
        return None, "no .spv files in the build folders (DXC missing at build time, or the apps are off)"

    output, failed = "", 0

    for blob in blobs:
        env = "vulkan1.3" if blob.name in vulkan13 else "vulkan1.1"
        result = run_limited([tool, "--target-env", env, str(blob)])

        if result.returncode != 0:
            failed += 1
            output += f"{blob.relative_to(ROOT).as_posix()} ({env}): {result.stdout}{result.stderr}\n"

    output += f"spirv-val: {len(blobs)} blob(s), {failed} invalid ({tool})\n"

    return (1 if failed else 0), output


def merge_step_results(results):
    """One (code or None, output) for a step that ran in several parts: skipped parts are left out and the worst code of the
    others wins; when every part was skipped, the last result (its reason)."""

    ran = [result for result in results if result[0] is not None]

    if not ran:
        return results[-1]

    return max(code for code, _ in ran), "".join(out for _, out in ran)


def step_status(name, code, options):
    """SKIP for a None code, PASS for 0. Format differences are a FAIL, as is a format step that checked nothing;
    with --no-enforce-format they are a WARN and a SKIP, and with --skip-missing a missing formatter is a SKIP. clang-tidy findings
    are a WARN. Everything else is a FAIL."""

    if code is None:
        is_required = name == "format" and options is not None and options.enforce_format and not options.skip_missing

        return "FAIL" if is_required else "SKIP"

    if code == 0:
        return "PASS"

    if name == "tidy" and code == 1:
        return "WARN"

    return "WARN" if name == "format" and code == 1 and (options is None or not options.enforce_format) else "FAIL"


def partial_status(status, out):
    """The table cell of a step whose output starts with a 'ran: ...; skipped: a; b' line (tools_step): a pass with skipped
    parts reads PASS+nSKIP, as a test cell does. It is not a failure, and every other status is kept."""

    first = out.strip().splitlines()[0] if out.strip() else ""
    skipped = first.partition("; skipped: ")[2] if first.startswith("ran:") else ""

    return f"PASS+{len(skipped.split('; '))}SKIP" if status == "PASS" and skipped else status


def failure_tail(name, out):
    return f"--- {name} (last 25 lines)\n" + "\n".join(out.strip().splitlines()[-25:])


def report_failure_tail(status, out, name=None):
    return [failure_tail(name or "step", out)] if status == "FAIL" else []


def report_format(status, out, options):
    # Files that differ are a FAIL by default; --no-enforce-format makes them a WARN. A formatter that cannot be built is always
    # a FAIL.
    if status == "WARN":
        return [
            "format: "
            + out.strip().splitlines()[0].replace("need formatting", "differ")
            + " (not enforced; drop --no-enforce-format to fail the run)"
        ]

    return [failure_tail("format", out)] if status == "FAIL" else []


def report_lint(status, out):
    first = out.partition("\n")[0]
    texts = ["lint: " + first] if "; skipped: " in first else []
    texts += ["lint: " + line for line in out.splitlines() if line.startswith(ANONYMOUS_NAMESPACE_LINE)]

    return texts + ([failure_tail("lint", out)] if status == "FAIL" else [])


def report_tools(status, out):
    first = out.strip().splitlines()[0] if out.strip() else ""
    texts = []

    if status == "SKIP":
        texts.append("tools: SKIP, " + first)
    elif first.startswith("ran:") and "skipped:" in first:
        texts.append("tools: " + first)  # part of it ran; the skipped part and its reason stay visible

    return texts + ([failure_tail("tools", out)] if status == "FAIL" else [])


def report_spirv(status, out):
    return (["spirv: SKIP, " + out.strip()] if status == "SKIP" else []) + ([failure_tail("spirv", out)] if status == "FAIL" else [])


TIDY_DIRS = ("Source",)  # folders whose .cpp files the optional clang-tidy step reads (the checks come from .clang-tidy)


def tidy_step(presets, config):
    """Optional (--tidy): clang-tidy with the checks in .clang-tidy over TIDY_DIRS, using the compile database of the first
    built preset (Build/<PresetFolder>/compile_commands.json). SKIP without clang-tidy or a database; findings exit 1 (a WARN)."""

    llvm = TOOLCHAINS.find_llvm()
    exe = (shutil.which("clang-tidy", path=str(llvm)) if llvm else None) or shutil.which("clang-tidy")

    if not exe:
        return None, "clang-tidy not found"

    databases = [
        TOOLCHAINS.build_folder(preset) for preset in presets if (TOOLCHAINS.build_folder(preset) / "compile_commands.json").exists()
    ]

    if not databases:
        return None, "no Build/<PresetFolder>/compile_commands.json (run a build first)"

    files = [str(p) for d in TIDY_DIRS if (ROOT / d).is_dir() for p in (ROOT / d).rglob("*.cpp")]
    code, out, err = run_in_batches([exe, "--quiet", "--warnings-as-errors=*", "-p", str(databases[0])], files)

    return code, out + err


def ran_and_skipped(ran, skipped):
    """The first output line of a step with parts, which partial_status and not_tested read. ';' separates the skipped parts."""

    skipped = [" ".join(part.replace(";", ",").split()) for part in skipped]

    return "ran: " + ", ".join(ran) + ("; skipped: " + "; ".join(skipped) if skipped else "")


def sanitizers_step(skip_missing=False):
    toolchains = {preset: TOOLCHAINS.resolve(preset) for preset in TOOLCHAINS.SANITIZER_PRESETS}
    installed = [preset for preset, info in toolchains.items() if info["found"]]
    skipped = [f"{preset} ({info['detail']})" for preset, info in toolchains.items() if not info["found"]] if skip_missing else []

    if skip_missing and not installed:
        return None, "; ".join(skipped)

    dumps_before = WSL_DUMPS.list_dumps(WSL_DUMPS.dump_folder())
    command = [sys.executable, "-I", str(ROOT / "Tools" / "Sanitize.py"), *(["--allow-missing"] if skip_missing else [])]
    result = run_limited(command, cwd=ROOT, timeout=SANITIZER_STEP_TIMEOUT_SECONDS)
    code, out = result.returncode, ran_and_skipped(installed, skipped) + "\n" + result.stdout + result.stderr

    if os.name == "nt":  # Sanitize.py runs its Linux presets through WSL; elsewhere there is no dump folder to judge
        folders = [TOOLCHAINS.build_folder(preset) for preset in TOOLCHAINS.SANITIZER_PRESETS]
        code, dump_texts = judge_wsl_dumps(dumps_before, folders, code, "sanitizers")
        out = "\n".join([out, *dump_texts])

    return code, out


def android_problem(found, runs_x86_64, has_dxc=True):
    """Why the app cannot run on an emulator here; an empty text when it can. `found` is the result of Android.py's discover()."""

    absent = [text for name, text in ANDROID_NEEDS.items() if not found.get(name)]

    if absent:
        return "missing: " + ", ".join(absent) + " (Docs/BUILDING.md, Android)"

    if not runs_x86_64:
        return "no emulator image for x86_64 (Docs/BUILDING.md, Android)"

    return "" if has_dxc else "missing: DXC of the Vulkan SDK, which compiles the shaders (Docs/BUILDING.md)"


def android_step():
    """The editor and the golden image checks on a headless Android emulator (Tools/Android.py run and render)."""

    android = tool_common.load_tool("Android")
    found = android.discover()
    runs_x86_64 = bool(found["sdk"]) and any("x86_64" in android.image_abis(found, avd) for avd in found["avds"])
    problem = android_problem(found, runs_x86_64, tool_common.load_tool("CompileShaders").find_dxc(None) is not None)

    if problem:
        return None, problem

    results = []

    for name, arguments in ANDROID_COMMANDS:
        result = run_limited(
            [sys.executable, "-I", str(ROOT / "Tools" / "Android.py"), *arguments], cwd=ROOT, timeout=ANDROID_TIMEOUT_SECONDS
        )
        write_log("android", name, result.stdout + result.stderr)
        results.append((name, result.returncode, result.stdout + result.stderr))

    return judge_programs("android", results)


def judge_programs(step, results):
    """(code, output) of a step from the (name, exit code, output) of its programs. Only a failed one shows its output, so a later
    one that passed cannot push it out of the report; EXIT_SKIPPED is a skipped part."""

    ran = [name for name, exit_code, _ in results if exit_code != EXIT_SKIPPED]
    skipped = [f"{name} (no suitable GPU)" for name, exit_code, _ in results if exit_code == EXIT_SKIPPED]
    failed = [result for result in results if result[1] not in (0, EXIT_SKIPPED)]
    texts = [f"{out.strip()}\n{name}: exit code {exit_code} (log Build/CheckLogs/{step}-{name}.log)\n" for name, exit_code, out in failed]

    return len(failed), ran_and_skipped(ran, skipped) + "\n" + "".join(texts)


def speed_step(is_release_built):
    """Runs SPEED_COMMANDS from the Release build of this run (an older one would be measured as if it were this tree). A number is
    never a failure, because it depends on the machine; a benchmark that is missing or does not end well is one."""

    if not is_release_built:
        return None, "needs the Release build of Visual Studio (preset msvc), which this run did not make"

    results = []

    for name, (program, *arguments) in SPEED_COMMANDS:
        path = exe_dir("msvc", "Release") / exe_name("msvc", program)

        if not path.is_file():
            results.append((name, 1, f"{path} was not built"))
            continue

        result = run_limited([str(path), *arguments], cwd=ROOT)
        write_log("speed", name, result.stdout + result.stderr)
        results.append((name, result.returncode, result.stdout + result.stderr))

    return judge_programs("speed", results)


def report_optional(name):
    """The report function of a step that --everything adds: why it was skipped, or the end of its output when it failed."""

    return lambda status, out: [f"{name}: SKIP, {out.strip()}"] if status == "SKIP" else report_failure_tail(status, out, name)


def not_tested(rows, step_results, skip=()):
    """What this run did not test and why, one line each. rows: (preset, cells, seconds, note); step_results: (name, status, output);
    skip: the step names of --skip."""

    lines = [f"{name}: left out with --skip" for name in sorted(skip)]

    if any(GLTF_SAMPLES_SKIPPED in note for *_, note in rows):
        lines.append(GLTF_SAMPLES_SKIPPED)

    for preset, cells, _, note in rows:
        if note.startswith(SKIP_NOTE):
            lines.append(f"{preset}: {note.removeprefix(SKIP_NOTE)}")
        elif cells["test"].endswith("SKIP") and "+" in cells["test"]:
            lines.append(f"{preset}: {cells['test'].partition('+')[2].removesuffix('SKIP')} tests that cannot run here (named above)")
        elif cells["test"] == "n/a" and cells["build"] == "PASS":
            lines.append(f"{preset}: built only; its tests do not run on this machine")

    for name, status, out in step_results:
        first = out.strip().splitlines()[0] if out.strip() else ""

        if status == "SKIP":
            lines.append(f"{name}: {first}")
        elif status == "WARN":
            lines.append(f"{name}: has findings that do not fail the run (above)")
        elif status.startswith("PASS+"):
            lines += [f"{name}: {part}" for part in first.partition("; skipped: ")[2].split("; ")]

    return lines


def result_sentence(failures, untested):
    if failures:
        return f"RESULT: FAILED. Failed steps: {failures}. The texts above that start with --- say why."

    if untested:
        return f"RESULT: PASSED what this machine can test. Not tested: {untested}, listed above."

    return "RESULT: PASSED. Every part of this run was tested."


def presets_for(compilers):
    """The presets of --compilers: "all" is every preset except those of ALL_EXCLUDED_PRESETS, else the names (aliases resolved)."""

    if compilers == EVERY_PRESET:
        return list(TOOLCHAINS.PRESETS)

    if compilers == "all":
        return [preset for preset in TOOLCHAINS.PRESETS if preset not in ALL_EXCLUDED_PRESETS]

    return [PRESET_ALIASES.get(c, c) for c in compilers.split(",") if c]


def unlisted_test_scripts(names):
    """The Tools/Test*.py names that are neither run as unittest files nor named as test scripts of another kind."""

    return sorted(set(names) - set(UNITTEST_FILES) - set(OTHER_TEST_SCRIPTS))


VISUAL_STUDIO_BUILD = TOOLCHAINS.ToolBuild("msvc", True, "cl")  # for the selftest


def lint_tests_outcome(codes, configure_text=""):
    """lint_tests_step driven by a runner that returns the exit `codes` in order (the first one with `configure_text` as its output):
    (code, skipped reason) of the step, or (0, "") for a pass."""

    remaining = list(codes)
    texts = [configure_text, "", ""]

    def invoke(toolchain, command, cwd, info, timeout):
        return remaining.pop(0), texts.pop(0)

    code, _, skipped = lint_tests_step((VISUAL_STUDIO_BUILD, {}, ""), invoke)

    return code, skipped


def selftest():
    """Judgements of this script on synthetic results: no build and no child process. Returns the exit code."""

    skipped = [(None, "x"), (None, "y")]

    expectations = (
        ("a skipped part does not hide a passed one", merge_step_results([(0, "a"), (None, "b")]), (0, "a")),
        ("one failed part fails the step", merge_step_results([(0, "a"), (1, "c")])[0], 1),
        ("all parts skipped keep the last reason", merge_step_results(skipped), (None, "y")),
        ("no result code reads SKIP", step_status("format", None, None), "SKIP"),
        ("all leaves zig out", "zig" in presets_for("all"), False),
        ("all keeps the other presets", presets_for("all") == [p for p in TOOLCHAINS.PRESETS if p != "zig"], True),
        ("zig runs by name", presets_for("zig"), ["zig"]),
        ("a pass with skipped parts is not a plain PASS", partial_status("PASS", "ran: a; skipped: b (no x); c\nlog"), "PASS+2SKIP"),
        ("a pass with every part run reads PASS", partial_status("PASS", "ran: a, b\nlog; skipped: in a log line"), "PASS"),
        ("a failure with skipped parts stays FAIL", partial_status("FAIL", "ran: a; skipped: b"), "FAIL"),
        (
            "an enforced format check that checked nothing fails",
            step_status("format", None, argparse.Namespace(enforce_format=True, skip_missing=False)),
            "FAIL",
        ),
        (
            "with --skip-missing a missing formatter is a SKIP",
            step_status("format", None, argparse.Namespace(enforce_format=True, skip_missing=True)),
            "SKIP",
        ),
        ("--everything takes every preset", presets_for(EVERY_PRESET), list(TOOLCHAINS.PRESETS)),
        ("the presets of --fast are known", [preset for preset in FAST_PRESETS if preset not in TOOLCHAINS.PRESETS], []),
        ("an Android machine with everything has no problem", android_problem(dict.fromkeys(ANDROID_NEEDS, "x"), True), ""),
        ("a missing Android part is named", "the NDK" in android_problem({**dict.fromkeys(ANDROID_NEEDS, "x"), "ndk": None}, True), True),
        ("an emulator image of another ABI is a problem", "x86_64" in android_problem(dict.fromkeys(ANDROID_NEEDS, "x"), False), True),
        ("skipped parts are counted", partial_status("PASS", ran_and_skipped(["a"], ["b (x; y)", "c"])), "PASS+2SKIP"),
        (
            "what was not tested is listed with its reason",
            not_tested(
                [
                    ("msvc", {"build": "PASS", "test": "PASS+3SKIP"}, 1.0, ""),
                    ("zig", {"build": "SKIP", "test": "SKIP"}, 0.0, SKIP_NOTE + "zig not found"),
                    ("ohos-arm64", {"build": "PASS", "test": "n/a"}, 1.0, ""),
                    ("clang", {"build": "PASS", "test": "PASS"}, 1.0, ""),
                ],
                [
                    ("lint", "PASS", "fine"),
                    ("android", "SKIP", "missing: the NDK"),
                    ("tools", "PASS+1SKIP", "ran: a; skipped: b (no x)\nlog"),
                ],
            ),
            [
                "msvc: 3 tests that cannot run here (named above)",
                "zig: zig not found",
                "ohos-arm64: built only; its tests do not run on this machine",
                "android: missing: the NDK",
                "tools: b (no x)",
            ],
        ),
        ("a failure is a failure whatever was skipped", result_sentence(1, 2).startswith("RESULT: FAILED"), True),
        ("skipped parts are part of the result", "Not tested: 2" in result_sentence(0, 2), True),
        ("files that differ are a WARN", step_status("format", 1, argparse.Namespace(enforce_format=False)), "WARN"),
        ("a crashed batch beats files that differ", worse_exit_code(1, -11), 139),
        ("a crash stays after a clean batch", worse_exit_code(139, 0), 139),
        ("files that differ beat a clean batch", worse_exit_code(0, 1), 1),
        ("a tool failure beats files that differ", worse_exit_code(2, 1), 2),
        ("no sample row is a note", judge_gltf_samples("", False, False)[0], ""),
        ("a sample row without its folder fails", bool(judge_gltf_samples("x", False, False)[0]), True),
        ("samples that were not imported fail", bool(judge_gltf_samples("x", True, False)[0]), True),
        ("imported samples pass", judge_gltf_samples("x", True, True), ("", "gltf samples: exercised")),
        ("nothing required, nothing missing", spirv_problems(None, {}, []), []),
        ("a required preset without blobs or spirv-val has two reasons", len(spirv_problems(None, {"msvc": 0}, ["msvc"])), 2),
        ("a required preset with blobs", spirv_problems("spirv-val", {"msvc": 3}, ["msvc"]), []),
        ("a built Windows preset needs blobs under --require dxc", requires_blobs("msvc", {"build": "PASS"}, {"dxc"}, set()), True),
        ("--clean-after deletes a folder that passed", is_folder_done({"build": "PASS", "test": "PASS", "smoke": "SKIP"}), True),
        ("--clean-after keeps a folder with a failed step", is_folder_done({"build": "PASS", "test": "FAIL"}), False),
        ("--clean-after keeps the folder of a missing toolchain", is_folder_done({"build": "MISSING", "test": "MISSING"}), False),
        ("--clean-after keeps a folder this run did not build", is_folder_done({"build": "SKIP", "test": "SKIP"}), False),
        ("a failed build needs none", requires_blobs("msvc", {"build": "FAIL"}, {"dxc"}, set()), False),
        (
            "only tests without the launcher are named",
            uncapped_tests(
                [
                    {"name": "a", "command": ["py", "/t/TestMemoryCap.py", "--", "x"]},
                    {"name": "b", "command": ["cmake", "-P", "s"]},
                    {"name": "not_built"},
                    {"name": "engine_jobs_natvis", "command": ["py"]},
                ]
            ),
            ["b"],
        ),
        ("an unreadable test list is a failure", bool(judge_cap_coverage("msvc", None)), True),
        (
            "the lint step shows the anonymous-namespace line",
            report_lint("PASS", "a\nanonymous namespaces: 3 x\nlint: PASS"),
            ["lint: anonymous namespaces: 3 x"],
        ),
        ("the lint step names what it skipped", report_lint("PASS+1SKIP", "ran: a; skipped: b\nx"), ["lint: ran: a; skipped: b"]),
        ("a lint argument with a space is quoted for the engine", LINT.quote("Source/My File.cpp"), '"Source/My File.cpp"'),
        ("a skipped GPU test names a missing DXC", "DXC (Vulkan SDK) was not found" in gpu_skip_reason(False), True),
        ("with DXC the skip reason is the adapter or the blobs", "adapter" in gpu_skip_reason(True), True),
        ("the codeformat CLI test is a file at its exact-case path", CODEFORMAT_CLI_TEST.is_file(), True),
        ("every Tools/Test*.py is listed", unlisted_test_scripts(path.name for path in (ROOT / "Tools").glob("Test*.py")), []),
        ("a test file missing from the lists is named", unlisted_test_scripts(["TestAndroid.py", "TestNew.py"]), ["TestNew.py"]),
        ("LintTests are configured with the preset", lint_tests_commands(VISUAL_STUDIO_BUILD)[0][:3], ["cmake", "--preset", "msvc"]),
        ("LintTests are built with the preset", lint_tests_commands(VISUAL_STUDIO_BUILD)[1][:4], ["cmake", "--build", "--preset", "msvc"]),
        ("LintTests are run with the preset", lint_tests_commands(VISUAL_STUDIO_BUILD)[2][:3], ["ctest", "--preset", "msvc"]),
        ("LintTests build their own target", "LintTests" in lint_tests_commands(VISUAL_STUDIO_BUILD)[1], True),
        ("LintTests pass when all three commands pass", lint_tests_outcome([0, 0, 0]), (0, "")),
        ("a failed LintTests build fails the step", lint_tests_outcome([0, 1])[0], 1),
        ("a failed LintTests run fails the step", lint_tests_outcome([0, 0, 1])[0], 1),
        (
            "a configure without doctest skips LintTests",
            lint_tests_outcome([1], configure_text="doctest not found in X")[1],
            "LintTests (doctest is not checked out)",
        ),
        ("a configure failure of another kind fails", lint_tests_outcome([1], configure_text="no generator")[0], 1),
        (
            "no compiler skips LintTests",
            lint_tests_step((None, None, "msvc: cmake not found")),
            (0, "", "LintTests (msvc: cmake not found)"),
        ),
        (
            "another clang-format counts as missing with --skip-missing",
            judge_clang_format("cf", "clang-format version 21.1.0", True)[0],
            None,
        ),
        ("another clang-format is used without it", judge_clang_format("cf", "clang-format version 21.1.0", False), ("cf", "")),
        ("the clang-format of the tree is used", judge_clang_format("cf", "clang-format version 19.1.5", True), ("cf", "")),
        ("no clang-format has a reason", judge_clang_format(None, "", True), (None, "clang-format not found")),
        ("the Android step needs DXC", "DXC" in android_problem(dict.fromkeys(ANDROID_NEEDS, "x"), True, False), True),
        (
            "a failed program shows its output, one without a GPU is skipped",
            judge_programs("speed", [("a", 3, "why"), ("b", 0, "fine"), ("c", EXIT_SKIPPED, "")]),
            (1, "ran: a, b; skipped: c (no suitable GPU)\nwhy\na: exit code 3 (log Build/CheckLogs/speed-a.log)\n"),
        ),
        (
            "a skipped step, the glTF samples and a WARN are listed",
            not_tested([("msvc", {"build": "PASS", "test": "PASS"}, 1.0, GLTF_SAMPLES_SKIPPED)], [("format", "WARN", "x")], {"lint"}),
            ["lint: left out with --skip", GLTF_SAMPLES_SKIPPED, "format: has findings that do not fail the run (above)"],
        ),
    )

    failures = 0

    for name, found, expected in expectations:
        if found != expected:
            print(f"selftest failed: {name}: {found!r}, expected {expected!r}")
            failures += 1

    print("check selftest: " + ("failed" if failures else "ok"))

    return 1 if failures else 0


def main():
    # Captured tool output can hold characters the console code page lacks (a check mark under cp1252): replace them.
    for stream in (sys.stdout, sys.stderr):
        stream.reconfigure(errors="replace")

    parser = argparse.ArgumentParser(description="PrismLab check")
    parser.add_argument(
        "--fast", action="store_true", help="iteration run: one compiler (msvc on Windows, linux-gcc elsewhere), format stays"
    )

    parser.add_argument(
        "--everything",
        action="store_true",
        help="test all this machine can: every installed compiler, the sanitizers, the Android emulator and three benchmarks; what is "
        "not installed is listed, not failed (implies --skip-missing; hours when many compilers are installed)",
    )

    parser.add_argument(
        "--skip-missing",
        action="store_true",
        help="a compiler or tool that is not installed is listed under 'Not tested' instead of failing; with --fast, the first "
        "installed compiler is taken",
    )

    parser.add_argument(
        "--shuffle-tests",
        type=int,
        default=None,
        metavar="SEED",
        help="run the tests in a random order with this seed and each test twice (order-dependent and flaky tests show); same seed, same order",
    )

    parser.add_argument(
        "--clean-after",
        action="store_true",
        help="delete each preset's build folder after all its steps passed (long matrices on a nearly full disk)",
    )

    parser.add_argument("--compilers", default=None, help="default: window on Windows, linux-gcc elsewhere; with --fast: msvc / linux-gcc")
    parser.add_argument("--config", default="Debug")
    parser.add_argument("--skip", default="")

    parser.add_argument(
        "--enforce-format",
        action=argparse.BooleanOptionalAction,
        default=True,
        help="a file that differs from the formatter's output fails the run (the default; --no-enforce-format reports it as WARN)",
    )

    parser.add_argument(
        "--format-clang-only",
        action="store_true",
        help="check formatting with clang-format alone; the default is clang-format then codeformat (Tools/CodeFormat)",
    )

    parser.add_argument(
        "--require",
        default=None,
        help="capabilities whose skip fails the run: gpu (a skipped GPU test on a Windows preset), dxc (no DXC at build time, "
        "no spirv-val or SPIR-V blobs), extension (the VS Code extension tests cannot run); 'none' for nothing. "
        "Default: all of them with --compilers all, else none (none with --skip-missing)",
    )

    parser.add_argument(
        "--allow-missing",
        default="",
        help="comma list of presets that may be absent without failing (they print SKIP); any other requested but missing toolchain fails",
    )

    parser.add_argument(
        "--sanitizers",
        action="store_true",
        help="also run Tools/Sanitize.py (ASan/UBSan/TSan on the stress and fuzz tests); slow, so never part of a default run",
    )

    parser.add_argument(
        "--tidy",
        action="store_true",
        help="also run clang-tidy with .clang-tidy over Source/ (needs a built preset's compile_commands.json); findings are a WARN",
    )

    parser.add_argument("-v", "--verbose", action="store_true")
    parser.add_argument("--selftest", action="store_true", help="check this script's own judgements and exit; builds nothing")

    parser.add_argument(
        "--function-baseline",
        action="store_true",
        help=f"print today's {Path(RULES['function_length']['baseline']).name} (every function over "
        f"{RULES['function_length']['max_lines']} lines) and exit; "
        "use it to lower rows, never to add them",
    )

    options = parser.parse_args()

    if options.shuffle_tests is not None:
        CTEST_EXTRA_ARGUMENTS.extend(
            ["--schedule-random", "--schedule-random-seed", str(options.shuffle_tests), "--repeat", "until-fail:2"]
        )

    if options.selftest:
        return selftest()

    if options.function_baseline:
        code, out, err = LINT.capture(["--function-baseline"])
        sys.stdout.flush()
        sys.stdout.buffer.write(out.encode("utf-8"))  # LF on every platform
        sys.stderr.write(err)

        return code

    if options.everything:
        if options.fast:
            sys.exit("--fast and --everything exclude each other")

        options.compilers = options.compilers or EVERY_PRESET
        options.skip_missing = options.sanitizers = True

    if options.tidy and options.clean_after:
        sys.exit("--tidy reads the build folders after the matrix: leave out --clean-after")

    if options.require is None:
        options.require = ",".join(REQUIRABLE) if options.compilers == "all" and not options.skip_missing else "none"

    require = set(filter(None, options.require.split(","))) - {"none"}

    for name in require:
        if name not in REQUIRABLE:
            sys.exit(f"unknown --require {name}; known: {', '.join(REQUIRABLE)}")

    allow_missing = {PRESET_ALIASES.get(name, name) for name in options.allow_missing.split(",") if name}
    skip = set(filter(None, options.skip.split(",")))
    is_compiler_free = options.compilers is None  # not named on the command line

    if is_compiler_free and options.fast and options.skip_missing:
        options.compilers = next((preset for preset in FAST_PRESETS if TOOLCHAINS.resolve(preset)["found"]), FAST_PRESETS[0])

    if options.compilers is None:
        options.compilers = ("msvc" if options.fast else "window") if os.name == "nt" else "linux-gcc"

    presets = presets_for(options.compilers)

    if not presets:
        sys.exit("--compilers names no preset: nothing would be built or tested")

    for preset in presets:
        if preset not in TOOLCHAINS.PRESETS:
            sys.exit(f"unknown compiler {preset}; known: {', '.join(TOOLCHAINS.PRESETS)}")

        problem = config_problem(preset, options.config)

        if problem:
            sys.exit(problem)

    if options.skip_missing:
        allow_missing.update(presets)
        tried = FAST_PRESETS if options.fast and is_compiler_free else presets
        toolchains = {preset: TOOLCHAINS.resolve(preset) for preset in tried}

        if not any(info["found"] for info in toolchains.values()):
            details = "".join(f"\n  {preset}: {info['detail']}" for preset, info in toolchains.items())
            sys.exit(f"Nothing here can build PrismLab. Setup.bat or Setup.sh installs what is missing (Docs/BUILDING.md):{details}")

    total, failures = time.time(), 0
    has_release_pass = options.config == "Debug" and "msvc" in presets and "release" not in skip and not options.fast

    if options.skip_missing and has_release_pass:
        has_release_pass = TOOLCHAINS.resolve("msvc")["found"]  # listed as not tested once, by its Debug row

    rows, texts, step_rows = [], [], []
    cleaned_spirv = []  # spirv-val results of the build folders --clean-after deleted
    is_msvc_done = False  # --clean-after deletes Build/MSVC once its Release pass has passed too
    needs_benchmarks = options.everything and "speed" not in skip  # the speed step runs programs of Build/MSVC, so the folder stays
    spirv_required = []  # presets whose blobs the final spirv step must find (requires_blobs); a cleaned one is judged before it goes
    dumps_before_run = WSL_DUMPS.list_dumps(WSL_DUMPS.dump_folder())
    samples = gltf_samples_folder()

    if samples is not None:
        os.environ[GLTF_SAMPLES_ENV] = samples  # inherited by the Windows-native ctest runs

    watcher = WINDOW_WATCH.WindowWatcher().start() if "windows" not in skip else None
    print(f"disk: {free_gigabytes():.1f} GB free at the start", flush=True)

    for preset in presets:
        cells, seconds, text, note, step_seconds = check_compiler(
            preset, options.config, skip, options.verbose, samples, require, allow_missing
        )
        # A missing toolchain counts as one failed step (all its cells read MISSING).
        failures += sum(1 for v in cells.values() if v == "FAIL") + (1 if set(cells.values()) == {"MISSING"} else 0)
        rows.append((preset, cells, seconds, note))
        required = [preset] if requires_blobs(preset, cells, require, skip) else []

        if options.clean_after and is_folder_done(cells):
            if "spirv" not in skip:
                cleaned_spirv.append(spirv_step([preset], options.config, required))  # its blobs are gone after the next lines

            if preset == "msvc" and has_release_pass:
                is_msvc_done = True  # the Release pass below builds in the same folder
            else:
                shutil.rmtree(TOOLCHAINS.build_folder(preset), ignore_errors=True)
        else:
            spirv_required += required

        step_rows.append((preset, step_seconds))

        if text:
            texts.append(text)

    # Release gate: Release-only warnings (a variable used only in an assert, C4100) fail the build there. msvc only (the one
    # preset with a Release build preset), build step only: the Debug pass above ran the tests.
    if has_release_pass:
        cells, seconds, text, note, step_seconds = check_compiler(
            "msvc", "Release", skip | {"test", "smoke", "manifest"}, options.verbose, samples, require, allow_missing
        )
        failures += sum(1 for v in cells.values() if v == "FAIL") + (1 if set(cells.values()) == {"MISSING"} else 0)
        rows.append(("msvc-rel", cells, seconds, note))

        if is_msvc_done and is_folder_done(cells) and not needs_benchmarks:
            shutil.rmtree(TOOLCHAINS.build_folder("msvc"), ignore_errors=True)

        step_rows.append(("msvc-rel", step_seconds))

        if text:
            texts.append(text)

    def spirv_report_step():
        """The folders that are still there, joined with the results of those --clean-after deleted."""

        return merge_step_results([*cleaned_spirv, spirv_step(presets, options.config, spirv_required)])

    release_row = "msvc" if options.config == "Release" else "msvc-rel"
    is_release_built = any(name == release_row and cells["build"] == "PASS" for name, cells, *_ in rows)
    extras = []
    step_results = []  # (name, status, output) for not_tested

    # One table of the steps that run after the compiler matrix: (name, enabled, function() -> (code or None, output), report).
    # A code of None is SKIP; `report` turns (status, output) into the lines printed above the table.
    steps = (
        (
            "format",
            True,
            lambda: format_step(not options.format_clang_only, options.skip_missing),
            lambda status, out: report_format(status, out, options),
        ),
        ("lint", True, lambda: lint_step(options.skip_missing), report_lint),
        ("tools", True, lambda: tools_step(require, options.skip_missing), report_tools),
        ("sanitizers", options.sanitizers, lambda: sanitizers_step(options.skip_missing), report_optional("sanitizers")),
        ("android", options.everything, android_step, report_optional("android")),
        ("tidy", options.tidy, lambda: tidy_step(presets, options.config), lambda status, out: report_failure_tail(status, out, "tidy")),
        ("spirv", True, spirv_report_step, report_spirv),
        ("speed", options.everything, lambda: speed_step(is_release_built), report_optional("speed")),
    )

    for name, enabled, function, report in steps:
        if name in skip or not enabled:
            continue

        start = time.time()
        code, out = function()
        status = step_status(name, code, options)
        failures += status == "FAIL"
        extras.append((name, partial_status(status, out), time.time() - start))
        step_results.append((name, partial_status(status, out), out))
        texts.extend(report(status, out))

    # Sanitize.py and the Linux presets run programs through WSL on Windows; elsewhere there is no dump folder to judge.
    wsl_presets = [preset for preset in presets if TOOLCHAINS.resolve(preset)["wsl"]]

    if options.sanitizers:
        wsl_presets += TOOLCHAINS.SANITIZER_PRESETS

    if os.name == "nt" and wsl_presets:
        code, out = late_dumps_step(dumps_before_run, wsl_presets)

        if code != 0:
            failures += 1
            extras.append(("dumps", "FAIL", 0.0))

        if out:
            texts.append(out)

    if watcher is not None:
        culprits = watcher.stop()
        failures += bool(culprits)
        extras.append(("windows", "FAIL" if culprits else "PASS", 0.0))

        if culprits:
            texts.append(
                "--- windows: a child process opened a visible window (background-only rule)\n"
                + "\n".join(WINDOW_WATCH.format_event(e) for e in culprits)
            )

    lines = list(texts)
    lines.append(f"{'compiler':<12}" + "".join(f"{s:<{CELL_WIDTH}}" for s in BUILD_STEPS) + f"{'sec':>6}  note")

    for preset, cells, seconds, note in rows:
        lines.append(f"{preset:<12}" + "".join(f"{cells[s]:<{CELL_WIDTH}}" for s in BUILD_STEPS) + f"{seconds:>6.1f}  {note}")

    for name, status, seconds in extras:
        lines.append(f"{name:<12}{status:<{CELL_WIDTH}}{'':<{CELL_WIDTH * len(BUILD_STEPS) - CELL_WIDTH}}{seconds:>6.1f}")

    lines.append(f"{'step sec':<12}" + "".join(f"{s:<{CELL_WIDTH}}" for s in BUILD_STEPS))

    for preset, step_seconds in step_rows:
        lines.append(
            f"{preset:<12}"
            + "".join(f"{step_seconds[s]:<{CELL_WIDTH}.1f}" if s in step_seconds else f"{'-':<{CELL_WIDTH}}" for s in BUILD_STEPS)
        )

    lines.append(f"disk: {free_gigabytes():.1f} GB free at the end")
    lines.append(
        f"{'total':<12}{'FAIL' if failures else 'PASS':<{CELL_WIDTH}}{'':<{CELL_WIDTH * len(BUILD_STEPS) - CELL_WIDTH}}{time.time() - total:>6.1f}  failed steps: {failures}"
    )
    untested = not_tested(rows, step_results, skip)

    if untested:
        lines += ["", "Not tested:", *(f"- {line}" for line in untested)]

    lines += ["", result_sentence(failures, len(untested))]
    text = "\n".join(lines)
    print(text)
    LOGS.mkdir(parents=True, exist_ok=True)
    REPORT.write_text(text + "\n", encoding="utf-8")
    print(f"This report: {REPORT.relative_to(ROOT).as_posix()}")

    return failures


if __name__ == "__main__":
    sys.exit(main())
