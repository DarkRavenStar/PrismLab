# Tools/ToolCommon.py
"""What the Python tools of this folder share: loading each other, finding Vulkan SDK programs, reading a PNG header, packing the
phone packages' preview shader cache.

It also holds the command line of the tools that combine several checks (Rule, run_rule).

The tools run as `python -I Tools/<name>.py`, and isolated mode leaves the script's own folder off sys.path, so they cannot
`import` each other. Each one starts with the same five-line bootstrap (copy it from Tools/Check.py) that loads THIS file by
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
import stat
import struct
import subprocess
import sys
import time
from pathlib import Path
from typing import Callable, NamedTuple

sys.dont_write_bytecode = True

TOOLS = Path(__file__).resolve().parent
ROOT = TOOLS.parent
PNG_SIGNATURE = b"\x89PNG\r\n\x1a\n"
PNG_HEADER_BYTES = 26  # signature (8) + IHDR length and type (8) + width, height, bit depth, colour type (10)
SUBMODULE_LOCK_NAME = "prismlab-submodules.lock"  # in the git folder of this checkout or worktree
LOCK_RETRY_SECONDS = 1
# Where this machine keeps the programs the repository does not ship (Vulkan SDK, compilers, Android and OpenHarmony/HarmonyOS SDKs).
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
    """The whole number by which Android and OpenHarmony/HarmonyOS tell a newer app from an older one: 1.2.3 is 1002003."""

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


def is_link(path):
    """True for a symbolic link and, on Windows, a junction: removing it must not touch what it points at."""

    path = Path(path)

    if path.is_symlink():
        return True

    if os.name != "nt":
        return False

    try:
        return bool(os.lstat(path).st_file_attributes & stat.FILE_ATTRIBUTE_REPARSE_POINT)
    except OSError:
        return False


def is_directory_link(path):
    """True for a link that Windows removes as a folder (a directory symbolic link or a junction); a file link is removed as a file.
    Elsewhere one call removes every link, so this is False."""

    if os.name != "nt":
        return False

    try:
        return bool(os.lstat(path).st_file_attributes & stat.FILE_ATTRIBUTE_DIRECTORY)
    except OSError:
        return False


def remove_link(path):
    """Removes the link `path` and nothing it points at; stops with a message when the system refuses."""

    try:
        if is_directory_link(path):
            os.rmdir(path)
        else:
            os.unlink(path)
    except OSError as error:
        raise SystemExit(f"cannot remove the link {path}: {error}")


def generate_preview_cache(shaders, destination, executable=None):
    """Fills the folder `destination` with the material preview shaders of the desktop build, for a phone package: the cache tool of
    that build (`executable`, else found beside the compiled `shaders`) writes them."""

    shaders = Path(shaders).resolve()

    if not any(shaders.glob("*.spv")):
        raise SystemExit(f"no compiled shaders in {shaders}")

    name = "PrismLabPreviewCache.exe" if os.name == "nt" else "PrismLabPreviewCache"

    if executable:
        tool = Path(executable).resolve()
    else:
        candidates = [shaders.parent / name, shaders.parent.parent / name]
        candidates += list(shaders.parent.rglob(name))
        tool = next((path for path in candidates if path.is_file()), None)

    if not tool or not tool.is_file():
        raise SystemExit("desktop PrismLabPreviewCache not found; pass --preview-cache-tool")

    destination = Path(destination)
    resolved = destination.resolve()

    if resolved == shaders or resolved in shaders.parents or resolved in tool.parents or resolved == ROOT or resolved in ROOT.parents:
        raise SystemExit(f"{resolved} holds the shaders, repository or cache tool: pass a folder of its own")

    if is_link(destination):  # only the link goes: a folder it points at is not ours to empty
        remove_link(destination)
    else:
        shutil.rmtree(destination, ignore_errors=True)

    destination.mkdir(parents=True)
    subprocess.run([str(tool), str(destination)], check=True, stdin=subprocess.DEVNULL)

    if not any(destination.glob("*.bin")):
        raise SystemExit("preview shader cache is empty")


class Rule(NamedTuple):
    """One row of a tool that holds several checks."""

    name: str
    run: Callable[[list[str]], int]  # takes the arguments after `--rule <name>`, returns the exit code
    description: str


def run_rule(program, rules, arguments):
    """The command line of a tool that holds several checks: `--list`, or `--rule <name>` and the rule's own arguments.
    Returns the exit code."""

    if arguments == ["--list"]:
        width = max(len(rule.name) for rule in rules)

        for rule in rules:
            print(f"{rule.name:<{width}}  {rule.description}")

        return 0

    if len(arguments) >= 2 and arguments[0] == "--rule":
        for rule in rules:
            if rule.name == arguments[1]:
                return rule.run(arguments[2:])

    names = "|".join(rule.name for rule in rules)
    print(f"usage: python -I {program} --list | --rule <{names}> [the rule's arguments]", file=sys.stderr)

    return 2
