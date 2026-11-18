# tools/check.py
# One command: configure, build, test, smoke run and manifest check per compiler, plus clang-format; prints a matrix.
"""Usage: python -I tools/check.py [--fast] [--clean-after] [--enforce-format] [--compilers window|all|a,b,...] [--config Debug] [--skip step,...] [-v]

Iterate with --fast (one compiler: msvc on Windows, linux-gcc elsewhere; plus the format step; no standalone engine step).
Run --compilers all once before committing.

Compilers (CMake presets, see tools/toolchains.py): window msvc clang-cl clang zig android-arm64 android-x86_64 ohos-arm64 (alias: ohos)
linux-gcc linux-clang (the Android and OpenHarmony presets only configure and build the native libraries).
  default   window on Windows (MinGW GCC + Ninja + ccache, the main tree build/window), linux-gcc elsewhere
  all       every preset; a compiler that is not installed prints SKIP with the reason
Steps per compiler: configure build test smoke manifest. Once per run: format, lint, spirv (spirv-val on the SPIR-V blobs of the built presets; SKIP without the Vulkan SDK), engine (the engine built on its own
with MSVC, only when msvc is selected), windows (FAIL if a build or test child process opened a visible window on the
desktop: the checks run in the background only, see tools/window_watch.py; skip it with --skip windows).
Logs of every step: build/check-logs/<compiler>-<step>.log. A second table prints the seconds of every step.
Exit code = number of failed steps. A failed step prints the last lines of its output.
"""
import argparse
import importlib.util
import os
import re
import shutil
import subprocess
import sys
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
TEST_JOBS = max(1, min(os.cpu_count() or 1, 8))  # ctest -j; the GPU tests share the "gpu" RESOURCE_LOCK so they stay serial
# ctest --timeout: the default limit of a test with no TIMEOUT property of its own. The slowest test takes about a minute;
# without a limit, a test stuck on a dialog or a deadlock held the shared machine lock for 7.5 hours (2026-11-18).
TEST_TIMEOUT_SECONDS = 600
ENGINE = ROOT / "engine"
LOGS = ROOT / "build" / "check-logs"
FORBIDDEN_NAME = re.compile(r"setup|install|update|patch|upgrade", re.IGNORECASE)
FORMAT_DIRS = ("source", "tests")
FORMAT_TOOL_FAILED = 2  # format_step code: the formatter could not be built (1 = files differ)
SPHERE_DISC_COUNT = ("configure", "build", "test", "smoke", "manifest")
WINDOWS_PRESETS = ("window", "msvc", "clang-cl", "clang", "zig")
NO_APPS = ()  # presets that build the core libraries and tests only (none now: zig builds the editor too)
NO_MANIFEST = ("zig",)  # zig has no resource compiler, so its exes carry no manifest
ANDROID_PRESETS = ("android-arm64", "android-x86_64", "ohos-arm64")  # cross builds: nothing to run here (tools/android.py run and render)
PRESET_ALIASES = {"ohos": "ohos-arm64"}
GLTF_SAMPLES_ROW = "gltf_samples"  # row in the untracked deps.local.tsv: the Models folder of a glTF-Sample-Assets clone
GLTF_SAMPLES_ENV = "PRISMLAB_GLTF_SAMPLES"  # read by source/render/tests/GltfImportTests.cpp
GLTF_SAMPLES_TEST = "^prismlab_render_tests$"  # the ctest entry that holds the sample-model test
GLTF_SAMPLES_NOT_EXERCISED = "sample-model import not exercised"  # the line that test prints without the variable
GLTF_SAMPLES_PROOF = "Box/glTF-Binary/Box.glb: ok"  # the line it prints for the first model that imported


def load_toolchains():
    spec = importlib.util.spec_from_file_location("toolchains", ROOT / "tools" / "toolchains.py")
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


TOOLCHAINS = load_toolchains()


def load_window_watch():
    spec = importlib.util.spec_from_file_location("window_watch", ROOT / "tools" / "window_watch.py")
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


WINDOW_WATCH = load_window_watch()


def exe_name(preset, name):
    return name + (".exe" if preset in WINDOWS_PRESETS and os.name == "nt" else "")


def exe_dir(preset, config):
    return ROOT / "build" / preset / "bin" / config


