# Tools/check.py
# One command: configure, build, test, smoke run and manifest check per compiler, plus clang-format; prints a matrix.
"""Usage: python -I Tools/check.py [--fast] [--clean-after] [--enforce-format] [--compilers window|all|a,b,...] [--config Debug] [--skip step,...]
                                [--require gpu,dxc,extension] [--allow-missing a,b] [--sanitizers] [--tidy] [-v]
       python -I Tools/check.py --selftest    # checks this script's own judgements; starts nothing
       python -I Tools/check.py --function-baseline    # prints the rows of Tools/function_length_baseline.tsv for today's tree

Iterate with --fast (one compiler: msvc on Windows, linux-gcc elsewhere; plus the format step).
Run --compilers all once before committing.

Compilers (CMake presets, see Tools/toolchains.py): window msvc clang-cl clang zig android-arm64 android-x86_64 ohos-arm64 (alias: ohos)
linux-gcc linux-clang (the Android and OpenHarmony presets only configure and build the native libraries; their configure
builds Tools/Metagen for this machine first (Tools/toolchains.py host-metagen), and their smoke step checks that the built
material library holds the generated node catalogue).
  default   window on Windows (MinGW GCC + Ninja + ccache, the main tree build/window), linux-gcc elsewhere
  all       every preset
A requested compiler or toolchain that is not installed FAILS (cell MISSING) unless it is named in --allow-missing.
A test that skipped (ctest: exit code 77) is not a pass: the cell reads PASS+nSKIP and the skipped names are listed; with
--require gpu (default with --compilers all; "--require none" turns it off) a skipped GPU test on a Windows preset fails the
step; --require dxc (same default) makes a missing DXC fail the shader step, and makes the spirv step fail when spirv-val is not
found or a built Windows preset holds no SPIR-V blobs; --require extension (same default) fails the tools step when the VS Code
extension tests cannot run (no node or npm, or no node_modules in Tools/CodeFormat/vscode). WSL and Android presets may skip GPU
tests.
Every test runs under a 1 GB per-process commit cap (Tools/test_memory_cap.py as CMAKE_TEST_LAUNCHER, Windows presets): a test
that commits more, or that Windows would not put under the cap, fails and is named; so does the test step when the command of a
registered test lacks the launcher (CMake before 3.29 ignores it; UNCAPPED_TESTS names the known exceptions). After a passing
test step the sample-model import is checked again when deps.local.tsv has a gltf_samples row: a row naming a missing folder, or
a run that does not import the samples, fails the step; without the row it is only noted. A Linux test step run through WSL (and the sanitizer step) fails when one of its
programs leaves a crash dump in %TEMP%/wsl-crashes; the dump is named and deleted (Tools/wsl_crash_dumps.py).
Every step has a time limit (STEP_TIMEOUT_SECONDS); a step that runs over is
killed, with everything it started, and fails. --sanitizers also runs Tools/sanitize.py (ASan/UBSan/TSan on the stress and fuzz tests; slow, never default).
--tidy also runs clang-tidy with the checks in .clang-tidy over Source/ (findings are a WARN; never default).
Steps per compiler: configure build test smoke manifest. Once per run: format, lint, tools (codeformat unit tests, test_cli.py, VS Code extension unit tests when Node is present), spirv (spirv-val on the SPIR-V blobs of the built presets; SKIP without the Vulkan SDK), windows (FAIL if a build or test child process opened a visible window on the
desktop: the checks run in the background only, see Tools/window_watch.py; skip it with --skip windows).
format: files the formatter would change are a WARN; --enforce-format makes them a FAIL, and then a format step that could not
check anything (no clang-format, no compiler for codeformat) fails too. The clang-format is the one of Tools/toolchains.py
find_clang_format. A formatter or clang-tidy batch that crashed fails the step whatever the other batches returned.
lint: also fails when more .cpp files than ANONYMOUS_NAMESPACE_ALLOWED have an anonymous namespace inside a named one (a number
that only goes down: lower it when files are fixed); without a compiler for codeformat that part is only noted. It fails on a
production function (Source/ without Tests and Bench folders) over FUNCTION_LINES_MAX (100) lines that
Tools/function_length_baseline.tsv does not list or that grew past its row, and on a struct/class/union defined inside a function
body (move it to the file's anonymous namespace); a baseline row that is now too generous is a note asking to lower it.
Logs of every step: build/check-logs/<compiler>-<step>.log. A second table prints the seconds of every step.
Exit code = number of failed steps. A failed step prints the last lines of its output.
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

sys.dont_write_bytecode = True
ROOT = Path(__file__).resolve().parent.parent

# The tools share Tools/tool_common.py. Isolated mode (python -I) keeps this folder off sys.path, so it is loaded by path (the same
# six lines open every tool; tool_common.load_tool loads the others).
tool_common = sys.modules.get("tool_common")
if tool_common is None:
    _spec = importlib.util.spec_from_file_location("tool_common", Path(__file__).resolve().with_name("tool_common.py"))
    tool_common = sys.modules["tool_common"] = importlib.util.module_from_spec(_spec)
    _spec.loader.exec_module(tool_common)
TOOLCHAINS = tool_common.load_tool("toolchains")
STEP_TIMEOUT_SECONDS = TOOLCHAINS.STEP_TIMEOUT_SECONDS
MEMORY_CAP_MB = tool_common.load_tool("test_memory_cap").DEFAULT_LIMIT_MB  # per-process commit cap of every test: a runaway test must not exhaust memory
TEST_JOBS = max(1, min(os.cpu_count() or 1, 8))  # ctest -j; the GPU tests share the "gpu" RESOURCE_LOCK so they stay serial
# ctest --timeout: the default limit of a test with no TIMEOUT property of its own. The slowest test takes about a minute;
# without a limit, a test stuck on a dialog or a deadlock would block the whole run for hours.
TEST_TIMEOUT_SECONDS = 600
# Time limit of each step in seconds: a hung step (a deadlock, a dialog, a stuck compiler) would block the whole run for hours.
EXTRA_STEP_TIMEOUT_SECONDS = 1800  # format, lint, tools, spirv and the single commands inside them
# The sanitizer step runs configure, build and test of every preset in one script: its limit is the sum of theirs (it was the
# 1800 s of a single lint command, which a cold run cannot finish; Tools/sanitize.py has the per-command limits).
SANITIZER_STEP_TIMEOUT_SECONDS = len(TOOLCHAINS.SANITIZER_PRESETS) * (1800 + 5400 + 3600)
MEMORY_CAP_LAUNCHER = ROOT / "Tools" / "test_memory_cap.py"
CELL_WIDTH = 13  # fits PASS+12SKIP
REQUIRABLE = ("gpu", "dxc", "extension")
GPU_RESOURCE_LOCK = "gpu"  # the ctest RESOURCE_LOCK every GPU test carries
LOGS = ROOT / "build" / "check-logs"
FORBIDDEN_NAME = re.compile(r"setup|install|update|patch|upgrade", re.IGNORECASE)
FORMAT_DIRS = ("Source", "Tests", "Tools/Metagen", "Tools/CodeFormat/Common", "Tools/CodeFormat/Formatter/Src",
               "Tools/CodeFormat/Formatter/Tests", "Tools/CodeFormat/Formatter/Bench", "Docs/Style")
FORMAT_SUFFIXES = (".h", ".cpp", ".inl", ".hlsl", ".hlsli")
FORMAT_SKIPPED_FOLDERS = ("ThirdParty", "thirdparty", "build", "node_modules", "Golden", "Malformed")  # vendored code, build output and test data (formatter goldens, deliberately malformed inputs)
FORMAT_TOOL_FAILED = 2  # format_step code: the formatter could not be built (1 = files differ)
BUILD_STEPS = ("configure", "build", "test", "smoke", "manifest")
WINDOWS_PRESETS = TOOLCHAINS.WINDOWS_PRESETS
NO_APPS = ()  # presets that build the core libraries and tests only (none now: zig builds the editor too)
NO_MANIFEST = ("zig",)  # zig has no resource compiler, so its exes carry no manifest
ANDROID_PRESETS = TOOLCHAINS.CROSS_PRESETS  # cross builds: nothing to run here (Tools/android.py run and render)
PRESET_ALIASES = {"ohos": "ohos-arm64"}
# Cross builds cannot run what they build; their smoke step reads the symbols of this library instead (CMAKE_NM of the build)
# and requires the generated registration of the node catalogue (metagen output of Source/Material/Nodes/material_nodes.meta).
GENERATED_CATALOGUE_LIBRARY = "libprismlab_material.a"
GENERATED_CATALOGUE_SYMBOL = "MetaRegisterFile_prismlab_material_material_nodes"
GLTF_SAMPLES_ROW = "gltf_samples"  # row in the untracked deps.local.tsv: the Models folder of a glTF-Sample-Assets clone
GLTF_SAMPLES_ENV = "PRISMLAB_GLTF_SAMPLES"  # read by Source/Render/Tests/GltfImportTests.cpp
GLTF_SAMPLES_TEST = "^prismlab_render_tests$"  # the ctest entry that holds the sample-model test
GLTF_SAMPLES_NOT_EXERCISED = "sample-model import not exercised"  # the line that test prints without the variable
GLTF_SAMPLES_PROOF = "Box/glTF-Binary/Box.glb: ok"  # the line it prints for the first model that imported
# Tests registered with a program that is no target and without ${CMAKE_TEST_LAUNCHER}, so they run without the memory cap: the
# natvis checks and the configure test of Source/Reflect.
UNCAPPED_TESTS = re.compile(r"^(engine_core_natvis|engine_jobs_natvis|prismlab_render_natvis"
                            r"|engine_reflect_requires_metagen)$")


WINDOW_WATCH = tool_common.load_tool("window_watch")
WSL_DUMPS = tool_common.load_tool("wsl_crash_dumps")
REPORTED_DUMPS = set()  # names of the dump files this run has reported as its own; the end-of-run sweep skips them
NOTED_DUMPS = set()  # names of other programs' dump files this run has listed once


def exe_name(preset, name):
    return name + (".exe" if preset in WINDOWS_PRESETS and os.name == "nt" else "")


def exe_dir(preset, config):
    return ROOT / "build" / preset / "bin" / config


def gltf_samples_row():
    """The gltf_samples folder as written in the machine config (deps.local.tsv); "" without the row."""
    return tool_common.load_tool("deps").local_references().get(GLTF_SAMPLES_ROW, "")


def gltf_samples_folder():
    """The sample models folder of that row, or None when the row is absent or the folder is missing."""
    folder = gltf_samples_row()
    return folder if folder and Path(folder).is_dir() else None


def judge_gltf_samples(row, has_folder, is_exercised):
    """(failure or "", note) of the sample-model check: without the row it is only noted; a row naming no folder, or a test run
    that did not import the samples, fails."""
    if not row:
        return "", f"gltf samples: not exercised (no {GLTF_SAMPLES_ROW} row in deps.local.tsv)"
    if not has_folder:
        return f"the {GLTF_SAMPLES_ROW} row of deps.local.tsv names a folder that does not exist: {row}", "gltf samples: NOT exercised"
    if not is_exercised:
        return f"the {GLTF_SAMPLES_ROW} row is set but {GLTF_SAMPLES_TEST} did not import the sample models", "gltf samples: NOT exercised"
    return "", "gltf samples: exercised"


def gltf_samples_check(preset, test_preset, info, samples):
    """Runs the render core tests verbosely once more to see whether the sample models were imported. Returns (failure, note)."""
    is_exercised = False
    if samples is not None:
        code, out = TOOLCHAINS.invoke(preset, with_samples(info, samples, ["ctest", "--preset", test_preset, "-R", GLTF_SAMPLES_TEST, "-V", "--timeout", str(TEST_TIMEOUT_SECONDS)]), ROOT, info, EXTRA_STEP_TIMEOUT_SECONDS)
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
    A file, not -D on the command line: the list holds paths with spaces and passes through cmd.exe and vsdev.cmd."""
    LOGS.mkdir(parents=True, exist_ok=True)
    launcher = ";".join([Path(sys.executable).as_posix(), "-I", MEMORY_CAP_LAUNCHER.as_posix(), "--limit-mb", str(MEMORY_CAP_MB),
                         "--report", memory_cap_report(preset).as_posix(), "--"])
    path = LOGS / f"memory-cap-{preset}.cmake"
    path.write_text(f'set(CMAKE_TEST_LAUNCHER "{launcher}" CACHE STRING "memory cap launcher (Tools/check.py)" FORCE)\n', encoding="utf-8")
    return path


