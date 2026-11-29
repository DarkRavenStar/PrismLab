# tools/compile_shaders.py
# Compiles HLSL shaders with DXC into DXIL (Direct3D 12) and SPIR-V (Vulkan 1.1) blobs next to each other.
"""Usage: python -I tools/compile_shaders.py <shader dir> <output dir> [--dxc PATH] [--force] [--allow-missing] [--include-dir DIR]...

--include-dir adds a folder DXC searches for #include (repeatable): the shaders include GpuStructs.hlsli, which metagen writes from the
C++ structs tagged .Hlsl = true; a change to a .hlsli there also rebuilds the blobs.
Every `*.hlsl` file lists its entry points in header comments:   // shader: VSMain vs     // shader: PSMain ps     // shader: CSMain cs
An entry marked `vulkan1.3` (// shader: VSBindless vs vulkan1.3) is SPIR-V only, for the native Vulkan backend's bindless,
buffer-address and wave-operation shaders (Vulkan 1.3 target; Direct3D 12 has no such blob).
A line that starts with "// shader:" and is not in one of these forms is an error: its blob would silently be missing.
For each entry two files are written: <output>/<name>.<entry>.dxil and <output>/<name>.<entry>.spv.
DXC is found through --dxc, the PRISMLAB_DXC environment variable (the one the C++ side reads too), $VULKAN_SDK/Bin, then PATH
(tools/tool_common.py find_vulkan_tool; both variables can also come from CMakeUserPresets.json).
DXIL needs dxil.dll for signing: it is looked up next to dxc, then in the Windows SDK (Redist/D3D/x64 or bin/*/x64) and its
folder is added to PATH for the DXC process only. A missing DXC is an error (exit 2) unless --allow-missing is given: then the
script prints SKIP and exits 0, so a machine without the Vulkan SDK still builds (the GPU tests then SKIP, and check.py counts
them; with --require dxc a skip fails the run). Up-to-date outputs are not rebuilt (--force).
Up to date means: newer than the shader and every .hlsli beside it, and built by the same DXC (its --version text and path)
with the same flags (a hash of this script, where the flags are written). That pair is kept in <output>/compile_shaders.stamp; when
it differs, every blob is rebuilt, so a DXC upgrade or a flag change never leaves stale blobs behind.
The DXC processes are independent and run in parallel (one per CPU core).
Exit code 0 = ok or skipped on request, 1 = a compile error or a bad entry line, 2 = DXC missing without --allow-missing.
"""
import argparse
import concurrent.futures
import glob
import hashlib
import importlib.util
import os
import re
import subprocess
import sys
from pathlib import Path

# The tools share tools/tool_common.py. Isolated mode (python -I) keeps this folder off sys.path, so it is loaded by path (the same
# six lines open every tool; tool_common.load_tool loads the others).
tool_common = sys.modules.get("tool_common")
if tool_common is None:
    _spec = importlib.util.spec_from_file_location("tool_common", Path(__file__).resolve().with_name("tool_common.py"))
    tool_common = sys.modules["tool_common"] = importlib.util.module_from_spec(_spec)
    _spec.loader.exec_module(tool_common)

ENTRY_RE = re.compile(r"^\s*//\s*shader:\s*(\w+)\s+(vs|ps|cs)(\s+vulkan1\.3)?\s*$", re.MULTILINE)
ENTRY_LINE_RE = re.compile(r"^\s*//\s*shader:.*$", re.MULTILINE)  # every line meant as an entry line, right or wrong
EXIT_DXC_MISSING = 2
STAGE_PROFILES = {"vs": "vs_6_0", "ps": "ps_6_0", "cs": "cs_6_0"}
STAMP_FILE_NAME = "compile_shaders.stamp"  # in the output folder: which DXC and flags built the blobs there
PARALLEL_COMPILES = os.cpu_count() or 1  # DXC processes at once; each is single-threaded


def build_stamp(dxc):
    """Text naming the DXC and the flags that build the blobs: DXC's path and --version output, and a hash of this script
    (the flags are written in it). Blobs built under another stamp are stale."""
    try:
        version = subprocess.run([str(dxc), "--version"], capture_output=True, text=True, timeout=60).stdout.strip()
    except (OSError, subprocess.SubprocessError):
        version = "unknown"
    script_hash = hashlib.sha256(Path(__file__).read_bytes()).hexdigest()
    return f"dxc {dxc}\nversion {version}\nscript {script_hash}\n"


def find_dxc(explicit):
    candidates = [explicit, os.environ.get("PRISMLAB_DXC")]
    for candidate in candidates:
        if candidate and Path(candidate).is_file():
            return Path(candidate)
    # The Vulkan SDK's dxc first: only that build emits SPIR-V (the one in the Windows SDK or on PATH may not).
    found = tool_common.find_vulkan_tool("dxc")
    return Path(found) if found else None


def find_dxil_dir(dxc):
    """Folder holding dxil.dll (needed to sign DXIL), or None (then DXC emits an unsigned DXIL that D3D12 may reject)."""
    if (dxc.parent / "dxil.dll").is_file():
        return dxc.parent
    kits = os.environ.get("WindowsSdkDir") or os.path.join(os.environ.get("ProgramFiles(x86)", ""), "Windows Kits", "10")
    patterns = [f"{kits}/Redist/D3D/x64", f"{kits}/bin/*/x64"] if kits else []
    for pattern in patterns:
        for folder in sorted(glob.glob(pattern), reverse=True):
            if (Path(folder) / "dxil.dll").is_file():
                return Path(folder)
    return None