def gltf_samples_folder():
    """The sample models folder from the machine config (deps.local.tsv), or None when the row is absent or the folder is missing."""
    spec = importlib.util.spec_from_file_location("deps", ROOT / "tools" / "deps.py")
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    folder = module.local_references().get(GLTF_SAMPLES_ROW, "")
    return folder if folder and Path(folder).is_dir() else None


def gltf_samples_note(preset, info, samples):
    """Runs the render core tests verbosely once more and says whether the sample models were imported. Returns a note."""
    if samples is None:
        return f"gltf samples: not exercised (no {GLTF_SAMPLES_ROW} row in deps.local.tsv)"
    code, out = TOOLCHAINS.invoke(preset, with_samples(info, samples, ["ctest", "--preset", preset, "-R", GLTF_SAMPLES_TEST, "-V", "--timeout", str(TEST_TIMEOUT_SECONDS)]), ROOT, info)
    if code == 0 and GLTF_SAMPLES_PROOF in out and GLTF_SAMPLES_NOT_EXERCISED not in out:
        return "gltf samples: exercised"
    return "gltf samples: NOT exercised"


def with_samples(info, samples, args):
    """Adds the sample folder to a command: Windows-native presets inherit the process environment, WSL ones need it spelled out."""
    if samples is None or not info["wsl"]:
        return args
    return ["env", f"{GLTF_SAMPLES_ENV}={TOOLCHAINS.wsl_path(samples)}", *args]


def build_preset(preset, config):
    return "msvc-release" if (preset == "msvc" and config == "Release") else preset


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


def check_compiler(preset, config, skip, verbose, samples=None):
    """Returns (cells {step: PASS|FAIL|SKIP|n/a}, seconds, failure output text, note, step seconds {step: s})."""
    cells = {step: "SKIP" for step in SPHERE_DISC_COUNT}
    info = TOOLCHAINS.resolve(preset)
    if not info["found"]:
        return cells, 0.0, "", f"SKIP: {info['detail']}", {}
    start = time.time()
    failures = []
    broken = False  # an earlier step failed: later ones cannot run
    step_seconds = {}
    wsl = bool(info["wsl"])
    note = ""
    for step in SPHERE_DISC_COUNT:
        if step in skip:
            continue
        if broken:
            continue
        code, out = None, ""
        step_start = time.time()
        if step == "configure":
            code, out = TOOLCHAINS.invoke(preset, ["cmake", "--preset", preset], ROOT, info)
        elif step == "build":
            code, out = TOOLCHAINS.invoke(preset, ["cmake", "--build", "--preset", build_preset(preset, config)], ROOT, info)
        elif step in ("test", "smoke", "manifest") and preset in ANDROID_PRESETS:
            cells[step] = "n/a"
            continue
        elif step == "test":
            code, out = TOOLCHAINS.invoke(preset, with_samples(info, samples, ["ctest", "--preset", preset, "-j", str(TEST_JOBS), "--timeout", str(TEST_TIMEOUT_SECONDS)]), ROOT, info)
            if code == 0 and preset not in ANDROID_PRESETS:
                note = gltf_samples_note(preset, info, samples)
        elif step == "smoke":
            if preset in NO_APPS:
                cells[step] = "n/a"
                continue
            exe = exe_dir(preset, config) / exe_name(preset, "prismlab_editor")
            target = "./" + exe.relative_to(ROOT).as_posix() if wsl or os.name != "nt" else str(exe)
            if not exe.exists():
                code, out = 1, f"{exe} was not built (stale build folder with the apps off? delete it and run again)"
            else:
                code, out = TOOLCHAINS.invoke(preset, [target, "--smoke"], ROOT, info)
            if code == 0 and "smoke ok: 3 frames" not in out:
                code = 1
        elif step == "manifest":
            if wsl or os.name != "nt" or preset in NO_MANIFEST:
                cells[step] = "n/a"
                continue
            code, out = manifest_problems(preset, config)
        step_seconds[step] = time.time() - step_start
        write_log(preset, step, out)
        cells[step] = "PASS" if code == 0 else "FAIL"
        if code != 0:
            failures.append(f"--- {preset} {step} (last 25 lines; full log build/check-logs/{preset}-{step}.log)\n"
                            + "\n".join(out.strip().splitlines()[-25:]))
            broken = step in ("configure", "build")
        elif verbose:
            print(out)
    return cells, time.time() - start, "\n".join(failures), note, step_seconds


