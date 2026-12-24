# Tools/ToolCommon.py
"""What the Python tools of this folder share: loading each other, finding Vulkan SDK programs, reading a PNG header.

The tools run as `python -I Tools/<name>.py`, and isolated mode leaves the script's own folder off sys.path, so they cannot
`import` each other. Each one starts with the same four-line bootstrap (copy it from Tools/Check.py) that loads THIS file by
path; every other tool is then `tool_common.load_tool("Toolchains")`.

Tables that name build presets live in Tools/Toolchains.py (PRESETS, SANITIZER_PRESETS, WINDOWS_PRESETS, CROSS_PRESETS,
STEP_TIMEOUT_SECONDS); the tools import them from there instead of keeping their own copies.
"""

import argparse
import contextlib
import importlib.util
import json
import os
import re
import shutil
import struct
import subprocess
import sys
import time
from pathlib import Path

sys.dont_write_bytecode = True

TOOLS = Path(__file__).resolve().parent
ROOT = TOOLS.parent
PNG_SIGNATURE = b"\x89PNG\r\n\x1a\n"
PNG_HEADER_BYTES = 26  # signature (8) + IHDR length and type (8) + width, height, bit depth, colour type (10)
SUBMODULE_LOCK_NAME = "prismlab-submodules.lock"  # in the git folder of this checkout or worktree
LOCK_RETRY_SECONDS = 1
# Where this machine keeps the programs the repository does not ship (Vulkan SDK, compilers, Android and OpenHarmony SDKs).
# Lookup order everywhere: the environment variable, then this per-user file (CMake's own untracked file, listed in .gitignore),
# then PATH. No drive letter or install folder is written into the repository. Variables and an example: CMakeUserPresets.example.json.
USER_PRESETS_FILE = ROOT / "CMakeUserPresets.json"
LOCAL_PATHS_PRESET = "prismlab-local"  # the hidden configure preset of the user file whose "environment" holds the paths
PLACEHOLDER_START = "<"  # CMakeUserPresets.example.json writes "<path to ...>": a line copied and not filled in sets nothing

_loaded = {}


def read_local_settings(path=USER_PRESETS_FILE):
    """The `environment` of the preset LOCAL_PATHS_PRESET in CMakeUserPresets.json as a dict (empty when the file or the preset
    is missing or unreadable). Values with a CMake macro are skipped, except ${sourceDir}, and so are values that still hold the
    example file's placeholder (they start with PLACEHOLDER_START); a missing file is the normal case."""
    try:
        document = json.loads(Path(path).read_text(encoding="utf-8"))
    except (OSError, ValueError):
        return {}
    settings = {}
    for preset in document.get("configurePresets", []):
        if preset.get("name") == LOCAL_PATHS_PRESET:
            for name, value in (preset.get("environment") or {}).items():
                if isinstance(value, str) and value and not value.startswith(PLACEHOLDER_START):
                    value = value.replace("${sourceDir}", ROOT.as_posix())
                    if "$" not in value:
                        settings[name] = value
    return settings


def apply_local_settings():
    """Puts the per-user settings into os.environ for every variable the environment does not already set, so each lookup in the
    tools (and every program they start: cmake, ctest, the tests) sees the same value. The environment wins over the file."""
    for name, value in read_local_settings().items():
        os.environ.setdefault(name, value)


apply_local_settings()


def load_tool(name):
    """The module of Tools/<name>.py, loaded once per process. It is entered in the cache before it runs, so two tools that load
    each other (Toolchains.py and Android.py) get the partly initialised module of the other instead of recursing."""
    if name in _loaded:
        return _loaded[name]
    spec = importlib.util.spec_from_file_location(name, TOOLS / (name + ".py"))
    module = importlib.util.module_from_spec(spec)
    _loaded[name] = module
    try:
        spec.loader.exec_module(module)
    except BaseException:
        del _loaded[name]
        raise
    return module