def compile_one(dxc, env, include_dirs, source, entry, stage, spirv, out, target_env="vulkan1.1"):
    profile = STAGE_PROFILES[stage] if target_env == "vulkan1.1" else STAGE_PROFILES[stage].replace("6_0", "6_6")
    args = [str(dxc), "-T", profile, "-E", entry, "-Fo", str(out), "-O3", "-Zpr", str(source)]
    for include_dir in include_dirs:
        args += ["-I", str(include_dir)]  # where #include "GpuStructs.hlsli" (written by metagen) is found
    if spirv:
        args[1:1] = ["-spirv", f"-fspv-target-env={target_env}", "-fvk-use-dx-layout"]
    result = subprocess.run(args, capture_output=True, text=True, env=env)
    if result.returncode != 0:
        print(f"FAIL {source.name} {entry} ({'spirv' if spirv else 'dxil'}):\n{result.stdout}{result.stderr}")
        return False
    return True


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("source_dir")
    parser.add_argument("output_dir")
    parser.add_argument("--dxc")
    parser.add_argument("--force", action="store_true")
    parser.add_argument("--allow-missing", action="store_true", help="a missing DXC prints SKIP and exits 0 instead of failing")
    parser.add_argument("--include-dir", action="append", default=[], help="an extra folder of .hlsli files for #include (repeatable): the generated GpuStructs.hlsli")
    args = parser.parse_args()
    dxc = find_dxc(args.dxc)
    if dxc is None:
        if args.allow_missing:
            print("SKIP compile_shaders: dxc not found (install the Vulkan SDK and set VULKAN_SDK, or set PRISMLAB_DXC to dxc; see docs/BUILDING.md)")
            return 0
        print("FAIL compile_shaders: dxc not found (install the Vulkan SDK and set VULKAN_SDK, or set PRISMLAB_DXC to dxc, see docs/BUILDING.md; --allow-missing skips instead)")
        return EXIT_DXC_MISSING
    env = dict(os.environ)
    dxil_dir = find_dxil_dir(dxc)
    if dxil_dir is not None:
        env["PATH"] = str(dxil_dir) + os.pathsep + env.get("PATH", "")
    out_dir = Path(args.output_dir)
    out_dir.mkdir(parents=True, exist_ok=True)
    # Another DXC or other flags than the blobs there were built with: rebuild them all.
    stamp_path = out_dir / STAMP_FILE_NAME
    stamp = build_stamp(dxc)
    is_stamp_current = stamp_path.is_file() and stamp_path.read_text(encoding="utf-8") == stamp
    force = args.force or not is_stamp_current
    # Include files stay readable at run time: the model viewer prepends PbrLighting.hlsli to generated material shaders.
    for include in sorted(Path(args.source_dir).glob("*.hlsli")):
        (out_dir / include.name).write_bytes(include.read_bytes())
    jobs = []  # (source, entry, stage, spirv, out, target_env) of every blob to build
    bad_lines = 0  # entry lines ENTRY_RE rejects
    for source in sorted(Path(args.source_dir).glob("*.hlsl")):
        text = source.read_text(encoding="utf-8")
        for line in (found.strip() for found in ENTRY_LINE_RE.findall(text)):
            if not ENTRY_RE.match(line):
                print(f"FAIL {source.name}: not an entry line: {line}")
                bad_lines += 1
        # A shader is as new as its newest include (the .hlsli files beside it).
        include_folders = [Path(args.source_dir)] + [Path(folder) for folder in args.include_dir]
        newest = max([source.stat().st_mtime] + [include.stat().st_mtime for folder in include_folders for include in folder.glob("*.hlsli")])
        for entry, stage, vulkan13 in ENTRY_RE.findall(text):
            outputs = ((True, "spv"),) if vulkan13 else ((False, "dxil"), (True, "spv"))
            for spirv, suffix in outputs:
                out = out_dir / f"{source.stem}.{entry}.{suffix}"
                if not force and out.exists() and out.stat().st_mtime >= newest:
                    continue
                target_env = "vulkan1.3" if vulkan13 else "vulkan1.1"
                jobs.append((source, entry, stage, spirv, out, target_env))
    with concurrent.futures.ThreadPoolExecutor(max_workers=PARALLEL_COMPILES) as pool:
        results = list(pool.map(lambda job: compile_one(dxc, env, args.include_dir, *job), jobs))
    built = sum(1 for ok in results if ok)
    failed = len(results) - built
    if failed == 0 and bad_lines == 0:
        stamp_path.write_text(stamp, encoding="utf-8")
    elif failed and stamp_path.is_file():
        stamp_path.unlink()  # a failed blob is missing or stale: the next run rebuilds everything
    print(
        f"compile_shaders: dxc {dxc}, dxil.dll {'in ' + str(dxil_dir) if dxil_dir else 'not found'}, "
        f"built {built}, failed {failed}, bad entry lines {bad_lines}, {PARALLEL_COMPILES} at once"
        f"{'' if is_stamp_current else ', new stamp: all rebuilt'}"
    )
    return 1 if failed or bad_lines else 0


if __name__ == "__main__":
    sys.exit(main())