SKIPPED_LINE = re.compile(r"^\s*\d+\s*-\s*(\S+)\s*\((?:Skipped|Not Run)\)", re.MULTILINE)


def skipped_tests(ctest_output):
    """Names of the tests ctest lists under 'The following tests did not run' (exit code 77 = SKIP_RETURN_CODE counts as skipped)."""
    return SKIPPED_LINE.findall(ctest_output)


def registered_tests(preset, info, test_preset=None):
    """The tests of a build folder as ctest --show-only=json-v1 describes them; None when the list cannot be read."""
    code, out = TOOLCHAINS.invoke(preset, ["ctest", "--preset", test_preset or preset, "--show-only=json-v1"], ROOT, info, EXTRA_STEP_TIMEOUT_SECONDS)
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
    return [test["name"] for test in tests
            if test.get("command") and not any(part.endswith(MEMORY_CAP_LAUNCHER.name) for part in test["command"])
            and not UNCAPPED_TESTS.match(test["name"])]


def judge_cap_coverage(preset, tests):
    """The failure text of a test step whose tests do not all run under the memory cap, or "" when they do."""
    if tests is None:
        return f"--- {preset} test: the test list could not be read, so the memory cap of the tests is not confirmed"
    names = uncapped_tests(tests)
    if not names:
        return ""
    return (f"--- {preset} test: {len(names)} test(s) ran without the memory cap (it needs CMake 3.29 or newer, and "
            "${CMAKE_TEST_LAUNCHER} in front of a command that is no target): " + ", ".join(names[:12]) + (" ..." if len(names) > 12 else ""))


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
        gpu_names = gpu_test_names(preset, info) if preset in WINDOWS_PRESETS else set()
        if gpu_names is None:
            gpu_names = set()
            if "gpu" in require:
                code, cell = code or 1, "FAIL"
                text.append(f"--- {preset} test: --require gpu, but the list of GPU tests could not be read (ctest --show-only=json-v1)")
        gpu = [name for name in skipped if name in gpu_names]
        cell = f"PASS+{len(skipped)}SKIP" if code == 0 else cell
        text.append(f"{preset} test: {len(skipped)} skipped ({len(gpu)} gpu): " + ", ".join(skipped[:12]) + (" ..." if len(skipped) > 12 else ""))
        if gpu and "gpu" in require:
            code, cell = code or 1, "FAIL"
            text.append(f"--- {preset} test: --require gpu, but {len(gpu)} GPU test(s) skipped (no adapter, no DXC or no shaders): " + ", ".join(gpu[:12]))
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
    folders = [ROOT / "build" / preset for preset in presets]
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
    return shutil.disk_usage(ROOT).free / 1024 ** 3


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
    build = ROOT / "build" / preset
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
        out += f"\n--- {preset}: the cache names tools outside the pinned Visual Studio ({listing}); deleting build/{preset} and configuring again\n"
        TOOLCHAINS.remove_build_folder(preset)
        code, again = TOOLCHAINS.invoke(preset, arguments, ROOT, info, STEP_TIMEOUT_SECONDS["configure"])
        out += again
        if code != 0:
            return code, out, ""
        foreign, version = TOOLCHAINS.stale_cache_report(preset)
        if foreign:
            listing = "; ".join(f"{name}={path}" for name, path in foreign.items())
            return 1, out + f"\n--- {preset}: tools outside the pinned Visual Studio remain after a clean configure ({listing}); see build/vs-install.txt\n", ""
    return 0, out, f"MSVC {version}" if version else ""


def check_compiler(preset, config, skip, verbose, samples=None, require=(), allow_missing=()):
    """Returns (cells {step: PASS|FAIL|SKIP|n/a}, seconds, failure output text, note, step seconds {step: s})."""
    cells = {step: "SKIP" for step in BUILD_STEPS}
    info = TOOLCHAINS.resolve(preset)
    if not info["found"]:
        # A requested toolchain that is absent is a failure, not a pass-by-omission, unless the run allows it.
        if preset in allow_missing:
            return cells, 0.0, "", f"SKIP (allowed): {info['detail']}", {}
        cells = {step: "MISSING" for step in BUILD_STEPS}
        return cells, 0.0, f"--- {preset}: toolchain missing: {info['detail']} (--allow-missing {preset} to skip it)", f"MISSING: {info['detail']}", {}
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
            # Cross builds: metagen for this machine first, passed to the preset through the environment (toolchains.py).
            is_ready, host_log = TOOLCHAINS.cross_environment(preset, info)
            if is_ready:
                code, out = TOOLCHAINS.invoke(preset, arguments, ROOT, info, STEP_TIMEOUT_SECONDS[step])
                out = host_log + "\n" + out if host_log else out
                if code == 0:
                    code, out, toolchain_note = reconfigure_stale_cache(preset, info, arguments, out)
            else:
                code, out = 1, host_log
        elif step == "build":
            code, out = TOOLCHAINS.invoke(preset, ["cmake", "--build", "--preset", build_preset(preset, config)], ROOT, info, STEP_TIMEOUT_SECONDS[step])
        elif step == "smoke" and preset in ANDROID_PRESETS:
            code, out = generated_catalogue_check(preset)
        elif step in ("test", "manifest") and preset in ANDROID_PRESETS:
            cells[step] = "n/a"
            continue
        elif step == "test":
            # --no-tests=error: ctest exits 0 when nothing is registered (a stale cache with the tests off would read PASS).
            code, out = TOOLCHAINS.invoke(preset, with_samples(info, samples, ["ctest", "--preset", build_preset(preset, config), "-j", str(TEST_JOBS), "--timeout", str(TEST_TIMEOUT_SECONDS), "--no-tests=error"]), ROOT, info, STEP_TIMEOUT_SECONDS[step])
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
                code, dump_texts = judge_wsl_dumps(seen_dumps, [ROOT / "build" / preset], code, f"{preset} test")
                extra_text.extend(dump_texts)  # a failure block prints whole, however many dumps it lists
                log_only = dump_texts
        elif step == "smoke":
            if preset in NO_APPS:
                cells[step] = "n/a"
                continue
            exe = exe_dir(preset, config) / exe_name(preset, "prismlab_editor")
            target = "./" + exe.relative_to(ROOT).as_posix() if wsl or os.name != "nt" else str(exe)
            if not exe.exists():
                code, out = 1, f"{exe} was not built (stale build folder with the apps off? delete it and run again)"
            else:
                code, out = TOOLCHAINS.invoke(preset, [target, "--smoke"], ROOT, info, STEP_TIMEOUT_SECONDS[step])
            if code == 0 and "smoke ok: 3 frames" not in out:
                code = 1
            if wsl:
                code, dump_texts = judge_wsl_dumps(seen_dumps, [ROOT / "build" / preset], code, f"{preset} smoke")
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
            failures.append(f"--- {preset} {step} (last 25 lines; full log build/check-logs/{preset}-{step}.log)\n"
                            + "\n".join(out.strip().splitlines()[-25:]))
            broken = step in ("configure", "build")
        elif verbose:
            print(out)
    note = "; ".join(part for part in (toolchain_note, note) if part)
    return cells, time.time() - start, "\n".join(failures + [t for t in extra_text if not t.startswith("---")]), note, step_seconds


CODEFORMAT_FOLDER = ROOT / "Tools" / "CodeFormat" / "Formatter"  # the formatter inside the CodeFormat submodule (the submodule root also holds the VS Code extension)
CODEFORMAT_EXTENSION = ROOT / "Tools" / "CodeFormat" / "vscode"  # the formatter's VS Code extension, in the same submodule
CODEFORMAT_GCC_TOOLCHAIN = "window" if os.name == "nt" else "linux-gcc"  # the preset of Tools/toolchains.py that has GCC here
# The compilers that can build the formatter, by preset of Tools/toolchains.py; the first one found on this PC is used.
# "folder" and "program" are below CODEFORMAT_FOLDER/build; "configure" and "build" are cmake arguments. The GCC build uses
# the formatter's own "window" preset (GCC and Ninja) in a folder of its own, so the IDE database in build/window stays.
CODEFORMAT_BUILDS = {
    "msvc": {
        "folder": "msvc",
        "program": "msvc/Release/codeformat.exe",
        "configure": ["--preset", "msvc"],
        "build": ["--build", "--preset", "msvc", "--config", "Release"],
    },
    CODEFORMAT_GCC_TOOLCHAIN: {
        "folder": "gate-gcc",
        "program": "gate-gcc/codeformat" + (".exe" if os.name == "nt" else ""),
        # -static on Windows: the program must start without MinGW's DLLs on PATH.
        "configure": ["--preset", "window", "-B", "build/gate-gcc", "-DCMAKE_BUILD_TYPE=Release",
                      *(["-DCMAKE_EXE_LINKER_FLAGS=-static"] if os.name == "nt" else [])],
        "build": ["--build", "build/gate-gcc"],
    },
}


def codeformat_program(preset):
    return CODEFORMAT_FOLDER / "build" / CODEFORMAT_BUILDS[preset]["program"]


