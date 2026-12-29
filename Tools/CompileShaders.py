# Tools/CompileShaders.py
# Compiles HLSL shaders with DXC into DXIL (Direct3D 12) and SPIR-V (Vulkan 1.1) blobs next to each other.
"""Usage:
  python -I Tools/CompileShaders.py <shader dir> <output dir> [--dxc PATH] [--force] [--allow-missing]
                                    [--spirv-only] [--include-dir DIR]...
  python -I Tools/CompileShaders.py --check-dxc [--dxc PATH]

Options:
  --include-dir DIR
      Adds a folder DXC searches for #include. Repeatable.
      The shaders include GpuStructs.generated.hlsli, which metagen writes from the C++ structs tagged .Hlsl = true.
      A change to a .hlsli there also rebuilds the blobs.

  --spirv-only
      Writes the .spv blobs only (for Android).
      dxil.dll is not looked up, and .dxil blobs of an earlier run are removed.

  --check-dxc
      Only looks for DXC, with no shader or output folder.
      Exit 0 and "dxc <path>" when it is found, else exit 2 and the SKIP text.
      The CMake configure step runs it, so a clone without DXC gets a visible warning, not a silently skipped shader step.

  --allow-missing
      A missing DXC or dxil.dll does not fail the run (see "Missing tools").

  --force
      Rebuilds up-to-date outputs too.

Shader entry points:
  Every `*.hlsl` file lists its entry points in header comments:
      // shader: VSMain vs     // shader: PSMain ps     // shader: CSMain cs

  An entry marked `vulkan1.3` is SPIR-V only, as in `// shader: VSBindless vs vulkan1.3`.
      It is for the native Vulkan backend's bindless, buffer-address and wave-operation shaders.
      The target is Vulkan 1.3. Direct3D 12 has no such blob.

  A line that starts with "// shader:" and is not in one of these forms is an error, because its blob would be missing.

Outputs:
  For each entry two files are written: <output>/<name>.<entry>.dxil and <output>/<name>.<entry>.spv.

  Blobs that no entry point writes any more are removed before compiling (a deleted or renamed entry or shader):
      - The ones the last run listed in <output>/compile_shaders.outputs.
      - Every <name>.<entry>.dxil/.spv of a shader that is still there.
  So one output folder belongs to one shader folder.

Finding DXC, in this order:
  - --dxc.
  - The PRISMLAB_DXC environment variable, the one the C++ side reads too.
  - $VULKAN_SDK/Bin.
  - PATH.
  This is Tools/ToolCommon.py find_vulkan_tool. Both variables can also come from CMakeUserPresets.json.
  A dxc on PATH that cannot write SPIR-V, like the one of the Windows SDK, counts as missing.

dxil.dll:
  DXIL needs it for signing.
  It is looked up next to dxc, then in the Windows SDK (Redist/D3D/x64 or bin/*/x64).
  Its folder is added to PATH for the DXC process only.
  Other hosts have no Direct3D 12 and keep the DXIL as DXC writes it.

Missing tools:
  A missing DXC is an error (exit 2) unless --allow-missing is given.
      Then the script prints SKIP and exits 0, so a machine without the Vulkan SDK still builds.
      The GPU tests then SKIP, and Check.py counts them. With --require dxc a skip fails the run.

  On Windows a missing dxil.dll is the same kind of error, since Direct3D 12 loads signed DXIL only.
      Exit 2, or with --allow-missing a SKIP line, SPIR-V only, and the .dxil blobs of an earlier run are removed.

Up to date:
  Up-to-date outputs are not rebuilt. It means all of these:
      - Newer than the shader and every .hlsli beside it or in an --include-dir folder.
      - Built by the same DXC (its --version text and path).
      - Built with the same flags (a hash of this script, where the flags are written).
      - Built with the same --include-dir folders, in the same --spirv-only mode.

  These are kept in <output>/compile_shaders.stamp. When they differ, every blob is rebuilt.
  So a DXC upgrade, a flag change or another include folder never leaves stale blobs behind.

Parallel:
  The DXC processes are independent and run in parallel, one per CPU core.

Exit code:
  - 0: ok or skipped on request.
  - 1: a compile error or a bad entry line.
  - 2: DXC or (on Windows) dxil.dll missing without --allow-missing.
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
import tempfile
from pathlib import Path

# The tools share Tools/ToolCommon.py. Isolated mode (python -I) keeps this folder off sys.path, so it is loaded by path (the same
# five lines open every tool; tool_common.load_tool loads the others).
tool_common = sys.modules.get("ToolCommon")

if tool_common is None:
    _spec = importlib.util.spec_from_file_location("ToolCommon", Path(__file__).resolve().with_name("ToolCommon.py"))
    tool_common = sys.modules["ToolCommon"] = importlib.util.module_from_spec(_spec)
    _spec.loader.exec_module(tool_common)

ENTRY_RE = re.compile(r"^\s*//\s*shader:\s*(\w+)\s+(vs|ps|cs)(\s+vulkan1\.3)?\s*$", re.MULTILINE)
ENTRY_LINE_RE = re.compile(r"^\s*//\s*shader:.*$", re.MULTILINE)  # every line meant as an entry line, right or wrong
PARTIAL_SUFFIX = ".part"  # a blob that is being written
EXIT_TOOL_MISSING = 2  # dxc, or dxil.dll on Windows
STAGE_PROFILES = {"vs": "vs_6_0", "ps": "ps_6_0", "cs": "cs_6_0"}
BLOB_SUFFIXES = ("dxil", "spv")
STAMP_FILE_NAME = "compile_shaders.stamp"  # in the output folder: which DXC, flags and include folders built the blobs there
OUTPUT_LIST_FILE_NAME = "compile_shaders.outputs"  # in the output folder: the blob names the last run was meant to write
# What a run keeps beside the blobs for its own next run (the stamp names this machine's DXC and checkout). No program reads
# these, so a tool that packs an app leaves them out.
BOOKKEEPING_PATTERNS = (STAMP_FILE_NAME, OUTPUT_LIST_FILE_NAME, "*" + PARTIAL_SUFFIX)
PARALLEL_COMPILES = os.cpu_count() or 1  # DXC processes at once; each is single-threaded


def build_stamp(dxc, include_dirs, spirv_only=False):
    """Text naming what builds the blobs: DXC's path and --version output, a hash of this script (the flags are written in
    it), the include folders in search order and the --spirv-only mode. Blobs built under another stamp are stale."""

    try:
        version = subprocess.run([str(dxc), "--version"], capture_output=True, text=True, timeout=60).stdout.strip()
    except (OSError, subprocess.SubprocessError):
        version = "unknown"

    script_hash = hashlib.sha256(Path(__file__).read_bytes()).hexdigest()
    folders = "".join(f"include {Path(folder).resolve()}\n" for folder in include_dirs)
    mode = "spirv_only\n" if spirv_only else ""

    return f"dxc {dxc}\nversion {version}\nscript {script_hash}\n{folders}{mode}"


def find_dxc(explicit):
    candidates = [explicit, os.environ.get("PRISMLAB_DXC")]

    for candidate in candidates:
        if candidate and Path(candidate).is_file():
            return Path(candidate)

    # The Vulkan SDK's dxc first, then the one on PATH: there the Windows SDK's may be found, which cannot emit SPIR-V and
    # so counts as missing.
    found = tool_common.find_vulkan_tool("dxc")

    return Path(found) if found and emits_spirv(found) else None


def emits_spirv(dxc):
    """True when this DXC was built with its SPIR-V back end: only compiling something tells (--help lists -spirv either way)."""

    with tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as folder:
        source = Path(folder) / "probe.hlsl"
        source.write_text("float4 PSMain() : SV_Target0 { return 1.0; }\n", encoding="utf-8")
        command = [dxc, "-spirv", "-T", "ps_6_0", "-E", "PSMain", "-Fo", str(source.with_suffix(".spv")), str(source)]

        try:
            return subprocess.run(command, capture_output=True, timeout=60).returncode == 0
        except (OSError, subprocess.SubprocessError):
            return False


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


def stale_blobs(out_dir, shader_names, expected_names):
    """The blobs in out_dir that this run does not write: names the last run listed, and every <shader>.<entry> blob of the
    shaders in `shader_names`, less `expected_names`."""

    list_path = out_dir / OUTPUT_LIST_FILE_NAME
    listed = list_path.read_text(encoding="utf-8").splitlines() if list_path.is_file() else []
    names = {name for name in listed if Path(name).name == name}  # a plain file name: never a path outside out_dir

    for shader_name in shader_names:
        for suffix in BLOB_SUFFIXES:
            names.update(path.name for path in out_dir.glob(f"{glob.escape(shader_name)}.*.{suffix}"))

    return sorted(out_dir / name for name in names - expected_names if (out_dir / name).is_file())


def compile_one(dxc, env, include_dirs, source, entry, stage, spirv, out, target_env="vulkan1.1"):
    profile = STAGE_PROFILES[stage] if target_env == "vulkan1.1" else STAGE_PROFILES[stage].replace("6_0", "6_6")
    partial = out.with_name(out.name + PARTIAL_SUFFIX)  # DXC writes here; a run that is killed leaves no half blob under the real name
    args = [str(dxc), "-T", profile, "-E", entry, "-Fo", str(partial), "-O3", "-Zpr", str(source)]

    for include_dir in include_dirs:
        args += ["-I", str(include_dir)]  # where #include "GpuStructs.generated.hlsli" (written by metagen) is found

    if spirv:
        args[1:1] = ["-spirv", f"-fspv-target-env={target_env}", "-fvk-use-dx-layout"]

    result = subprocess.run(args, capture_output=True, text=True, env=env)

    if result.returncode != 0:
        partial.unlink(missing_ok=True)
        print(f"FAIL {source.name} {entry} ({'spirv' if spirv else 'dxil'}):\n{result.stdout}{result.stderr}")

        return False

    try:
        os.replace(partial, out)  # the blob appears whole or not at all, so the up-to-date test never trusts a cut-off file
    except OSError as error:  # the blob is open in a running editor (PermissionError), or the compiler wrote nothing (FileNotFoundError)
        partial.unlink(missing_ok=True)
        print(f"FAIL {source.name} {entry} ({'spirv' if spirv else 'dxil'}): cannot write {out.name}: {error}")

        return False

    return True


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("source_dir", nargs="?")  # absent only with --check-dxc
    parser.add_argument("output_dir", nargs="?")
    parser.add_argument("--check-dxc", action="store_true", help="only look for DXC: exit 0 when found, 2 (with the reason) when not")
    parser.add_argument("--dxc")
    parser.add_argument("--force", action="store_true")
    parser.add_argument("--allow-missing", action="store_true", help="a missing DXC prints SKIP and exits 0 instead of failing")

    parser.add_argument(
        "--include-dir",
        action="append",
        default=[],
        help="an extra folder of .hlsli files for #include (repeatable): the generated GpuStructs.generated.hlsli",
    )

    parser.add_argument("--spirv-only", action="store_true", help="compile SPIR-V blobs only, skipping DXIL and dxil.dll lookup")
    args = parser.parse_args()

    if not args.check_dxc and (args.source_dir is None or args.output_dir is None):
        parser.error("source_dir and output_dir are required (except with --check-dxc)")

    dxc = find_dxc(args.dxc)

    if args.check_dxc and dxc is not None:
        print(f"dxc {dxc}")

        return 0

    if dxc is None:
        if args.allow_missing or args.check_dxc:  # --check-dxc reports the same SKIP text, with exit 2
            print(
                "SKIP compile_shaders: dxc not found, or it cannot write SPIR-V (install the Vulkan SDK and set VULKAN_SDK, or set PRISMLAB_DXC to dxc; see Docs/BUILDING.md)"
            )

            return EXIT_TOOL_MISSING if args.check_dxc else 0

        print(
            "FAIL compile_shaders: dxc not found, or it cannot write SPIR-V (install the Vulkan SDK and set VULKAN_SDK, or set PRISMLAB_DXC to dxc, see Docs/BUILDING.md; --allow-missing skips instead)"
        )

        return EXIT_TOOL_MISSING

    env = dict(os.environ)
    dxil_dir = None if args.spirv_only else find_dxil_dir(dxc)
    # Direct3D 12 refuses the unsigned DXIL of a DXC without dxil.dll
    builds_dxil = not args.spirv_only and (dxil_dir is not None or os.name != "nt")

    if not builds_dxil and not args.spirv_only:
        missing = "dxil.dll not found beside dxc or in the Windows SDK, so DXIL cannot be signed"

        if not args.allow_missing:
            print(f"FAIL compile_shaders: {missing} (--allow-missing builds SPIR-V only)")

            return EXIT_TOOL_MISSING

        print(f"SKIP compile_shaders DXIL: {missing}")

    if dxil_dir is not None:
        env["PATH"] = str(dxil_dir) + os.pathsep + env.get("PATH", "")

    out_dir = Path(args.output_dir)
    out_dir.mkdir(parents=True, exist_ok=True)

    for left_over in out_dir.glob("*" + PARTIAL_SUFFIX):  # of a run that was killed
        try:
            left_over.unlink()
        except OSError as error:  # still open elsewhere: the next compile of that blob replaces it
            print(f"warning: cannot remove {left_over.name}: {error}")

    # Another DXC, other flags or other include folders than the blobs there were built with: rebuild them all.
    stamp_path = out_dir / STAMP_FILE_NAME
    stamp = build_stamp(dxc, args.include_dir, args.spirv_only)
    is_stamp_current = stamp_path.is_file() and stamp_path.read_text(encoding="utf-8") == stamp
    force = args.force or not is_stamp_current

    # Include files stay readable at run time: the model viewer prepends PBRLighting.hlsli to generated material shaders.
    for include in sorted(Path(args.source_dir).glob("*.hlsli")):
        (out_dir / include.name).write_bytes(include.read_bytes())

    sources = sorted(Path(args.source_dir).glob("*.hlsl"))
    wanted = []  # (newest input time, job) of every blob this run is meant to leave in the output folder
    bad_lines = 0  # entry lines ENTRY_RE rejects

    for source in sources:
        text = source.read_text(encoding="utf-8")

        for line in (found.strip() for found in ENTRY_LINE_RE.findall(text)):
            if not ENTRY_RE.match(line):
                print(f"FAIL {source.name}: not an entry line: {line}")
                bad_lines += 1

        # A shader is as new as its newest include (the .hlsli files beside it).
        include_folders = [Path(args.source_dir)] + [Path(folder) for folder in args.include_dir]
        newest = max(
            [source.stat().st_mtime] + [include.stat().st_mtime for folder in include_folders for include in folder.glob("*.hlsli")]
        )

        for entry, stage, vulkan13 in ENTRY_RE.findall(text):
            outputs = ((True, "spv"),) if vulkan13 else ((False, "dxil"), (True, "spv"))

            for spirv, suffix in outputs:
                if not spirv and not builds_dxil:
                    continue

                out = out_dir / f"{source.stem}.{entry}.{suffix}"
                target_env = "vulkan1.3" if vulkan13 else "vulkan1.1"
                wanted.append((newest, (source, entry, stage, spirv, out, target_env)))

    expected_names = {job[4].name for _, job in wanted}
    removed = stale_blobs(out_dir, [source.stem for source in sources], expected_names)

    for path in removed:
        path.unlink()
        print(f"removed {path.name}: no entry point writes it")

    (out_dir / OUTPUT_LIST_FILE_NAME).write_text("".join(f"{name}\n" for name in sorted(expected_names)), encoding="utf-8")
    # (source, entry, stage, spirv, out, target_env) of every blob to build
    jobs = [job for newest, job in wanted if force or not job[4].exists() or job[4].stat().st_mtime < newest]

    with concurrent.futures.ThreadPoolExecutor(max_workers=PARALLEL_COMPILES) as pool:
        results = list(pool.map(lambda job: compile_one(dxc, env, args.include_dir, *job), jobs))

    built = sum(1 for ok in results if ok)
    failed = len(results) - built

    if failed == 0 and bad_lines == 0:
        stamp_path.write_text(stamp, encoding="utf-8")
    elif failed and stamp_path.is_file():
        stamp_path.unlink()  # a failed blob is missing or stale: the next run rebuilds everything

    dxil_state = "not used (--spirv-only)" if args.spirv_only else f"in {dxil_dir}" if dxil_dir else "not found"

    print(
        f"compile_shaders: dxc {dxc}, dxil.dll {dxil_state}, "
        f"built {built}, failed {failed}, bad entry lines {bad_lines}, removed {len(removed)}, {PARALLEL_COMPILES} at once"
        f"{'' if is_stamp_current else ', new stamp: all rebuilt'}"
    )

    return 1 if failed or bad_lines else 0


if __name__ == "__main__":
    sys.exit(main())