CODEFORMAT = ROOT / "tools" / "codeformat" / "build" / "msvc" / "Release" / "codeformat.exe"


def ensure_codeformat():
    """Builds the in-tree tools/codeformat (MSVC, Release) once into its own folder tools/codeformat/build/msvc, which
    --clean-after leaves alone; later runs find the executable and build nothing.
    Returns (state, detail): state ok, skip (no MSVC to build it with) or fail (the build failed)."""
    if CODEFORMAT.exists():
        return "ok", ""
    info = TOOLCHAINS.resolve("msvc")
    if not info["found"]:
        return "skip", f"codeformat not built ({CODEFORMAT}) and MSVC is not available to build it: {info['detail']}"
    folder = ROOT / "tools" / "codeformat"
    output = ""
    for command in (["cmake", "--preset", "msvc"], ["cmake", "--build", "--preset", "msvc", "--config", "Release"]):
        code, out = TOOLCHAINS.invoke("msvc", command, folder, info)
        output += out
        if code != 0:
            write_log("codeformat", "build", output)
            return "fail", "building tools/codeformat failed (build/check-logs/codeformat-build.log):\n" + "\n".join(output.strip().splitlines()[-15:])
    write_log("codeformat", "build", output)
    return ("ok", "") if CODEFORMAT.exists() else ("fail", f"codeformat build finished but {CODEFORMAT} is missing")


def format_step(use_codeformat=True):
    if not (ROOT / ".clang-format").exists():
        return None, "no .clang-format"
    files = [str(p) for d in FORMAT_DIRS for p in (ROOT / d).rglob("*") if p.suffix in (".h", ".cpp")]
    if use_codeformat:
        # clang-format, then codeformat (long call layout: '(' on its own line). clang-format alone would flag files in that form.
        state, detail = ensure_codeformat()
        if state != "ok":
            return (None if state == "skip" else FORMAT_TOOL_FAILED), detail
        result = subprocess.run([str(CODEFORMAT), "--check", "--clang-format", *files], cwd=ROOT, capture_output=True,
                                text=True, encoding="utf-8", errors="replace")
        listed = result.stdout.strip()
        return result.returncode, (f"{len(listed.splitlines())} of {len(files)} files need formatting (run codeformat -i --clang-format <file>):\n" + listed
                                   if result.returncode == 1 else listed + result.stderr)
    llvm = TOOLCHAINS.find_llvm()
    exe = (shutil.which("clang-format", path=str(llvm)) if llvm else None) or shutil.which("clang-format")
    if not exe:
        return None, "clang-format not found"
    result = subprocess.run([exe, "--dry-run", "--Werror", *files], cwd=ROOT, capture_output=True, text=True,
                            encoding="utf-8", errors="replace")
    code, out = result.returncode, result.stdout + result.stderr
    return code, out


def lint_step():
    """Layer check and integration lint (tools/check_layers.py, tools/check_integration.py), each with its selftest."""
    output, code = "", 0
    for script in ("check_layers.py", "check_integration.py", "check_reflected_types.py"):
        result = subprocess.run([sys.executable, "-I", str(ROOT / "tools" / script), "--selftest"], capture_output=True, text=True)
        output += result.stdout + result.stderr
        code += result.returncode
    return code, output


def find_spirv_val():
    """spirv-val from the Vulkan SDK ($VULKAN_SDK/Bin, or the newest C:/VulkanSDK/*/Bin) or PATH; None when not installed."""
    names = ("spirv-val.exe", "spirv-val") if os.name == "nt" else ("spirv-val",)
    folders = []
    if os.environ.get("VULKAN_SDK"):
        folders.append(Path(os.environ["VULKAN_SDK"]) / "Bin")
    folders += sorted(Path("C:/VulkanSDK").glob("*/Bin"), reverse=True) if os.name == "nt" else []
    for folder in folders:
        for name in names:
            if (folder / name).exists():
                return str(folder / name)
    return shutil.which("spirv-val")