def ensure_codeformat():
    """Builds the formatter of the Tools/CodeFormat submodule (Release; MSVC, or GCC where there is no MSVC) once below
    Tools/CodeFormat/Formatter/build, which --clean-after leaves alone; later runs find the executable and build nothing.
    Returns (state, detail, preset): state ok (preset names the entry of CODEFORMAT_BUILDS that was used), skip (no compiler
    to build it with) or fail (the build failed)."""
    # common/ beside the formatter holds headers and a library the formatter is built from.
    sources = [*CODEFORMAT_FOLDER.glob("src/*"), *CODEFORMAT_FOLDER.glob("Tests/*.cpp"), CODEFORMAT_FOLDER / "CMakeLists.txt",
               *CODEFORMAT_FOLDER.parent.glob("common/*")]
    missing = []
    for preset, build in CODEFORMAT_BUILDS.items():
        program = codeformat_program(preset)
        # A binary older than its sources is rebuilt (an old exe once hid a new pass: "unknown pass").
        is_current = program.exists() and all(path.stat().st_mtime <= program.stat().st_mtime for path in sources if path.exists())
        if is_current:
            return "ok", "", preset
        info = TOOLCHAINS.resolve(preset)
        if not info["found"]:
            missing.append(f"{preset}: {info['detail']}")
            continue
        output = ""
        # The formatter looks for doctest two folders up from its own (its default fits a repository that holds it directly under Tools/), so the folder is passed explicitly.
        doctest = f"-DTOOLS_DOCTEST_DIR={(ROOT / 'ThirdParty' / 'doctest').as_posix()}"
        for command in (["cmake", *build["configure"], doctest], ["cmake", *build["build"]]):
            code, out = TOOLCHAINS.invoke(preset, command, CODEFORMAT_FOLDER, info, STEP_TIMEOUT_SECONDS["build"])
            output += out
            if code != 0:
                write_log("codeformat", "build", output)
                return "fail", f"building Tools/CodeFormat/Formatter with {preset} failed (build/check-logs/codeformat-build.log):\n" + "\n".join(output.strip().splitlines()[-15:]), preset
        write_log("codeformat", "build", output)
        return ("ok", "", preset) if program.exists() else ("fail", f"codeformat build finished but {program} is missing", preset)
    return "skip", "codeformat is not built and no compiler is available to build it (" + ", ".join(missing) + ")", None


COMMAND_LINE_LIMIT = 24000  # characters of file names per formatter run: Windows refuses a command line over 32767
SIGNAL_EXIT_BASE = 128  # a shell reports a program killed by signal N as 128 + N; subprocess reports it as -N


def worse_exit_code(first, second):
    """The worse of two tool exit codes: a crash or any failure other than 1 (files differ, findings) beats 1, which beats 0.
    A negative code (killed by a signal, POSIX) counts as 128 + the signal."""
    codes = [code if code >= 0 else SIGNAL_EXIT_BASE - code for code in (first, second)]
    return max(codes, key=lambda code: (code not in (0, 1), code))


def run_in_batches(tool_arguments, files):
    """Runs the formatter over `files` in batches whose command line stays under the OS limit (the gate covers Source/ and the
    tools now, which is too many paths for one command on Windows). Returns (worst exit code, stdout, stderr)."""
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


def format_step(use_codeformat=True):
    if not (ROOT / ".clang-format").exists():
        return None, "no .clang-format"
    files = [str(p) for d in FORMAT_DIRS if (ROOT / d).is_dir() for p in (ROOT / d).rglob("*")
             if p.suffix in FORMAT_SUFFIXES and not any(part in FORMAT_SKIPPED_FOLDERS or part.startswith("build") for part in p.relative_to(ROOT).parts)]
    clang_format = TOOLCHAINS.find_clang_format()
    if use_codeformat:
        # clang-format, then codeformat (long call layout: '(' on its own line). clang-format alone would flag files in that form.
        state, detail, preset = ensure_codeformat()
        if state != "ok":
            return (None if state == "skip" else FORMAT_TOOL_FAILED), detail
        # A PC with Visual Studio is expected to have clang-format; one without may not.
        if not clang_format:
            return (FORMAT_TOOL_FAILED if preset == "msvc" else None), "clang-format not found (codeformat runs it)"
        code, out, err = run_in_batches([str(codeformat_program(preset)), "--check", f"--clang-format={clang_format}"], files)
        listed = out.strip()
        return code, (f"{len(listed.splitlines())} of {len(files)} files need formatting (run codeformat -i --clang-format <file>):\n" + listed
                      if code == 1 else listed + err)
    if not clang_format:
        return None, "clang-format not found"
    code, out, err = run_in_batches([str(clang_format), "--dry-run", "--Werror"], files)
    return code, out + err


def run_limited(command, cwd=None, timeout=EXTRA_STEP_TIMEOUT_SECONDS):
    """Runs a command with a time limit and captured text; a run over the limit kills the whole process tree (cmake, ninja, the
    compilers and tests it started, not just the direct child) and returns code 124 saying so."""
    process = subprocess.Popen(command, cwd=cwd, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, encoding="utf-8",
                               errors="replace", start_new_session=os.name != "nt")  # a process group kill_tree can end
    try:
        out, err = process.communicate(timeout=timeout)
    except subprocess.TimeoutExpired:
        TOOLCHAINS.kill_tree(process)
        try:
            out, err = process.communicate(timeout=30)
        except subprocess.TimeoutExpired:
            out, err = "", ""
        return subprocess.CompletedProcess(command, TOOLCHAINS.EXIT_TIMEOUT, stdout=out or "",
                                           stderr=(err or "") + f"TIMEOUT: killed after {timeout} s ({' '.join(command[:3])} ...)\n")
    except BaseException:  # Ctrl-C does not reach a session of its own: end the tree before passing the exception on
        TOOLCHAINS.kill_tree(process)
        raise
    return subprocess.CompletedProcess(command, process.returncode, stdout=out, stderr=err)


def tools_step(require=()):
    """Unit tests of the in-tree tools that this tree's ctest run does not reach (they would otherwise never run): the codeformat
    golden tests and test_cli.py with the codeformat built by ensure_codeformat, Tools/Style/test_golden.py, the toolchains
    selftest, this script's own selftest, and the VS Code extension's unit tests when Node and its installed dependencies are
    present (with "extension" in `require` their absence fails the step). (metagen_tests run in the test step.) A host that cannot
    build codeformat still runs the parts that do not need it. Returns (code, output): the first line says which parts ran and
    which were skipped, with the reason (partial_status reads that line)."""
    state, detail, preset = ensure_codeformat()
    if state == "fail":
        return 1, detail
    output, code, ran, skipped = "", 0, [], []
    if state == "ok":
        formatter = CODEFORMAT_FOLDER
        build_folder = formatter / "build" / CODEFORMAT_BUILDS[preset]["folder"]
        result = run_limited(["ctest", "--test-dir", str(build_folder), "-C", "Release", "--timeout", str(TEST_TIMEOUT_SECONDS), "--output-on-failure", "--no-tests=error"])
        output += result.stdout + result.stderr
        code += result.returncode != 0
        ran.append("codeformat tests")
        # An empty folder outside the repository as the working directory: codeformat reads the nearest .codeformat at or above
        # it, and these tests expect the default passes, not this repository's settings.
        with tempfile.TemporaryDirectory() as empty_folder:
            result = run_limited([sys.executable, "-I", str(formatter / "tests" / "test_cli.py"), str(codeformat_program(preset))], cwd=empty_folder)
        output += result.stdout + result.stderr
        code += result.returncode != 0
        ran.append("codeformat test_cli.py")
    else:
        # ';' separates the skipped parts in the summary line, so the reason must not hold one.
        skipped.append("codeformat tests and test_cli.py (" + " ".join(detail.replace(";", ",").split()) + ")")
    golden = ROOT / "Tools" / "Style" / "test_golden.py"
    # test_golden.py needs clang-format, not codeformat. A host that can build codeformat must have it too.
    if golden.exists() and state != "ok" and not TOOLCHAINS.find_clang_format():
        skipped.append("style test_golden.py (clang-format not found)")
    elif golden.exists():
        result = run_limited([sys.executable, "-I", str(golden)], cwd=ROOT)
        output += result.stdout + result.stderr
        code += result.returncode != 0
        ran.append("style test_golden.py")
    node = shutil.which("node")
    npm = shutil.which("npm")
    no_extension_tests = ""  # why they cannot run
    if not CODEFORMAT_EXTENSION.is_dir():
        pass  # VS Code extension is not bundled in this checkout
    elif not node or not npm:
        no_extension_tests = "node or npm not on PATH"
    elif not (CODEFORMAT_EXTENSION / "node_modules").is_dir():
        no_extension_tests = "npm install not run in Tools/CodeFormat/vscode"
    if not CODEFORMAT_EXTENSION.is_dir():
        pass
    elif no_extension_tests:
        skipped.append(f"VS Code extension tests ({no_extension_tests})")
    else:
        result = run_limited([npm, "run", "test:unit"], cwd=CODEFORMAT_EXTENSION)
        output += result.stdout + result.stderr
        code += result.returncode != 0
        ran.append("vscode unit tests")
    result = run_limited([sys.executable, "-I", str(ROOT / "Tools" / "toolchains.py"), "selftest"], cwd=ROOT)
    output += result.stdout + result.stderr
    code += result.returncode != 0
    ran.append("toolchains selftest")
    result = run_limited([sys.executable, "-I", str(Path(__file__).resolve()), "--selftest"], cwd=ROOT)
    output += result.stdout + result.stderr
    code += result.returncode != 0
    ran.append("check.py selftest")
    for test_file in ("test_android.py", "test_ohos.py"):
        result = run_limited([sys.executable, "-I", "-m", "unittest", "discover", "-s", str(ROOT / "Tools"), "-p", test_file], cwd=ROOT)
        output += result.stdout + result.stderr
        code += result.returncode != 0
        ran.append(test_file)
    if no_extension_tests and "extension" in require:
        code += 1
        output += f"--require extension: the VS Code extension tests did not run ({no_extension_tests})\n"  # last: in the failure tail
    summary = "ran: " + ", ".join(ran) + ("; skipped: " + "; ".join(skipped) if skipped else "")
    return code, summary + "\n" + output


# Modules whose code must stay data-oriented and lock-free (CONTRIBUTING.md, "Hot modules"): no node-based or type-erased containers, no mutex.
HOT_CONTAINER_DIRS = ("Source/Render", "Source/Core", "Source/Graph", "Source/Scene", "Source/UI", "Source/Undo", "Source/Reflect")
HOT_CONTAINER_BANNED = re.compile(
    r"\bstd\s*::\s*(map|multimap|unordered_map|set|multiset|unordered_set|function|shared_ptr|mutex|recursive_mutex|shared_mutex"
    r"|shared_timed_mutex|timed_mutex|recursive_timed_mutex)\b")
# Cold sites that still use one: the most uses allowed per (file, name), never raised; each goes when its module moves to flat
# tables. A cap, not a file exemption, so a new banned use cannot join an allowed file.
HOT_CONTAINER_MAX_USES = {
    ("Source/Core/StdAllocator.h", "unordered_map"): 1,  # the allocator-aware alias itself
}
RAW_STRING_PREFIXES = ("R", "u8R", "uR", "UR", "LR")
RAW_STRING_DELIMITER_MAX = 16  # the C++ limit