@contextlib.contextmanager
def exclusive_lock(path, waiting_message):
    """Holds an operating system lock on `path` while the block runs, waiting for another process that holds it. The system
    drops the lock when the holder dies, so a closed terminal leaves nothing stale."""
    with open(path, "a+b") as handle:
        if os.name == "nt":
            import msvcrt

            def take():
                handle.seek(0)
                msvcrt.locking(handle.fileno(), msvcrt.LK_NBLCK, 1)

            def drop():
                handle.seek(0)
                msvcrt.locking(handle.fileno(), msvcrt.LK_UNLCK, 1)

        else:
            import fcntl

            def take():
                fcntl.flock(handle, fcntl.LOCK_EX | fcntl.LOCK_NB)

            def drop():
                fcntl.flock(handle, fcntl.LOCK_UN)

        waiting = False
        while True:
            try:
                take()
                break
            except OSError:
                if not waiting:
                    print(waiting_message, flush=True)
                    waiting = True
                time.sleep(LOCK_RETRY_SECONDS)
        try:
            yield
        finally:
            drop()


def submodule_lock_path(root=ROOT):
    path = subprocess.check_output(["git", "rev-parse", "--git-path", SUBMODULE_LOCK_NAME], cwd=root, text=True).strip()
    return Path(root) / path


def fetch_missing_submodules(root=ROOT):
    """`git submodule update --init --recursive` when a top-level submodule is missing, one at a time: VS Code's folder-open task
    and a build started right after opening the folder both arrive here, and git fails when two fetch at once. A folder that
    is not a git checkout is left alone (CMake then names the missing dependency)."""
    if not (Path(root) / ".git").exists():
        return
    with exclusive_lock(submodule_lock_path(root), "waiting for another task that is fetching the submodules"):
        status = subprocess.check_output(["git", "submodule", "status"], cwd=root, text=True)
        if any(line.startswith("-") for line in status.splitlines()):
            subprocess.check_call(["git", "submodule", "update", "--init", "--recursive"], cwd=root)


def find_vulkan_tool(name):
    """A program of the Vulkan SDK (spirv-val, dxc, ...): $VULKAN_SDK/Bin (the variable the SDK installer sets, or the one in
    CMakeUserPresets.json), then PATH.
    Returns the path as a string, or None. The SDK's dxc comes first on purpose: only that build emits SPIR-V."""
    names = (name + ".exe", name) if os.name == "nt" else (name,)
    folders = []
    if os.environ.get("VULKAN_SDK"):
        folders += [Path(os.environ["VULKAN_SDK"]) / "Bin", Path(os.environ["VULKAN_SDK"]) / "bin"]
    for folder in folders:
        for candidate in names:
            if (folder / candidate).is_file():
                return str(folder / candidate)
    return shutil.which(name)


def project_version(root=ROOT):
    """The version of PrismLab, "major.minor.patch", from the project() line of the root CMakeLists.txt."""
    text = (root / "CMakeLists.txt").read_text(encoding="utf-8")
    found = re.search(r"^project\(prismlab VERSION ([0-9]+\.[0-9]+\.[0-9]+) ", text, re.M)
    if found is None:
        raise SystemExit("CMakeLists.txt: no line `project(prismlab VERSION <major>.<minor>.<patch> ...)`")
    return found[1]


def version_code(version):
    """The whole number by which Android and OpenHarmony tell a newer app from an older one: 1.2.3 is 1002003."""
    major, minor, patch = map(int, version.split("."))
    return major * 1_000_000 + minor * 1_000 + patch


def parse_size(value):  # argparse type of the launchers' --size: WIDTHxHEIGHT, both positive
    match = re.fullmatch(r"([0-9]+)x([0-9]+)", value)
    if not match or any(int(part) < 1 or int(part) > 2147483647 for part in match.groups()):
        raise argparse.ArgumentTypeError("size must be WIDTHxHEIGHT with positive integer dimensions")
    return value


def read_png_header(data):
    """(width, height, bit depth, colour type) from the first bytes of a PNG file, or None when `data` is not a PNG."""
    if len(data) < PNG_HEADER_BYTES or data[:8] != PNG_SIGNATURE:
        return None
    return struct.unpack(">IIBB", data[16:PNG_HEADER_BYTES])
