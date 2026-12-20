# Tools/ToolCommon.py
"""What the Python tools of this folder share: loading each other, finding Vulkan SDK programs, reading a PNG header.

The tools run as `python -I Tools/<name>.py`, and isolated mode leaves the script's own folder off sys.path, so they cannot
`import` each other. Each one starts with the same four-line bootstrap (copy it from Tools/Check.py) that loads THIS file by
path; every other tool is then `tool_common.load_tool("Toolchains")`. Before this file the loader was written out in
Check.py (three times), Sanitize.py, SceneScreenshots.py, Android.py and Toolchains.py.

Tables that name build presets live in Tools/Toolchains.py (PRESETS, SANITIZER_PRESETS, WINDOWS_PRESETS, CROSS_PRESETS,
STEP_TIMEOUT_SECONDS); the tools import them from there instead of keeping their own copies.
"""

import argparse
import importlib.util
import json
import os
import re
import shutil
import struct
import sys
from pathlib import Path

sys.dont_write_bytecode = True

TOOLS = Path(__file__).resolve().parent
ROOT = TOOLS.parent
PNG_SIGNATURE = b"\x89PNG\r\n\x1a\n"
PNG_HEADER_BYTES = 26  # signature (8) + IHDR length and type (8) + width, height, bit depth, colour type (10)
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


def parse_size(value):  # argparse type of the launchers' --size: WIDTHxHEIGHT, both positive (was Tools/window_size.py)
    match = re.fullmatch(r"([0-9]+)x([0-9]+)", value)
    if not match or any(int(part) < 1 or int(part) > 2147483647 for part in match.groups()):
        raise argparse.ArgumentTypeError("size must be WIDTHxHEIGHT with positive integer dimensions")
    return value


def read_png_header(data):
    """(width, height, bit depth, colour type) from the first bytes of a PNG file, or None when `data` is not a PNG."""
    if len(data) < PNG_HEADER_BYTES or data[:8] != PNG_SIGNATURE:
        return None
    return struct.unpack(">IIBB", data[16:PNG_HEADER_BYTES])