def blank_comments_and_literals(text):
    """text with comments, string literals (raw ones too) and character literals blanked to spaces, newlines kept so line numbers
    stay. A ' between two alphanumerics (1'000, 0x'FF) is a digit separator, not the start of a character literal."""
    out = list(text)
    length = len(text)

    def blank(start, stop):
        for index in range(start, min(stop, length)):
            if out[index] != "\n":
                out[index] = " "

    def quoted_end(start, quote):
        """Index just past the closing quote of the literal opened at start (or at the newline that ends an unclosed one)."""
        j = start + 1
        while j < length and text[j] not in (quote, "\n"):
            j += 2 if text[j] == "\\" else 1
        return min(j + 1, length) if j < length and text[j] == quote else min(j, length)

    i = 0
    while i < length:
        c = text[i]
        if text.startswith("//", i):
            end = text.find("\n", i)
            end = length if end < 0 else end
            blank(i, end)
            i = end
        elif text.startswith("/*", i):
            end = text.find("*/", i + 2)
            end = length if end < 0 else end + 2
            blank(i, end)
            i = end
        elif c == '"':
            start = i
            while start > 0 and (text[start - 1].isalnum() or text[start - 1] == "_"):
                start -= 1
            end = None
            if text[start:i] in RAW_STRING_PREFIXES:
                open_paren = text.find("(", i)
                delimiter = text[i + 1:open_paren] if open_paren >= 0 else None
                if delimiter is not None and len(delimiter) <= RAW_STRING_DELIMITER_MAX and not any(ch in delimiter for ch in ' \n"'):
                    close = text.find(")" + delimiter + '"', open_paren)
                    end = length if close < 0 else close + len(delimiter) + 2
            if end is None:
                end = quoted_end(i, '"')
            blank(i, end)
            i = end
        elif c == "'":
            if i > 0 and text[i - 1].isalnum() and i + 1 < length and text[i + 1].isalnum():
                i += 1  # digit separator
                continue
            end = quoted_end(i, "'")
            blank(i, end)
            i = end
        else:
            i += 1
    return "".join(out)


def hot_container_findings(relative, text):
    """The banned container / mutex uses in one file of a hot module, as "path:line: std::name ..." lines. The first
    HOT_CONTAINER_MAX_USES uses of an allowed (file, name) pass, every use beyond them is flagged."""
    code = blank_comments_and_literals(text)
    found = []
    seen = {}
    for match in HOT_CONTAINER_BANNED.finditer(code):
        name = match.group(1)
        seen[name] = seen.get(name, 0) + 1
        if seen[name] > HOT_CONTAINER_MAX_USES.get((relative, name), 0):
            number = code.count("\n", 0, match.start()) + 1
            found.append(f"{relative}:{number}: std::{name} is banned in hot modules (see CONTRIBUTING.md)")
    return found


def hot_container_report():
    """Lines for every banned container / mutex in the .h/.cpp of the hot modules; test folders are exempt."""
    found = []
    for directory in HOT_CONTAINER_DIRS:
        for path in sorted((ROOT / directory).rglob("*")):
            if path.suffix not in (".h", ".hpp", ".cpp", ".inl") or "Tests" in path.relative_to(ROOT / directory).parts:
                continue
            found += hot_container_findings(path.relative_to(ROOT).as_posix(), path.read_text(encoding="utf-8", errors="replace"))
    return found


def lint_step():
    """Layer check, integration lint, reflected-type lint and comment-name lint (Tools/check_*.py), each with its selftest, the
    include rule (Tools/include_order.py --selftest and --check), the learning-guide links (Tools/check_doc_links.py), the
    banned containers and mutexes of the hot modules, the function-length limit with its baseline, the function-local type ban
    and the anonymous-namespace count. Returns (number of failed parts, output)."""
    output, code = "", 0
    # Every option the documentation promises must be on the parser.
    helped = run_limited([sys.executable, "-I", str(Path(__file__).resolve()), "--help"])
    missing = [name for name in ("--require", "--allow-missing", "--sanitizers", "--compilers") if name not in helped.stdout]
    if helped.returncode != 0 or missing:
        output += f"check --help is missing options {missing} (exit {helped.returncode})\n"
        code += 1
    for script in ("check_layers.py", "check_integration.py", "check_reflected_types.py", "check_comment_identifiers.py", "include_order.py", "window_watch.py", "wsl_crash_dumps.py"):
        result = run_limited([sys.executable, "-I", str(ROOT / "Tools" / script), "--selftest"])
        output += result.stdout + result.stderr
        code += result.returncode != 0
    # The include rule ([header.incl.order]): quoted project and third-party headers, six groups (Tools/include_order.py).
    result = run_limited([sys.executable, "-I", str(ROOT / "Tools" / "include_order.py"), "--check"])
    output += result.stdout + result.stderr
    code += result.returncode != 0
    # The learning guides (Docs/Learn): every link resolves and a link on a code name still finds it at its line.
    result = run_limited([sys.executable, "-I", str(ROOT / "Tools" / "check_doc_links.py")], cwd=ROOT)
    output += result.stdout + result.stderr
    code += result.returncode != 0
    banned = hot_container_report()
    if banned:
        output += "\n".join(banned) + "\n"
        code += 1
    failures, notes, summary = function_report()
    output += "".join(line + "\n" for line in failures + notes) + summary + "\n"
    code += bool(failures)
    state, count, listing = anonymous_namespace_report()
    if state == "ok":
        write_log("lint", "anonymous-namespace", listing)
    is_failed, line = judge_anonymous_namespaces(state, count, listing)
    code += is_failed
    if output and not output.endswith("\n"):
        output += "\n"
    return code, output + line + "\n"  # a line of its own, last: report_lint finds it by its start, and a failure shows in the tail


# Folders whose .cpp files must keep the anonymous namespace outside the named one ([namespace.anonymous] in Docs/Style).
ANONYMOUS_NAMESPACE_DIRS = ("Source", "Tests")
ANONYMOUS_NAMESPACE_PASS = "move-anonymous-namespace"
ANONYMOUS_NAMESPACE_ALLOWED = 70  # .cpp files that still have one inside a named namespace; lower it as they are fixed, never raise it
ANONYMOUS_NAMESPACE_LINE = "anonymous namespaces: "  # starts the line of lint_step that report_lint prints


def anonymous_namespace_report():
    """The .cpp files that have an anonymous namespace inside a named one, found by the codeformat pass of that name in check mode.
    Returns (state, count, text): "ok" with the file list, "skip" (no compiler for codeformat) or "fail" with the reason."""
    state, detail, preset = ensure_codeformat()
    if state != "ok":
        return state, None, detail
    files = [str(p) for d in ANONYMOUS_NAMESPACE_DIRS if (ROOT / d).is_dir() for p in (ROOT / d).rglob("*.cpp")
             if not {"ThirdParty", "thirdparty"} & set(p.relative_to(ROOT).parts)]
    code, out, err = run_in_batches([str(codeformat_program(preset)), "--check", f"--passes={ANONYMOUS_NAMESPACE_PASS}"], files)
    if code not in (0, 1):
        return "fail", None, f"codeformat --passes={ANONYMOUS_NAMESPACE_PASS} failed (exit {code}): {err.strip()[:300]}"
    listed = out.strip()
    return "ok", len(listed.splitlines()) if listed else 0, listed


def judge_anonymous_namespaces(state, count, text):
    """(failed, line to print) for what anonymous_namespace_report found: more files than allowed fails, so the number only goes down."""
    if state != "ok":
        reason = " ".join(text.split())[:300]
        return state == "fail", f"{ANONYMOUS_NAMESPACE_LINE}not counted: {reason}"
    found = f"{ANONYMOUS_NAMESPACE_LINE}{count} .cpp files have one inside a named namespace"
    if count > ANONYMOUS_NAMESPACE_ALLOWED:
        return True, f"{found}, {ANONYMOUS_NAMESPACE_ALLOWED} allowed: move the new one out (list in build/check-logs/lint-anonymous-namespace.log)"
    if count < ANONYMOUS_NAMESPACE_ALLOWED:
        return False, f"{found}: lower ANONYMOUS_NAMESPACE_ALLOWED in Tools/check.py from {ANONYMOUS_NAMESPACE_ALLOWED} to {count}"
    return False, f"{found}, as many as allowed"


# Power of Ten rule 4 / TigerStyle: a function fits on one screen. A function body over FUNCTION_LINES_MAX physical lines (the
# line of its opening brace to the line of its closing brace) fails lint unless Tools/function_length_baseline.tsv lists it, and a
# listed one may not grow past its recorded count. The list only shrinks: lower or drop a row when a function gets shorter
# (python -I Tools/check.py --function-baseline prints the rows of today's tree). Production code only: Tests and Bench folders
# are exempt. The scanner is a brace scanner over code with comments, literals and preprocessor lines blanked, not a C++ parser:
# a constructor whose member-initializer list uses braces, a macro that expands to a function, or #if/#else branches that open
# different braces can be missed or misread; FUNCTION_SCAN_SELFTEST in selftest() pins the cases it does handle.
FUNCTION_SCAN_DIRS = ("Source",)
FUNCTION_SCAN_SUFFIXES = (".h", ".hpp", ".cpp", ".inl")
FUNCTION_SCAN_EXEMPT_PARTS = {"Tests", "Bench", "ThirdParty", "thirdparty"}  # test and benchmark code, vendored code
FUNCTION_LINES_MAX = 100
FUNCTION_LENGTH_BASELINE = ROOT / "Tools" / "function_length_baseline.tsv"
# Function-local struct/class/union definitions in production code: a helper at namespace scope cannot name them, so they keep
# logic inside the function that declares them. Move the type to the file's anonymous namespace. Documented exceptions only:
# {(path, qualified function name): (most local types allowed, reason)}; the counts may shrink, never grow.
LOCAL_TYPE_ALLOWED = {}
SCOPE_KEYWORD = re.compile(r"\b(namespace|struct|class|union|enum)\b")
TYPE_HEAD = re.compile(r"^(?:typedef\s+)?(struct|class|union|enum(?:\s+(?:class|struct))?)\b\s*(?:\[\[[^\]]*\]\]\s*)?(\w*)")
HEAD_PREFIX = re.compile(r"^\s*(?:(?:public|private|protected)\s*:(?!:)\s*|\[\[[^\]]*\]\]\s*)")
HEAD_NAME = re.compile(r"((?:[A-Za-z_]\w*\s*::\s*)*(?:~\s*)?[A-Za-z_]\w*|operator\s*(?:\(\s*\)|[^\s(]+))\s*$")
HEAD_CONTROL_WORDS = {"if", "for", "while", "switch", "catch", "return", "sizeof", "decltype", "alignof", "alignas", "static_assert",
                      "noexcept", "requires", "throw", "__declspec", "__attribute__"}
HEAD_TRAILER = re.compile(r"^(?:\s|const\b|volatile\b|noexcept\b|override\b|final\b|mutable\b|&&?)*$")
# A base clause may hold parenthesised groups nested two deep (Base<decltype(F(1))>), never a ; { or }.
BASE_CLAUSE = r"(?:[^;{}()]|\((?:[^;{}()]|\([^;{}()]*\))*\))*"
LOCAL_TYPE = re.compile(r"(?<![\w:])(enum\s+)?(struct|class|union)\s+(?:\[\[[^\]]*\]\]\s*|alignas\s*\([^()]*\)\s*)*(\w*)\s*"
                        r"(?:final\s*)?(?::(?!:)" + BASE_CLAUSE + r")?\{")
DUPLICATE_MARK = "#"  # the second definition of a name in one file is Name#2, the third Name#3 (#if/#else bodies, overloads)


def strip_preprocessor(code):
    """code with every preprocessor directive (continuation lines included) blanked to spaces, newlines kept."""
    return re.sub(r"^[ \t]*#(?:[^\n]*\\\n)*[^\n]*", lambda m: re.sub(r"[^\n]", " ", m.group(0)), code, flags=re.MULTILINE)


def matching_close(code, start, stop, open_char, close_char):
    """Index of the bracket closing the one at start (or stop - 1 when it never closes)."""
    depth = 0
    for index in range(start, stop):
        if code[index] == open_char:
            depth += 1
        elif code[index] == close_char:
            depth -= 1
            if depth == 0:
                return index
    return stop - 1


