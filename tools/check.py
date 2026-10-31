# tools/check.py
# One command: configure, build, test, smoke run, clang-format, exe manifests, kit tests; prints a PASS/FAIL table.
"""Usage: python -I tools/check.py [--preset msvc] [--config Debug] [--skip step[,step]] [-v]

Steps: configure build test smoke format manifest kit
Exit code = number of failed steps. On a failure the last lines of that step's output are printed.
"""
import argparse
import os
import re
import subprocess
import sys
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
KIT = ROOT.parent / "kit"
VSDEV = ROOT / "tools" / "vsdev.cmd"
FORBIDDEN_NAME = re.compile(r"setup|install|update|patch|upgrade", re.IGNORECASE)
FORMAT_DIRS = ("src", "apps", "tests")


def run(args, cwd):
    """Run a command (through vsdev.cmd on Windows so cl.exe is available); returns (code, output)."""
    if os.name == "nt":
        args = ["cmd", "/c", str(VSDEV), *args]
    result = subprocess.run(args, cwd=cwd, capture_output=True, text=True, encoding="utf-8", errors="replace")
    return result.returncode, result.stdout + result.stderr


def tool_step(args, cwd=ROOT):
    return lambda: run(args, cwd)


def smoke_step(preset, config):
    def step():
        exe = ROOT / "build" / preset / "bin" / config / ("prismlab_editor.exe" if os.name == "nt" else "prismlab_editor")
        code, out = run([str(exe), "--smoke"], ROOT)
        return (code if "smoke ok: 3 frames" in out else code or 1), out
    return step


def format_step():
    config = ROOT / ".clang-format"
    if not config.exists():
        return None, "no .clang-format at the repo root: skipped"
    files = [str(p) for d in FORMAT_DIRS for p in (ROOT / d).rglob("*") if p.suffix in (".h", ".cpp")]
    code, out = run(["clang-format", "--dry-run", "--Werror", *files], ROOT)
    return code, out


def manifest_step(preset, config):
    def step():
        if os.name != "nt":
            return None, "not Windows: skipped"
        exes = sorted((ROOT / "build" / preset / "bin" / config).glob("*.exe"))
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
    return step


def kit_step(preset):
    def step():
        if not (KIT / "CMakeLists.txt").exists():
            return None, "kit repo not found: skipped"
        output = ""
        for cmd in (["cmake", "--preset", preset], ["cmake", "--build", "--preset", preset], ["ctest", "--preset", preset]):
            code, out = run(cmd, KIT)
            output += out
            if code != 0:
                return code, output
        return 0, output
    return step


def main():
    parser = argparse.ArgumentParser(description="PrismLab check")
    parser.add_argument("--preset", default="msvc" if os.name == "nt" else "linux-gcc")
    parser.add_argument("--config", default="Debug")
    parser.add_argument("--skip", default="")
    parser.add_argument("-v", "--verbose", action="store_true")
    options = parser.parse_args()
    skip = set(filter(None, options.skip.split(",")))
    p, c = options.preset, options.config

    steps = [
        ("configure", tool_step(["cmake", "--preset", p])),
        ("build", tool_step(["cmake", "--build", "--preset", p])),
        ("test", tool_step(["ctest", "--preset", p])),
        ("smoke", smoke_step(p, c)),
        ("format", format_step),
        ("manifest", manifest_step(p, c)),
        ("kit", kit_step(p)),
    ]
    rows, failures, total = [], 0, time.time()
    for name, step in steps:
        if name in skip:
            rows.append((name, "SKIP", 0.0, "--skip"))
            continue
        start = time.time()
        code, out = step()
        seconds = time.time() - start
        status = "SKIP" if code is None else "PASS" if code == 0 else "FAIL"
        last = [l for l in out.strip().splitlines() if l.strip()]
        rows.append((name, status, seconds, last[-1].strip()[:70] if last else ""))
        if status == "FAIL":
            failures += 1
            print(f"--- {name} output (last 25 lines)")
            print("\n".join(out.strip().splitlines()[-25:]))
        elif options.verbose:
            print(out)
    print(f"{'step':<10}{'result':<7}{'sec':>6}  detail")
    for name, status, seconds, detail in rows:
        print(f"{name:<10}{status:<7}{seconds:>6.1f}  {detail}")
    print(f"{'total':<10}{'FAIL' if failures else 'PASS':<7}{time.time() - total:>6.1f}  preset={p} config={c}")
    return failures


if __name__ == "__main__":
    sys.exit(main())
