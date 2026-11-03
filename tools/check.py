# tools/check.py
# One command: configure, build, test, smoke run and manifest check per compiler, plus clang-format; prints a matrix.
"""Usage: python -I tools/check.py [--compilers window|all|a,b,...] [--config Debug] [--skip step,...] [-v]

Compilers (CMake presets, see tools/toolchains.py): window msvc clang-cl clang zig android-arm64 android-x86_64
linux-gcc linux-clang (the Android presets only configure and build the native library).
  default   window on Windows (MinGW GCC + Ninja + ccache, the main tree build/window), linux-gcc elsewhere
  all       every preset; a compiler that is not installed prints SKIP with the reason
Steps per compiler: configure build test smoke manifest. Once per run: format, engine (the engine built on its own
with MSVC, only when msvc is selected). Logs of every step: build/check-logs/<compiler>-<step>.log.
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
ENGINE = ROOT / "engine"
LOGS = ROOT / "build" / "check-logs"
FORBIDDEN_NAME = re.compile(r"setup|install|update|patch|upgrade", re.IGNORECASE)
FORMAT_DIRS = ("source", "tests")
SPHERE_DISC_COUNT = ("configure", "build", "test", "smoke", "manifest")
WINDOWS_PRESETS = ("window", "msvc", "clang-cl", "clang", "zig")
NO_APPS = ()  # presets that build the core libraries and tests only (none now: zig builds the editor too)
NO_MANIFEST = ("zig",)  # zig has no resource compiler, so its exes carry no manifest
ANDROID_PRESETS = ("android-arm64", "android-x86_64")  # cross builds: nothing to run here (see tools/android.py run)


def load_toolchains():
    spec = importlib.util.spec_from_file_location("toolchains", ROOT / "tools" / "toolchains.py")
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


TOOLCHAINS = load_toolchains()


def exe_name(preset, name):
    return name + (".exe" if preset in WINDOWS_PRESETS and os.name == "nt" else "")


def exe_dir(preset, config):
    return ROOT / "build" / preset / "bin" / config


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


def check_compiler(preset, config, skip, verbose):
    """Returns (cells {step: PASS|FAIL|SKIP|n/a}, seconds, failure output text, note)."""
    cells = {step: "SKIP" for step in SPHERE_DISC_COUNT}
    info = TOOLCHAINS.resolve(preset)
    if not info["found"]:
        return cells, 0.0, "", f"SKIP: {info['detail']}"
    start = time.time()
    failures = []
    broken = False  # an earlier step failed: later ones cannot run
    wsl = bool(info["wsl"])
    for step in SPHERE_DISC_COUNT:
        if step in skip:
            continue
        if broken:
            continue
        code, out = None, ""
        if step == "configure":
            code, out = TOOLCHAINS.invoke(preset, ["cmake", "--preset", preset], ROOT, info)
        elif step == "build":
            code, out = TOOLCHAINS.invoke(preset, ["cmake", "--build", "--preset", build_preset(preset, config)], ROOT, info)
        elif step in ("test", "smoke", "manifest") and preset in ANDROID_PRESETS:
            cells[step] = "n/a"
            continue
        elif step == "test":
            code, out = TOOLCHAINS.invoke(preset, ["ctest", "--preset", preset], ROOT, info)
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
        write_log(preset, step, out)
        cells[step] = "PASS" if code == 0 else "FAIL"
        if code != 0:
            failures.append(f"--- {preset} {step} (last 25 lines; full log build/check-logs/{preset}-{step}.log)\n"
                            + "\n".join(out.strip().splitlines()[-25:]))
            broken = step in ("configure", "build")
        elif verbose:
            print(out)
    return cells, time.time() - start, "\n".join(failures), ""


CODEFORMAT = ROOT / "tools" / "codeformat" / "build" / "msvc" / "Release" / "codeformat.exe"


def format_step(use_codeformat=True):
    if not (ROOT / ".clang-format").exists():
        return None, "no .clang-format"
    files = [str(p) for d in FORMAT_DIRS for p in (ROOT / d).rglob("*") if p.suffix in (".h", ".cpp")]
    if use_codeformat:
        # clang-format, then codeformat (long call layout: '(' on its own line). clang-format alone would flag files in that form.
        if not CODEFORMAT.exists():
            return None, f"codeformat not built ({CODEFORMAT}); build it with: cmake --preset msvc && cmake --build --preset msvc --config Release (in tools/codeformat)"
        result = subprocess.run([str(CODEFORMAT), "--check", "--clang-format", *files], cwd=ROOT, capture_output=True,
                                text=True, encoding="utf-8", errors="replace")
        listed = result.stdout.strip()
        return result.returncode, ("files that need formatting (run codeformat -i --clang-format <file>):\n" + listed
                                   if result.returncode == 1 else listed + result.stderr)
    llvm = TOOLCHAINS.find_llvm()
    exe = (shutil.which("clang-format", path=str(llvm)) if llvm else None) or shutil.which("clang-format")
    if not exe:
        return None, "clang-format not found"
    result = subprocess.run([exe, "--dry-run", "--Werror", *files], cwd=ROOT, capture_output=True, text=True,
                            encoding="utf-8", errors="replace")
    code, out = result.returncode, result.stdout + result.stderr
    return code, out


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
    for cmd in (["cmake", "--preset", "msvc", doctest], ["cmake", "--build", "--preset", "msvc"], ["ctest", "--preset", "msvc"]):
        code, out = TOOLCHAINS.invoke("msvc", cmd, ENGINE, info)
        output += out
        if code != 0:
            return code, output
    return 0, output


def main():
    parser = argparse.ArgumentParser(description="PrismLab check")
    parser.add_argument("--compilers", default="window" if os.name == "nt" else "linux-gcc")
    parser.add_argument("--config", default="Debug")
    parser.add_argument("--skip", default="")
    parser.add_argument("--format-clang-only", action="store_true",
                        help="check formatting with clang-format alone; the default is clang-format then codeformat (tools/codeformat)")
    parser.add_argument("-v", "--verbose", action="store_true")
    options = parser.parse_args()
    skip = set(filter(None, options.skip.split(",")))
    presets = list(TOOLCHAINS.PRESETS) if options.compilers == "all" else [c for c in options.compilers.split(",") if c]
    for preset in presets:
        if preset not in TOOLCHAINS.PRESETS:
            sys.exit(f"unknown compiler {preset}; known: {', '.join(TOOLCHAINS.PRESETS)}")

    total, failures = time.time(), 0
    rows, texts = [], []
    for preset in presets:
        cells, seconds, text, note = check_compiler(preset, options.config, skip, options.verbose)
        failures += sum(1 for v in cells.values() if v == "FAIL")
        rows.append((preset, cells, seconds, note))
        if text:
            texts.append(text)

    extras = []
    if "format" not in skip:
        start = time.time()
        code, out = format_step(not options.format_clang_only)
        status = "SKIP" if code is None else "PASS" if code == 0 else "FAIL"
        failures += status == "FAIL"
        extras.append(("format", status, time.time() - start))
        if status == "FAIL":
            texts.append("--- format (last 25 lines)\n" + "\n".join(out.strip().splitlines()[-25:]))
    if "engine" not in skip and "msvc" in presets:
        start = time.time()
        code, out = engine_step()
        status = "SKIP" if code is None else "PASS" if code == 0 else "FAIL"
        failures += status == "FAIL"
        extras.append(("engine", status, time.time() - start))
        if status == "FAIL":
            texts.append("--- engine (last 25 lines)\n" + "\n".join(out.strip().splitlines()[-25:]))

    print("\n".join(texts))
    print(f"{'compiler':<12}" + "".join(f"{s:<10}" for s in SPHERE_DISC_COUNT) + f"{'sec':>6}  note")
    for preset, cells, seconds, note in rows:
        print(f"{preset:<12}" + "".join(f"{cells[s]:<10}" for s in SPHERE_DISC_COUNT) + f"{seconds:>6.1f}  {note}")
    for name, status, seconds in extras:
        print(f"{name:<12}{status:<10}{'':<40}{seconds:>6.1f}")
    print(f"{'total':<12}{'FAIL' if failures else 'PASS':<10}{'':<40}{time.time() - total:>6.1f}  failed steps: {failures}")
    return failures


if __name__ == "__main__":
    sys.exit(main())