def strip_template_heads(head):
    """head without its leading `template <...>` clauses (nested angle brackets included)."""
    while True:
        match = re.match(r"\s*template\s*<", head)
        if not match:
            return head
        depth, index = 0, match.end() - 1
        while index < len(head):
            depth += {"<": 1, ">": -1}.get(head[index], 0)
            if depth == 0:
                break
            index += 1
        head = head[index + 1:]


def top_level_groups(head):
    """(open, close) index pairs of the parenthesised groups of head that are not inside another group."""
    groups, depth, start = [], 0, 0
    for index, char in enumerate(head):
        if char == "(":
            if depth == 0:
                start = index
            depth += 1
        elif char == ")" and depth > 0:
            depth -= 1
            if depth == 0:
                groups.append((start, index))
    return groups


def classify_head(head):
    """What the text before a `{` opens: ("function", qualified name), ("scope", type name or "") for a namespace, a class-like
    type or an extern "C" block (its body is scanned for functions), or (None, "") for anything else (initializers, statements)."""
    head = " ".join(head.split())
    while True:
        stripped = HEAD_PREFIX.sub("", head, count=1)
        if stripped == head:
            break
        head = stripped
    head = strip_template_heads(head).strip()
    plain = re.sub(r"\b(?:alignas|__declspec)\s*\([^()]*\)", "", head)
    type_head = TYPE_HEAD.match(plain)
    if type_head and "(" not in plain:
        return "scope", "" if type_head.group(1).startswith("enum") else type_head.group(2)
    if re.match(r"^(?:inline\s+)?namespace\b|^extern\b", head):
        return "scope", ""
    groups = top_level_groups(head)
    if not groups:
        return None, ""
    trailing_return = "->" in head[groups[0][1] + 1:]  # auto F() -> struct Result { is a function, not a type
    if SCOPE_KEYWORD.search(head[groups[-1][1] + 1:]) and not trailing_return:
        return "scope", ""  # a macro call before a namespace or type: VK_DEFINE_HANDLE(X) namespace render {
    if "=" in head[:groups[0][0]].replace("operator", "", 1) and "operator" not in head[:groups[0][0]]:
        return None, ""  # an initializer: auto x = F(...) { ... } or T table[] = {
    declarator_end = len(head)
    for index in range(groups[0][1] + 1, len(head) - 1):  # constructor initializer list or trailing return type
        if head[index] == ":" and head[index + 1] != ":" and head[index - 1] != ":" and not any(a < index < b for a, b in groups):
            declarator_end = index
            break
        if head.startswith("->", index) and not any(a < index < b for a, b in groups):
            declarator_end = index
            break
    declarator = head[:declarator_end]
    for open_index, close_index in reversed(top_level_groups(declarator)):
        prefix = declarator[:open_index].rstrip()
        trailer = re.sub(r"\b(?:noexcept|requires)\s*\(.*$", "", declarator[close_index + 1:])
        name = HEAD_NAME.search(prefix)
        if name is None or not HEAD_TRAILER.match(trailer):
            continue
        qualified = re.sub(r"\s+", "", name.group(1)) if not name.group(1).startswith("operator") else name.group(1)
        last = qualified.split("::")[-1]
        if last in HEAD_CONTROL_WORDS or (last.isupper() and len(last) > 1):
            return None, ""  # a statement, or a macro call (ALL_CAPS names are macros in this code base)
        return "function", qualified
    return None, ""


def scan_functions(text):
    """[(qualified name, first line, last line, body)] for every function body in the C++ text, found by walking braces of the
    comment/literal/preprocessor-blanked text through namespaces, types and extern blocks (never into function bodies, so a lambda
    is part of its function). Names of member functions defined in their class carry the class: Type::Function."""
    code = strip_preprocessor(blank_comments_and_literals(text))
    found = []

    def scan(start, stop, scope):
        index, head_start = start, start
        while index < stop:
            char = code[index]
            if char in ";}":
                head_start = index + 1
            elif char == "{":
                end = matching_close(code, index, stop, "{", "}")
                kind, name = classify_head(code[head_start:index])
                if kind == "function":
                    qualified = name if "::" in name or not scope else "::".join(scope + [name])
                    found.append((qualified, code.count("\n", 0, index) + 1, code.count("\n", 0, end) + 1, code[index:end + 1]))
                elif kind == "scope":
                    scan(index + 1, end, scope + [name] if name else scope)
                head_start = end + 1
                index = end
            index += 1

    scan(0, len(code), [])
    return found


def local_type_names(body):
    """Names of the struct/class/union types defined inside a function body ("(unnamed)" for an anonymous one); enums are fine."""
    return [match.group(3) or "(unnamed)" for match in LOCAL_TYPE.finditer(body[1:]) if not match.group(1)]


# Control-flow nesting (Linux kernel coding style: "if you need more than 3 levels of indentation, you're screwed anyway"; Power of
# Ten rule 1 in spirit): inside a function body, braces opened by if / else / for / while / do / switch may nest at most
# MAX_CONTROL_NESTING deep. Flatten deeper pyramids with early return / continue and focused helpers. Plain blocks, case blocks,
# lambda bodies and initializer braces add no level (a lambda's own control flow counts on top of where it is written).
# Braceless statements add no level either: the rule measures brace-delimited blocks. Documented exceptions only:
# {(path, qualified function name): (deepest nesting allowed, reason)}; the depths may shrink, never grow.
MAX_CONTROL_NESTING = 3
CONTROL_NESTING_ALLOWED = {}
CONTROL_HEAD = re.compile(r"(?:else\s+)?(?:if(?:\s+constexpr)?|for|while|switch)\s*\(")
CONTROL_LABEL = re.compile(r"^(?:default|[A-Za-z_]\w*)\s*:(?!:)\s*")
CONTROL_ATTRIBUTES = re.compile(r"(?:\s*\[\[[^\]]*\]\])+\s*$")  # if (x) [[likely]] {


def strip_leading_label(head):
    """Strip one leading `case <expr>:`, `default:`, or `<label>:` prefix, respecting `::` and ternary `? ... :`."""
    if head.startswith(("else", "do")):
        return None
    if re.match(r"^case\b", head):
        depth, i, n = 0, 4, len(head)
        while i < n:
            c = head[i]
            if c == "?":
                depth += 1
            elif c == ":":
                if i + 1 < n and head[i + 1] == ":":
                    i += 2
                    continue
                if depth == 0:
                    return head[i + 1:].lstrip()
                depth -= 1
            i += 1
        return None
    match = CONTROL_LABEL.match(head)
    return head[match.end():] if match else None


def is_control_head(head):
    """True when the text between the previous statement and a `{` opens an if / else / for / while / do / switch block. A chain
    of braceless heads (if (a) for (b) {) is one block: the brace belongs to the last head."""
    head = CONTROL_ATTRIBUTES.sub("", " ".join(head.split()))
    while True:
        stripped = strip_leading_label(head)
        if stripped is None:
            break
        head = stripped
    if head in ("else", "do"):
        return True
    if not head:
        return False  # a plain block or a case block
    while head:
        match = CONTROL_HEAD.match(head)
        if not match:
            return False
        close = matching_close(head, match.end() - 1, len(head), "(", ")")
        if head[close] != ")":
            return False
        head = head[close + 1:].strip()
    return True


def control_nesting(body):
    """(deepest control-flow nesting, line offset of the brace that reaches it from the body's first line) of a function body as
    scan_functions returns it (comments, literals and directives blanked, starting at its `{`). Braces inside an open parenthesis
    (Foo{1} in a condition, a lambda passed as an argument) never end the head of the statement around them."""
    deepest = [0, 0]

    def walk(start, stop, depth):
        index, head_start, parens = start, start, 0
        while index < stop:
            char = body[index]
            if char == "(":
                parens += 1
            elif char == ")":
                parens = max(parens - 1, 0)
            elif char in ";}" and parens == 0:
                head_start = index + 1
            elif char == "{":
                end = matching_close(body, index, stop, "{", "}")
                inner = depth
                if parens == 0 and is_control_head(body[head_start:index]):
                    inner = depth + 1
                    if inner > deepest[0]:
                        deepest[:] = [inner, body.count("\n", 0, index)]
                walk(index + 1, end, inner)
                if parens == 0:
                    head_start = end + 1
                index = end
            index += 1

    walk(1, len(body) - 1, 0)
    return tuple(deepest)


def judge_control_nesting(rows, allowed):
    """(failures, notes) for function rows: a function nesting control flow deeper than MAX_CONTROL_NESTING (or than its
    CONTROL_NESTING_ALLOWED depth) fails; an allowance that is now too generous is a note asking to lower or drop it."""
    failures, notes, deepest = [], [], {}
    for path, name, _, first, _, nesting in rows:
        depth, offset = nesting
        key = (path, name)
        deepest[key] = max(depth, deepest.get(key, 0))
        limit = max(MAX_CONTROL_NESTING, allowed.get(key, (0, ""))[0])
        if depth > limit:
            failures.append(f"{path}:{first + offset}: {name} nests control flow {depth} deep, over the {MAX_CONTROL_NESTING}-level"
                            " limit: flatten it with early return / continue or a helper")
    for key, (depth, _) in sorted(allowed.items()):
        if deepest.get(key, 0) < depth:
            notes.append(f"{key[0]}: {key[1]} nests {deepest.get(key, 0)} deep now: lower or drop its CONTROL_NESTING_ALLOWED entry")
    return failures, notes


def function_scan_paths(root=None):
    """The production C++ files the function rules read: FUNCTION_SCAN_DIRS without FUNCTION_SCAN_EXEMPT_PARTS."""
    root = ROOT if root is None else root
    for directory in FUNCTION_SCAN_DIRS:
        for path in sorted((root / directory).rglob("*")):
            if path.suffix in FUNCTION_SCAN_SUFFIXES and not FUNCTION_SCAN_EXEMPT_PARTS & set(path.relative_to(root).parts):
                yield path


def function_rows(files):
    """[(path, qualified name, line count, first line, local type names, (control nesting, line offset))] for every function of
    {relative path: text}. A name
    defined more than once in a file (overloads, #if/#else bodies) gets DUPLICATE_MARK and its ordinal from the second definition
    on, so each definition has its own baseline row and a short one never borrows a long one's allowance."""
    rows = []
    for relative, text in files.items():
        seen = {}
        for name, first, last, body in scan_functions(text):
            seen[name] = seen.get(name, 0) + 1
            identity = name if seen[name] == 1 else f"{name}{DUPLICATE_MARK}{seen[name]}"
            rows.append((relative, identity, last - first + 1, first, local_type_names(body), control_nesting(body)))
    return rows


def read_function_baseline(text):
    """{(path, qualified name): most lines allowed} from the tab-separated baseline (path, name, lines; # starts a comment)."""
    baseline = {}
    for line in text.splitlines():
        if line.strip() and not line.startswith("#"):
            path, name, lines = line.split("\t")
            baseline[(path, name)] = int(lines)
    return baseline