def spirv_step(presets, config):
    """spirv-val on every .spv that compile_shaders.py wrote into the build folders of `presets` (SPIR-V target env from the
    '// shader: ... vulkan1.3' header lines of source/render/shaders). SKIP with a reason without the Vulkan SDK or without blobs."""
    tool = find_spirv_val()
    if tool is None:
        return None, "spirv-val not found (install the Vulkan SDK, set VULKAN_SDK, or put spirv-val on PATH)"
    entry_pattern = re.compile(r"^\s*//\s*shader:\s*(\w+)\s+(?:vs|ps|cs)\s+vulkan1\.3\s*$", re.MULTILINE)
    vulkan13 = set()
    for source in (ROOT / "source" / "render" / "shaders").glob("*.hlsl"):
        vulkan13.update(f"{source.stem}.{entry}.spv" for entry in entry_pattern.findall(source.read_text(encoding="utf-8")))
    blobs = []
    for preset in presets:
        if preset not in ANDROID_PRESETS:
            blobs += sorted((ROOT / "build" / preset).glob(f"**/{config}/shaders/*.spv"))
    if not blobs:
        return None, "no .spv files in the build folders (DXC missing at build time, or the apps are off)"
    output, failed = "", 0
    for blob in blobs:
        env = "vulkan1.3" if blob.name in vulkan13 else "vulkan1.1"
        result = subprocess.run([tool, "--target-env", env, str(blob)], capture_output=True, text=True)
        if result.returncode != 0:
            failed += 1
            output += f"{blob.relative_to(ROOT).as_posix()} ({env}): {result.stdout}{result.stderr}\n"
    output += f"spirv-val: {len(blobs)} blob(s), {failed} invalid ({tool})\n"
    return (1 if failed else 0), output


def engine_step():
    """The engine libraries on their own (engine/CMakePresets.json), MSVC."""
    if not (ENGINE / "CMakeLists.txt").exists():
        return None, "engine folder not found"
    info = TOOLCHAINS.resolve("msvc")
    if not info["found"]:
        return None, info["detail"]
    output = ""
    # The engine preset points at doctest beside a standalone engine checkout; here the engine is a folder of this repository.
    doctest = f"-DENGINE_DOCTEST_DIR={(ROOT / 'thirdparty' / 'doctest').as_posix()}"
    for cmd in (["cmake", "--preset", "msvc", doctest], ["cmake", "--build", "--preset", "msvc"], ["ctest", "--preset", "msvc", "--timeout", str(TEST_TIMEOUT_SECONDS)]):
        code, out = TOOLCHAINS.invoke("msvc", cmd, ENGINE, info)
        output += out
        if code != 0:
            return code, output
    return 0, output


