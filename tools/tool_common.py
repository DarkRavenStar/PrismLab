"""What the Python tools of this folder share: loading each other, finding Vulkan SDK programs, reading a PNG header.

The tools run as `python -I tools/<name>.py`, and isolated mode leaves the script's own folder off sys.path, so they cannot
`import` each other. Each one starts with the same four-line bootstrap (copy it from tools/check.py) that loads THIS file by
path; every other tool is then `tool_common.load_tool("toolchains")`. Before this file the loader was written out in
check.py (three times), sanitize.py, scene_screenshots.py, android.py and toolchains.py.

Tables that name build presets live in tools/toolchains.py (PRESETS, SANITIZER_PRESETS, WINDOWS_PRESETS, CROSS_PRESETS,
STEP_TIMEOUT_SECONDS); the tools import them from there instead of keeping their own copies.
"""
import importlib.util
import os
import shutil
import struct
from pathlib import Path

TOOLS = Path(__file__).resolve().parent
ROOT = TOOLS.parent
PNG_SIGNATURE = b"\x89PNG\r\n\x1a\n"
PNG_HEADER_BYTES = 26  # signature (8) + IHDR length and type (8) + width, height, bit depth, colour type (10)
USUAL_VULKAN_SDK = "C:/VulkanSDK"  # a Windows install that did not set VULKAN_SDK; tried after the variable, before PATH

_loaded = {}


def load_tool(name):
    """The module of tools/<name>.py, loaded once per process. It is entered in the cache before it runs, so two tools that load
    each other (toolchains.py and android.py) get the partly initialised module of the other instead of recursing."""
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
    """A program of the Vulkan SDK (spirv-val, dxc, ...): $VULKAN_SDK/Bin, then the newest C:/VulkanSDK/*/Bin on Windows, then PATH.
    Returns the path as a string, or None. The SDK's dxc comes first on purpose: only that build emits SPIR-V."""
    names = (name + ".exe", name) if os.name == "nt" else (name,)
    folders = []
    if os.environ.get("VULKAN_SDK"):
        folders.append(Path(os.environ["VULKAN_SDK"]) / "Bin")
    if os.name == "nt":
        folders += sorted(Path(USUAL_VULKAN_SDK).glob("*/Bin"), reverse=True)
    for folder in folders:
        for candidate in names:
            if (folder / candidate).is_file():
                return str(folder / candidate)
    return shutil.which(name)


def read_png_header(data):
    """(width, height, bit depth, colour type) from the first bytes of a PNG file, or None when `data` is not a PNG."""
    if len(data) < PNG_HEADER_BYTES or data[:8] != PNG_SIGNATURE:
        return None
    return struct.unpack(">IIBB", data[16:PNG_HEADER_BYTES])