def format_function_baseline(rows):
    """The baseline file text for rows: every function over FUNCTION_LINES_MAX at its current count, longest first."""
    longest = {}
    for path, name, lines, *_ in rows:
        if lines > FUNCTION_LINES_MAX:
            longest[(path, name)] = max(lines, longest.get((path, name), 0))
    header = (f"# Functions over {FUNCTION_LINES_MAX} lines that existed before the limit (Tools/check.py lint). A listed function may\n"
              "# not grow past its count; lower a count when the function shrinks and drop the row when it fits. Never add rows.\n")
    return header + "".join(f"{path}\t{name}\t{lines}\n" for (path, name), lines in
                            sorted(longest.items(), key=lambda item: (-item[1], item[0])))


def judge_functions(rows, baseline, local_allowed):
    """(failures, notes) for function rows: a function over FUNCTION_LINES_MAX that the baseline does not list or that grew past
    its row fails, a function-local type beyond its LOCAL_TYPE_ALLOWED count fails; a baseline row that is now too generous (the
    function shrank, fits or is gone) is a note asking to lower it."""
    failures, notes, longest, local_counts = [], [], {}, {}
    for path, name, lines, first, local_types, *_ in rows:
        key = (path, name)
        longest[key] = max(lines, longest.get(key, 0))
        if lines > FUNCTION_LINES_MAX:
            allowed = baseline.get(key)
            if allowed is None:
                failures.append(f"{path}:{first}: {name} is {lines} lines, over the {FUNCTION_LINES_MAX}-line limit: split it")
            elif lines > allowed:
                failures.append(f"{path}:{first}: {name} grew to {lines} lines, its baseline allows {allowed}: shrink it")
        for type_name in local_types:
            local_counts[key] = local_counts.get(key, 0) + 1
            if local_counts[key] > local_allowed.get(key, (0, ""))[0]:
                failures.append(f"{path}:{first}: {name} defines the local type {type_name}: move it to the anonymous namespace")
    for key, allowed in sorted(baseline.items()):
        current = longest.get(key)
        if current is None or current <= FUNCTION_LINES_MAX:
            notes.append(f"{key[0]}: {key[1]} is gone or fits now: drop its row from {FUNCTION_LENGTH_BASELINE.name}")
        elif current < allowed:
            notes.append(f"{key[0]}: {key[1]} shrank to {current} lines: lower its row in {FUNCTION_LENGTH_BASELINE.name} from {allowed}")
    return failures, notes


def function_report(root=None):
    """(failures, notes, summary line) of the function-length, local-type and control-nesting rules over today's tree."""
    root = ROOT if root is None else root
    files = {path.relative_to(root).as_posix(): path.read_text(encoding="utf-8", errors="replace") for path in function_scan_paths(root)}
    rows = function_rows(files)
    baseline_path = root / FUNCTION_LENGTH_BASELINE.relative_to(ROOT)
    baseline = read_function_baseline(baseline_path.read_text(encoding="utf-8")) if baseline_path.is_file() else {}
    failures, notes = judge_functions(rows, baseline, LOCAL_TYPE_ALLOWED)
    nesting_failures, nesting_notes = judge_control_nesting(rows, CONTROL_NESTING_ALLOWED)
    failures, notes = failures + nesting_failures, notes + nesting_notes
    over = sum(1 for row in rows if row[2] > FUNCTION_LINES_MAX)
    summary = (f"functions: {len(rows)} in {len(files)} files, {over} over {FUNCTION_LINES_MAX} lines ({len(baseline)} baseline rows), "
               f"{sum(len(row[4]) for row in rows)} function-local types, deepest control nesting {max((row[5][0] for row in rows), default=0)}"
               f" (limit {MAX_CONTROL_NESTING}, {len(CONTROL_NESTING_ALLOWED)} allowed deeper)")
    return failures, notes, summary


def find_spirv_val():
    """spirv-val from the Vulkan SDK ($VULKAN_SDK/Bin) or PATH; None when not installed."""
    return tool_common.find_vulkan_tool("spirv-val")


def requires_blobs(preset, cells, require, skip):
    """Whether the spirv step must find blobs of this preset: with --require dxc, a Windows preset that was built (or, with the
    build step skipped, has a build folder)."""
    if "dxc" not in require or preset not in WINDOWS_PRESETS:
        return False
    return cells["build"] == "PASS" or ("build" in skip and (ROOT / "build" / preset).is_dir())


def spirv_problems(tool, blob_counts, required):
    """Why the validation that the `required` presets ask for cannot happen: one line per reason, none when nothing is missing."""
    if not required:
        return []
    problems = [] if tool else ["--require dxc: spirv-val not found (install the Vulkan SDK, set VULKAN_SDK, or put spirv-val on PATH)"]
    return problems + [f"--require dxc: {preset} was built but holds no .spv files" for preset in required if not blob_counts.get(preset)]


def spirv_step(presets, config, required=()):
    """spirv-val on every .spv that compile_shaders.py wrote into the build folders of `presets` (SPIR-V target env from the
    '// shader: ... vulkan1.3' header lines of Source/Render/Shaders). SKIP with a reason without the Vulkan SDK or without blobs,
    except that a preset in `required` makes both a failure."""
    tool = find_spirv_val()
    blobs_of = {preset: sorted((ROOT / "build" / preset).glob(f"**/{config}/shaders/*.spv")) for preset in presets if preset not in ANDROID_PRESETS}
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
    """SKIP for a None code, PASS for 0; format differences are a WARN unless --enforce-format, which also fails a format step that
    checked nothing; everything else FAIL."""
    if code is None:
        return "FAIL" if name == "format" and options is not None and options.enforce_format else "SKIP"
    if code == 0:
        return "PASS"
    if name == "tidy" and code == 1:
        return "WARN"
    return "WARN" if name == "format" and code == 1 and not options.enforce_format else "FAIL"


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
    # Files that differ are a WARN by default;
    # --enforce-format makes them a FAIL. A formatter that cannot be built is always a FAIL.
    if status == "WARN":
        return ["format: " + out.strip().splitlines()[0].replace("need formatting", "differ") + " (not enforced; --enforce-format fails the run)"]
    return [failure_tail("format", out)] if status == "FAIL" else []