def main():
    parser = argparse.ArgumentParser(description="PrismLab check")
    parser.add_argument("--fast", action="store_true",
                        help="iteration run: one compiler (msvc on Windows, linux-gcc elsewhere), no standalone engine step; format stays")
    parser.add_argument("--clean-after", action="store_true",
                        help="delete each preset's build folder after all its steps passed (long matrices on a nearly full disk)")
    parser.add_argument("--compilers", default=None, help="default: window on Windows, linux-gcc elsewhere; with --fast: msvc / linux-gcc")
    parser.add_argument("--config", default="Debug")
    parser.add_argument("--skip", default="")
    parser.add_argument("--enforce-format", action="store_true",
                        help="a file that differs from the formatter's output fails the run (default: reported as WARN, exit code unchanged)")
    parser.add_argument("--format-clang-only", action="store_true",
                        help="check formatting with clang-format alone; the default is clang-format then codeformat (tools/codeformat)")
    parser.add_argument("-v", "--verbose", action="store_true")
    options = parser.parse_args()
    skip = set(filter(None, options.skip.split(",")))
    if options.compilers is None:
        options.compilers = ("msvc" if options.fast else "window") if os.name == "nt" else "linux-gcc"
    if options.fast:
        skip.add("engine")  # the standalone engine build runs in the full matrix
    presets = list(TOOLCHAINS.PRESETS) if options.compilers == "all" else [PRESET_ALIASES.get(c, c) for c in options.compilers.split(",") if c]
    for preset in presets:
        if preset not in TOOLCHAINS.PRESETS:
            sys.exit(f"unknown compiler {preset}; known: {', '.join(TOOLCHAINS.PRESETS)}")

    total, failures = time.time(), 0
    rows, texts, step_rows = [], [], []
    samples = gltf_samples_folder()
    if samples is not None:
        os.environ[GLTF_SAMPLES_ENV] = samples  # inherited by the Windows-native ctest runs
    watcher = WINDOW_WATCH.WindowWatcher().start() if "windows" not in skip else None
    for preset in presets:
        cells, seconds, text, note, step_seconds = check_compiler(preset, options.config, skip, options.verbose, samples)
        failures += sum(1 for v in cells.values() if v == "FAIL")
        rows.append((preset, cells, seconds, note))
        if options.clean_after and "FAIL" not in cells.values():
            shutil.rmtree(ROOT / "build" / preset, ignore_errors=True)
        step_rows.append((preset, step_seconds))
        if text:
            texts.append(text)

    extras = []
    if "format" not in skip:
        start = time.time()
        code, out = format_step(not options.format_clang_only)
        # Files that differ are a WARN until a coordinated format wave (the coding-standard layout is not approved yet):
        # --enforce-format makes them a FAIL. A formatter that cannot be built is always a FAIL.
        differ = code == 1 and not options.enforce_format
        status = "SKIP" if code is None else "PASS" if code == 0 else "WARN" if differ else "FAIL"
        failures += status == "FAIL"
        extras.append(("format", status, time.time() - start))
        if status == "WARN":
            texts.append("format: " + out.strip().splitlines()[0].replace("need formatting", "differ") + " (not enforced; --enforce-format fails the run)")
        if status == "FAIL":
            texts.append("--- format (last 25 lines)\n" + "\n".join(out.strip().splitlines()[-25:]))
    if "lint" not in skip:
        start = time.time()
        code, out = lint_step()
        status = "PASS" if code == 0 else "FAIL"
        failures += status == "FAIL"
        extras.append(("lint", status, time.time() - start))
        if status == "FAIL":
            texts.append("--- lint (last 25 lines)\n" + "\n".join(out.strip().splitlines()[-25:]))
    if "spirv" not in skip:
        start = time.time()
        code, out = spirv_step(presets, options.config)
        status = "SKIP" if code is None else "PASS" if code == 0 else "FAIL"
        failures += status == "FAIL"
        extras.append(("spirv", status, time.time() - start))
        if status == "SKIP":
            texts.append("spirv: SKIP, " + out.strip())
        if status == "FAIL":
            texts.append("--- spirv (last 25 lines)\n" + "\n".join(out.strip().splitlines()[-25:]))
    if "engine" not in skip and "msvc" in presets:
        start = time.time()
        code, out = engine_step()
        status = "SKIP" if code is None else "PASS" if code == 0 else "FAIL"
        failures += status == "FAIL"
        extras.append(("engine", status, time.time() - start))
        if status == "FAIL":
            texts.append("--- engine (last 25 lines)\n" + "\n".join(out.strip().splitlines()[-25:]))

    if watcher is not None:
        culprits = watcher.stop()
        failures += bool(culprits)
        extras.append(("windows", "FAIL" if culprits else "PASS", 0.0))
        if culprits:
            texts.append("--- windows: a child process opened a visible window (background-only rule)\n"
                         + "\n".join(WINDOW_WATCH.format_event(e) for e in culprits))

    print("\n".join(texts))
    print(f"{'compiler':<12}" + "".join(f"{s:<10}" for s in SPHERE_DISC_COUNT) + f"{'sec':>6}  note")
    for preset, cells, seconds, note in rows:
        print(f"{preset:<12}" + "".join(f"{cells[s]:<10}" for s in SPHERE_DISC_COUNT) + f"{seconds:>6.1f}  {note}")
    for name, status, seconds in extras:
        print(f"{name:<12}{status:<10}{'':<40}{seconds:>6.1f}")
    print(f"{'step sec':<12}" + "".join(f"{s:<10}" for s in SPHERE_DISC_COUNT))
    for preset, step_seconds in step_rows:
        print(f"{preset:<12}" + "".join(f"{step_seconds[s]:<10.1f}" if s in step_seconds else f"{'-':<10}" for s in SPHERE_DISC_COUNT))
    print(f"{'total':<12}{'FAIL' if failures else 'PASS':<10}{'':<40}{time.time() - total:>6.1f}  failed steps: {failures}")
    return failures


if __name__ == "__main__":
    sys.exit(main())