def report_lint(status, out):
    texts = ["lint: " + line for line in out.splitlines() if line.startswith(ANONYMOUS_NAMESPACE_LINE)]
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
    built preset (build/<preset>/compile_commands.json). SKIP without clang-tidy or a database; findings exit 1 (a WARN)."""
    llvm = TOOLCHAINS.find_llvm()
    exe = (shutil.which("clang-tidy", path=str(llvm)) if llvm else None) or shutil.which("clang-tidy")
    if not exe:
        return None, "clang-tidy not found"
    databases = [ROOT / "build" / preset for preset in presets if (ROOT / "build" / preset / "compile_commands.json").exists()]
    if not databases:
        return None, "no build/<preset>/compile_commands.json (run a build first)"
    files = [str(p) for d in TIDY_DIRS if (ROOT / d).is_dir() for p in (ROOT / d).rglob("*.cpp")]
    code, out, err = run_in_batches([exe, "--quiet", "--warnings-as-errors=*", "-p", str(databases[0])], files)
    return code, out + err


def sanitizers_step():
    dumps_before = WSL_DUMPS.list_dumps(WSL_DUMPS.dump_folder())
    result = run_limited([sys.executable, "-I", str(ROOT / "Tools" / "sanitize.py")], cwd=ROOT, timeout=SANITIZER_STEP_TIMEOUT_SECONDS)
    code, out = result.returncode, result.stdout + result.stderr
    if os.name == "nt":  # sanitize.py runs its Linux presets through WSL; elsewhere there is no dump folder to judge
        folders = [ROOT / "build" / preset for preset in TOOLCHAINS.SANITIZER_PRESETS]
        code, dump_texts = judge_wsl_dumps(dumps_before, folders, code, "sanitizers")
        out = "\n".join([out, *dump_texts])
    return code, out


def function_rule_expectations():
    """(name, found, expected) cases of the function-length, local-type and control-nesting rules for selftest(): what the brace scanner must see
    as a function (templates, members, constructors, macros, extern blocks, lambdas), what counts as a local type, the baseline
    judgement and the exempt folders."""
    def body(lines):
        return "void F()\n{\n" + "\tx();\n" * (lines - 2) + "}\n"

    def names(text):
        return [name for name, _, _, _ in scan_functions(text)]

    def lengths(text):
        return [last - first + 1 for _, first, last, _ in scan_functions(text)]

    def local_types(text):
        return [name for _, _, _, function_body in scan_functions(text) for name in local_type_names(function_body)]

    def judge(rows, baseline, allowed=None):
        failures, notes = judge_functions(rows, baseline, allowed or {})
        return len(failures), len(notes)

    def nesting(statements):
        return [control_nesting(function_body) for _, _, _, function_body in scan_functions("void F()\n{\n" + statements + "\n}\n")]

    def judge_nesting(depth, allowed=None):
        failures, notes = judge_control_nesting([("Source/A.cpp", "F", 9, 1, [], (depth, 2))], allowed or {})
        return len(failures), len(notes)

    long_row = ("Source/A.cpp", "F", FUNCTION_LINES_MAX + 1, 3, [])
    with tempfile.TemporaryDirectory() as folder:
        root = Path(folder)
        for relative in ("Source/X/Tests/A.cpp", "Source/X/Bench/B.cpp", "Source/X/C.cpp", "Source/X/D.txt"):
            (root / relative).parent.mkdir(parents=True, exist_ok=True)
            (root / relative).write_text("", encoding="utf-8")
        scanned = [path.relative_to(root).as_posix() for path in function_scan_paths(root)]
    return (
        ("a body is counted from its opening to its closing brace line", lengths(body(7)), [7]),
        ("a template function is a function", names("template <class T, typename U>\nT Get(T value)\n{\n\treturn value;\n}\n"), ["Get"]),
        ("a member defined in its class carries the class", names("struct Box\n{\npublic:\n\tint Size() const\n\t{\n\t\treturn 1;\n\t}\n};\n"),
         ["Box::Size"]),
        ("an out-of-line member keeps its qualified name", names("void Box::Grow(int a)\n{\n}\n"), ["Box::Grow"]),
        ("a constructor with an initializer list", names("Box::Box(int a) : m_A(a), m_B(F(a))\n{\n}\n"), ["Box::Box"]),
        ("a macro call before a namespace is not a function", names("VK_DEFINE_HANDLE(X)\nnamespace render\n{\nvoid F()\n{\n}\n}\n"), ["F"]),
        ("an ALL_CAPS macro with a brace body is not a function", names("META_STRUCT(Foo)\n{\n\tint a;\n};\n"), []),
        ("an initializer is not a function", names("const int TABLE[] = { F(1), 2 };\nauto g = [](int a) { return a; };\n"), []),
        ("functions inside extern \"C\" are found", names('extern "C"\n{\nvoid F()\n{\n}\n}\n'), ["F"]),
        ("braces in strings, comments and directives do not count",
         lengths('#define OPEN {\nvoid F()\n{\n\tconst char* a = "{";\n\t// }\n\tchar b = \'}\';\n}\n'), [5]),
        ("a lambda stays part of its function", names("void F()\n{\n\tauto g = []() {\n\t\treturn 1;\n\t};\n}\n"), ["F"]),
        ("a trailing return type naming a struct is a function",
         names("auto F() -> struct Result\n{\n\tstruct Local\n\t{\n\t};\n\treturn {};\n}\n"), ["F"]),
        ("a local struct under a trailing struct return type is found",
         local_types("auto F() -> struct Result\n{\n\tstruct Local\n\t{\n\t};\n\treturn {};\n}\n"), ["Local"]),
        ("noexcept and a trailing return type", names("auto F(int a) noexcept -> int\n{\n\treturn a;\n}\n"), ["F"]),
        ("an operator is a function", names("bool operator==(A a, A b)\n{\n\treturn true;\n}\n"), ["operator=="]),
        ("an aligned struct is a scope", names("struct alignas(16) Box\n{\n\tvoid F()\n\t{\n\t}\n};\n"), ["Box::F"]),
        ("a local struct is found", local_types("void F()\n{\n\tstruct Local\n\t{\n\t\tint a;\n\t};\n}\n"), ["Local"]),
        ("a local class with a base is found", local_types("void F()\n{\n\tclass D final : public Base\n\t{\n\t};\n}\n"), ["D"]),
        ("a local struct with decltype in its base is found",
         local_types("void F()\n{\n\tstruct Local : Base<decltype(G(1))>\n\t{\n\t};\n}\n"), ["Local"]),
        ("an unnamed local struct is found", local_types("void F()\n{\n\tstruct\n\t{\n\t\tint a;\n\t} pair;\n}\n"), ["(unnamed)"]),
        ("a struct inside a lambda is found", local_types("void F()\n{\n\tauto g = []() {\n\t\tunion U\n\t\t{\n\t\t};\n\t};\n}\n"), ["U"]),
        ("a local enum class is fine", local_types("void F()\n{\n\tenum class Mode\n\t{\n\t\tA\n\t};\n}\n"), []),
        ("an elaborated type name is fine", local_types('void F()\n{\n\tstruct stat info;\n\tstat("x", &info);\n}\n'), []),
        ("a struct named in a string is fine", local_types('void F()\n{\n\tconst char* a = "struct X { };";\n}\n'), []),
        ("a struct at namespace scope is fine", local_types("struct Box\n{\n\tint a;\n};\nvoid F()\n{\n}\n"), []),
        ("a function at the limit passes", judge([("Source/A.cpp", "F", FUNCTION_LINES_MAX, 1, [])], {}), (0, 0)),
        ("a new function over the limit fails", judge([long_row], {}), (1, 0)),
        ("a listed function at its count passes", judge([long_row], {("Source/A.cpp", "F"): FUNCTION_LINES_MAX + 1}), (0, 0)),
        ("a listed function that grew fails", judge([long_row], {("Source/A.cpp", "F"): FUNCTION_LINES_MAX}), (1, 0)),
        ("a listed function that shrank asks to lower its row", judge([long_row], {("Source/A.cpp", "F"): FUNCTION_LINES_MAX + 9}), (0, 1)),
        ("a listed function that is gone asks to drop its row", judge([], {("Source/A.cpp", "G"): 300}), (0, 1)),
        ("a local type fails", judge([("Source/A.cpp", "F", 9, 1, ["Local"])], {}), (1, 0)),
        ("an allowed local type passes", judge([("Source/A.cpp", "F", 9, 1, ["Local"])], {}, {("Source/A.cpp", "F"): (1, "why")}), (0, 0)),
        ("a local type beyond its allowance fails",
         judge([("Source/A.cpp", "F", 9, 1, ["A", "B"])], {}, {("Source/A.cpp", "F"): (1, "why")}), (1, 0)),
        ("repeated definitions get their own identity",
         [row[1] for row in function_rows({"Source/A.cpp": body(3) + body(4) + "void G()\n{\n}\n" + body(5)})], ["F", "F#2", "G", "F#3"]),
        ("a short repeat does not inherit a long definition's row",
         judge([long_row, ("Source/A.cpp", "F#2", FUNCTION_LINES_MAX + 1, 9, [])], {("Source/A.cpp", "F"): FUNCTION_LINES_MAX + 1}), (1, 0)),
        ("the baseline round-trips", read_function_baseline(format_function_baseline([long_row, ("Source/A.cpp", "G", 5, 9, [])])),
         {("Source/A.cpp", "F"): FUNCTION_LINES_MAX + 1}),
        ("Tests and Bench folders are exempt", scanned, ["Source/X/C.cpp"]),
        ("no control flow is depth 0", nesting("int a = 1;\n{\n\ta = 2;\n}"), [(0, 0)]),
        ("if / for / while / switch nest, the line is the deepest brace's",
         nesting("if (a)\n{\nfor (;;)\n{\nwhile (b)\n{\nswitch (c)\n{\n}\n}\n}\n}"), [(4, 8)]),
        ("an else-if chain stays one level", nesting("if (a) { } else if (b) { } else { if (c) { } }"), [(2, 1)]),
        ("do-while nests", nesting("do { if (a) { } } while (b);"), [(2, 1)]),
        ("case blocks and plain blocks add no level", nesting("switch (a) { case B::C: { if (b) { } break; } default: { { } } }"), [(2, 1)]),
        ("a labelled if is control", nesting("switch (a) { case 1: if (b) { } }"), [(2, 1)]),
        ("a ternary case label followed by if is control", nesting("switch (a) { case f ? 1 : 2: if (b) { } }"), [(2, 1)]),
        ("braces in a condition are not blocks", nesting("if (a == T{1}) { for (int v : {1, 2}) { } }"), [(2, 1)]),
        ("a lambda's control flow counts on top", nesting("if (a) { auto g = [] { if (b) { } }; }"), [(2, 1)]),
        ("a lambda argument's control flow counts on top", nesting("for (;;) { G([&] { while (x) { } }); }"), [(2, 1)]),
        ("a braceless chain is one level", nesting("if (a) for (;;) { }"), [(1, 1)]),
        ("initializer braces are not blocks", nesting("int t[] = { 1, 2 };\nFoo f{ 3 };\nreturn Foo{ 4 };"), [(0, 0)]),
        ("if constexpr and [[likely]] are control", nesting("if constexpr (A) { if (b) [[likely]] { } }"), [(2, 1)]),
        ("control flow in a comment or string does not count", nesting('// if (a) {\nconst char* s = "for (;;) {";'), [(0, 0)]),
        ("nesting at the limit passes", judge_nesting(MAX_CONTROL_NESTING), (0, 0)),
        ("nesting over the limit fails", judge_nesting(MAX_CONTROL_NESTING + 1), (1, 0)),
        ("an allowed deeper nesting passes", judge_nesting(MAX_CONTROL_NESTING + 1, {("Source/A.cpp", "F"): (MAX_CONTROL_NESTING + 1, "why")}), (0, 0)),
        ("nesting beyond its allowance fails", judge_nesting(MAX_CONTROL_NESTING + 2, {("Source/A.cpp", "F"): (MAX_CONTROL_NESTING + 1, "why")}), (1, 0)),
        ("an allowance that is too generous asks to lower it",
         judge_nesting(MAX_CONTROL_NESTING, {("Source/A.cpp", "F"): (MAX_CONTROL_NESTING + 1, "why")}), (0, 1)),
    )


def selftest():
    """Judgements of this script on synthetic results: no build and no child process. Returns the exit code."""
    skipped = [(None, "x"), (None, "y")]
    expectations = (
        ("a skipped part does not hide a passed one", merge_step_results([(0, "a"), (None, "b")]), (0, "a")),
        ("one failed part fails the step", merge_step_results([(0, "a"), (1, "c")])[0], 1),
        ("all parts skipped keep the last reason", merge_step_results(skipped), (None, "y")),
        ("no result code reads SKIP", step_status("format", None, None), "SKIP"),
        ("a pass with skipped parts is not a plain PASS", partial_status("PASS", "ran: a; skipped: b (no x); c\nlog"), "PASS+2SKIP"),
        ("a pass with every part run reads PASS", partial_status("PASS", "ran: a, b\nlog; skipped: in a log line"), "PASS"),
        ("a failure with skipped parts stays FAIL", partial_status("FAIL", "ran: a; skipped: b"), "FAIL"),
        ("an enforced format check that checked nothing fails", step_status("format", None, argparse.Namespace(enforce_format=True)), "FAIL"),
        ("files that differ are a WARN", step_status("format", 1, argparse.Namespace(enforce_format=False)), "WARN"),
        ("a crashed batch beats files that differ", worse_exit_code(1, -11), 139),
        ("a crash stays after a clean batch", worse_exit_code(139, 0), 139),
        ("files that differ beat a clean batch", worse_exit_code(0, 1), 1),
        ("a tool failure beats files that differ", worse_exit_code(2, 1), 2),
        ("no sample row is a note", judge_gltf_samples("", False, False)[0], ""),
        ("a sample row without its folder fails", bool(judge_gltf_samples("x", False, False)[0]), True),
        ("samples that were not imported fail", bool(judge_gltf_samples("x", True, False)[0]), True),
        ("imported samples pass", judge_gltf_samples("x", True, True), ("", "gltf samples: exercised")),
        ("more anonymous namespaces than allowed fail", judge_anonymous_namespaces("ok", ANONYMOUS_NAMESPACE_ALLOWED + 1, "")[0], True),
        ("the allowed number passes", judge_anonymous_namespaces("ok", ANONYMOUS_NAMESPACE_ALLOWED, "")[0], False),
        ("a failed count fails", judge_anonymous_namespaces("fail", None, "crash")[0], True),
        ("no formatter is a note", judge_anonymous_namespaces("skip", None, "no compiler")[0], False),
        ("nothing required, nothing missing", spirv_problems(None, {}, []), []),
        ("a required preset without blobs or spirv-val has two reasons", len(spirv_problems(None, {"msvc": 0}, ["msvc"])), 2),
        ("a required preset with blobs", spirv_problems("spirv-val", {"msvc": 3}, ["msvc"]), []),
        ("a built Windows preset needs blobs under --require dxc", requires_blobs("msvc", {"build": "PASS"}, {"dxc"}, set()), True),
        ("a failed build needs none", requires_blobs("msvc", {"build": "FAIL"}, {"dxc"}, set()), False),
        ("only tests without the launcher are named",
         uncapped_tests([{"name": "a", "command": ["py", "/t/test_memory_cap.py", "--", "x"]}, {"name": "b", "command": ["cmake", "-P", "s"]},
                         {"name": "not_built"}, {"name": "engine_jobs_natvis", "command": ["py"]}]), ["b"]),
        ("a map in a hot module is flagged", hot_container_findings("Source/Core/X.h", "std::map<int, int> m;\n"),
         ["Source/Core/X.h:1: std::map is banned in hot modules (see CONTRIBUTING.md)"]),
        ("a mutex is flagged on its own line", len(hot_container_findings("Source/UI/X.cpp", "int a;\nstd::mutex m;\n")), 1),
        ("a comment or a string naming one is not", hot_container_findings("Source/UI/X.cpp", '// std::function\nchar* a = "std::set";\n/* std::mutex */\n'), []),
        ("an allowed cold site passes", hot_container_findings("Source/Core/StdAllocator.h", "std::unordered_map<int, int> m;\n"), []),
        ("a use beyond the cap in an allowed file is flagged",
         hot_container_findings("Source/Core/StdAllocator.h", "std::unordered_map<int, int> m;\nstd::unordered_map<int, int> n;\n"),
         ["Source/Core/StdAllocator.h:2: std::unordered_map is banned in hot modules (see CONTRIBUTING.md)"]),
        ("another container in an allowed file is flagged", len(hot_container_findings("Source/Render/GltfImport.cpp", "std::set<int> s;\n")), 1),
        ("whitespace inside std :: mutex is seen", len(hot_container_findings("Source/UI/X.cpp", "std :: mutex m;\n")), 1),
        ("a name split over lines is seen", hot_container_findings("Source/UI/X.cpp", "int a;\nstd\n::\nmutex m;\n"),
         ["Source/UI/X.cpp:2: std::mutex is banned in hot modules (see CONTRIBUTING.md)"]),
        ("a digit separator does not hide a mutex", len(hot_container_findings("Source/UI/X.cpp", "int a = 1'000; std::mutex x; auto b = 2'000;\n")), 1),
        ("a char literal is still blanked", hot_container_findings("Source/UI/X.cpp", "char a = '\"'; char b = 'x'; // std::mutex\n"), []),
        ("a raw string naming one is not flagged", hot_container_findings("Source/UI/X.cpp", 'auto a = R"x(std::mutex ")" std::set)x"; int b;\n'), []),
        ("code after a raw string is still seen", len(hot_container_findings("Source/UI/X.cpp", 'auto a = R"(std::map)"; std::mutex m;\n')), 1),
        ("shared_timed_mutex is flagged", len(hot_container_findings("Source/UI/X.cpp", "std::shared_timed_mutex m;\n")), 1),
        ("recursive_timed_mutex is flagged", len(hot_container_findings("Source/UI/X.cpp", "std::recursive_timed_mutex m;\n")), 1),
        ("an unreadable test list is a failure", bool(judge_cap_coverage("msvc", None)), True),
        *function_rule_expectations(),
    )
    failures = 0
    for name, found, expected in expectations:
        if found != expected:
            print(f"selftest failed: {name}: {found!r}, expected {expected!r}")
            failures += 1
    print("check selftest: " + ("failed" if failures else "ok"))
    return 1 if failures else 0


def main():
    # Captured tool output can hold characters the console code page lacks (a check mark from a test runner crashed the summary under cp1252).
    for stream in (sys.stdout, sys.stderr):
        stream.reconfigure(errors="replace")
    parser = argparse.ArgumentParser(description="PrismLab check")
    parser.add_argument("--fast", action="store_true",
                        help="iteration run: one compiler (msvc on Windows, linux-gcc elsewhere), format stays")
    parser.add_argument("--clean-after", action="store_true",
                        help="delete each preset's build folder after all its steps passed (long matrices on a nearly full disk)")
    parser.add_argument("--compilers", default=None, help="default: window on Windows, linux-gcc elsewhere; with --fast: msvc / linux-gcc")
    parser.add_argument("--config", default="Debug")
    parser.add_argument("--skip", default="")
    parser.add_argument("--enforce-format", action="store_true",
                        help="a file that differs from the formatter's output fails the run (default: reported as WARN, exit code unchanged)")
    parser.add_argument("--format-clang-only", action="store_true",
                        help="check formatting with clang-format alone; the default is clang-format then codeformat (Tools/CodeFormat)")
    parser.add_argument("--require", default=None,
                        help="capabilities whose skip fails the run: gpu (a skipped GPU test on a Windows preset), dxc (no DXC at build time, "
                             "no spirv-val or SPIR-V blobs), extension (the VS Code extension tests cannot run); 'none' for nothing. "
                             "Default: all of them with --compilers all, else none")
    parser.add_argument("--allow-missing", default="",
                        help="comma list of presets that may be absent without failing (they print SKIP); any other requested but missing toolchain fails")
    parser.add_argument("--sanitizers", action="store_true",
                        help="also run Tools/sanitize.py (ASan/UBSan/TSan on the stress and fuzz tests); slow, so never part of a default run")
    parser.add_argument("--tidy", action="store_true",
                        help="also run clang-tidy with .clang-tidy over Source/ (needs a built preset's compile_commands.json); findings are a WARN")
    parser.add_argument("-v", "--verbose", action="store_true")
    parser.add_argument("--selftest", action="store_true", help="check this script's own judgements and exit; builds nothing")
    parser.add_argument("--function-baseline", action="store_true",
                        help=f"print today's {FUNCTION_LENGTH_BASELINE.name} (every function over {FUNCTION_LINES_MAX} lines) and exit; "
                             "use it to lower rows, never to add them")
    options = parser.parse_args()
    if options.selftest:
        return selftest()
    if options.function_baseline:
        files = {path.relative_to(ROOT).as_posix(): path.read_text(encoding="utf-8", errors="replace") for path in function_scan_paths()}
        sys.stdout.flush()
        sys.stdout.buffer.write(format_function_baseline(function_rows(files)).encode("utf-8"))  # LF on every platform
        return 0
    if options.tidy and options.clean_after:
        sys.exit("--tidy reads the build folders after the matrix: leave out --clean-after")
    if options.require is None:
        options.require = ",".join(REQUIRABLE) if options.compilers == "all" else "none"
    require = set(filter(None, options.require.split(","))) - {"none"}
    for name in require:
        if name not in REQUIRABLE:
            sys.exit(f"unknown --require {name}; known: {', '.join(REQUIRABLE)}")
    allow_missing = {PRESET_ALIASES.get(name, name) for name in options.allow_missing.split(",") if name}
    skip = set(filter(None, options.skip.split(",")))
    if options.compilers is None:
        options.compilers = ("msvc" if options.fast else "window") if os.name == "nt" else "linux-gcc"
    presets = list(TOOLCHAINS.PRESETS) if options.compilers == "all" else [PRESET_ALIASES.get(c, c) for c in options.compilers.split(",") if c]
    if not presets:
        sys.exit("--compilers names no preset: nothing would be built or tested")
    for preset in presets:
        if preset not in TOOLCHAINS.PRESETS:
            sys.exit(f"unknown compiler {preset}; known: {', '.join(TOOLCHAINS.PRESETS)}")
        problem = config_problem(preset, options.config)
        if problem:
            sys.exit(problem)

    total, failures = time.time(), 0
    rows, texts, step_rows = [], [], []
    cleaned_spirv = []  # spirv-val results of the build folders --clean-after deleted
    spirv_required = []  # presets whose blobs the final spirv step must find (requires_blobs); a cleaned one is judged before it goes
    dumps_before_run = WSL_DUMPS.list_dumps(WSL_DUMPS.dump_folder())
    samples = gltf_samples_folder()
    if samples is not None:
        os.environ[GLTF_SAMPLES_ENV] = samples  # inherited by the Windows-native ctest runs
    watcher = WINDOW_WATCH.WindowWatcher().start() if "windows" not in skip else None
    print(f"disk: {free_gigabytes():.1f} GB free at the start", flush=True)
    for preset in presets:
        cells, seconds, text, note, step_seconds = check_compiler(preset, options.config, skip, options.verbose, samples, require, allow_missing)
        # A missing toolchain counts as one failed step (all its cells read MISSING).
        failures += sum(1 for v in cells.values() if v == "FAIL") + (1 if set(cells.values()) == {"MISSING"} else 0)
        rows.append((preset, cells, seconds, note))
        required = [preset] if requires_blobs(preset, cells, require, skip) else []
        if options.clean_after and "FAIL" not in cells.values():
            if "spirv" not in skip:
                cleaned_spirv.append(spirv_step([preset], options.config, required))  # its blobs are gone after the next line
            shutil.rmtree(ROOT / "build" / preset, ignore_errors=True)
        else:
            spirv_required += required
        step_rows.append((preset, step_seconds))
        if text:
            texts.append(text)

    # Release gate: Release-only warnings (a variable used only in an assert, C4100) fail the build there. msvc only (the one
    # preset with a Release build preset), build step only: the Debug pass above ran the tests.
    if options.config == "Debug" and "msvc" in presets and "release" not in skip and not options.fast:
        cells, seconds, text, note, step_seconds = check_compiler("msvc", "Release", skip | {"test", "smoke", "manifest"}, options.verbose, samples, require, allow_missing)
        failures += sum(1 for v in cells.values() if v == "FAIL") + (1 if set(cells.values()) == {"MISSING"} else 0)
        rows.append(("msvc-rel", cells, seconds, note))
        step_rows.append(("msvc-rel", step_seconds))
        if text:
            texts.append(text)

    def spirv_report_step():
        """The folders that are still there, joined with the results of those --clean-after deleted."""
        return merge_step_results([*cleaned_spirv, spirv_step(presets, options.config, spirv_required)])

    extras = []
    # One table of the steps that run after the compiler matrix: (name, enabled, function(options, presets) -> (code or None, output), report).
    # A code of None is SKIP; `report` turns (status, output) into the lines printed above the table.
    steps = (
        ("format", True, lambda: format_step(not options.format_clang_only), lambda status, out: report_format(status, out, options)),
        ("lint", True, lint_step, report_lint),
        ("tools", True, lambda: tools_step(require), report_tools),
        ("sanitizers", options.sanitizers, sanitizers_step, lambda status, out: report_failure_tail(status, out, "sanitizers")),
        ("tidy", options.tidy, lambda: tidy_step(presets, options.config), lambda status, out: report_failure_tail(status, out, "tidy")),
        ("spirv", True, spirv_report_step, report_spirv),
    )
    for name, enabled, function, report in steps:
        if name in skip or not enabled:
            continue
        start = time.time()
        code, out = function()
        status = step_status(name, code, options)
        failures += status == "FAIL"
        extras.append((name, partial_status(status, out), time.time() - start))
        texts.extend(report(status, out))

    # sanitize.py and the Linux presets run programs through WSL on Windows; elsewhere there is no dump folder to judge.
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
            texts.append("--- windows: a child process opened a visible window (background-only rule)\n"
                         + "\n".join(WINDOW_WATCH.format_event(e) for e in culprits))

    print("\n".join(texts))
    print(f"{'compiler':<12}" + "".join(f"{s:<{CELL_WIDTH}}" for s in BUILD_STEPS) + f"{'sec':>6}  note")
    for preset, cells, seconds, note in rows:
        print(f"{preset:<12}" + "".join(f"{cells[s]:<{CELL_WIDTH}}" for s in BUILD_STEPS) + f"{seconds:>6.1f}  {note}")
    for name, status, seconds in extras:
        print(f"{name:<12}{status:<{CELL_WIDTH}}{'':<{CELL_WIDTH * len(BUILD_STEPS) - CELL_WIDTH}}{seconds:>6.1f}")
    print(f"{'step sec':<12}" + "".join(f"{s:<{CELL_WIDTH}}" for s in BUILD_STEPS))
    for preset, step_seconds in step_rows:
        print(f"{preset:<12}" + "".join(f"{step_seconds[s]:<{CELL_WIDTH}.1f}" if s in step_seconds else f"{'-':<{CELL_WIDTH}}" for s in BUILD_STEPS))
    print(f"disk: {free_gigabytes():.1f} GB free at the end")
    print(f"{'total':<12}{'FAIL' if failures else 'PASS':<{CELL_WIDTH}}{'':<{CELL_WIDTH * len(BUILD_STEPS) - CELL_WIDTH}}{time.time() - total:>6.1f}  failed steps: {failures}")
    return failures


if __name__ == "__main__":
    sys.exit(main())
