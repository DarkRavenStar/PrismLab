# Tools/Setup.py
"""Installs what the desktop build of PrismLab needs, then builds and starts the editor. Setup.bat and Setup.sh find Python and call it.

Usage: python -I Tools/Setup.py [--check] [--yes] [--no-build]
--check     only list what is found and what is missing (exit code 1 when something is missing); installs and builds nothing
--yes       install without asking, and accept the licences of the packages
--no-build  stop after installing

Windows packages come from winget, which checks the hash of every download; Linux packages come from apt (tested on Ubuntu 24.04).
Not installed: the Android and OpenHarmony SDKs, which only the phone builds need, and on Linux the Vulkan SDK (Docs/BUILDING.md)."""

import argparse
import importlib.util
import os
import re
import shutil
import subprocess
import sys
from pathlib import Path
from typing import Callable, NamedTuple

# The tools share Tools/ToolCommon.py. Isolated mode (python -I) keeps this folder off sys.path, so it is loaded by path (the same
# five lines as in Tools/Check.py).
tool_common = sys.modules.get("ToolCommon")
if tool_common is None:
    _spec = importlib.util.spec_from_file_location("ToolCommon", Path(__file__).resolve().with_name("ToolCommon.py"))
    tool_common = sys.modules["ToolCommon"] = importlib.util.module_from_spec(_spec)
    _spec.loader.exec_module(tool_common)

ROOT = Path(__file__).resolve().parent.parent
GUIDE = "Docs/BUILDING.md"
MINIMUM_CMAKE = (3, 25)  # version 6 of CMakePresets.json
# The desktop compiler and what CMake needs for Windows programs; the installer shows its progress and asks nothing.
BUILD_TOOLS_ARGUMENTS = "--wait --passive --norestart --add Microsoft.VisualStudio.Workload.VCTools --includeRecommended"
# What the Linux build needs, the same list as in Docs/BUILDING.md (Tools/TestTools.py compares them).
APT_PACKAGES = (
    "build-essential git python3 ninja-build cmake clang libx11-dev libxext-dev libxrandr-dev libxcursor-dev libxi-dev libxss-dev "
    "libxfixes-dev libwayland-dev libxkbcommon-dev libegl1-mesa-dev libgl1-mesa-dev libasound2-dev libpulse-dev "
    "libdrm-dev libgbm-dev libudev-dev"
).split()


class Need(NamedTuple):
    """One program of the build."""

    name: str
    purpose: str
    find: Callable[[], str]  # where it is or its version; an empty text when it is missing
    package: str  # the winget package
    version: str = ""  # the version PrismLab is tested with; empty: the newest one
    arguments: str = ""  # replaces the arguments winget gives the installer


def cmake_version(text):
    """(major, minor) from the output of `cmake --version`, or None."""
    found = re.search(r"cmake version (\d+)\.(\d+)", text)
    return (int(found[1]), int(found[2])) if found else None


def find_cmake():
    program = shutil.which("cmake")
    result = tool_common.load_tool("Toolchains").run_quiet([program, "--version"]) if program else None
    version = cmake_version(result.stdout) if result else None
    return f"{version[0]}.{version[1]}" if version and version >= MINIMUM_CMAKE else ""


def find_visual_studio():
    return str(tool_common.load_tool("Toolchains").search_visual_studio() or "")


def find_shader_compiler():
    return str(tool_common.load_tool("CompileShaders").find_dxc(None) or "")


def on_path(name):
    return lambda: shutil.which(name) or ""


WINDOWS_NEEDS = (
    Need("Git", "fetches the libraries", on_path("git"), "Git.Git"),
    Need("CMake", f"configures the build ({MINIMUM_CMAKE[0]}.{MINIMUM_CMAKE[1]} or newer)", find_cmake, "Kitware.CMake", "4.1.1"),
    Need("Ninja", "runs the build", on_path("ninja"), "Ninja-build.Ninja"),
    Need(
        "Visual Studio C++",
        "the compiler (several GB)",
        find_visual_studio,
        "Microsoft.VisualStudio.2022.BuildTools",
        arguments=BUILD_TOOLS_ARGUMENTS,
    ),
    Need("Vulkan SDK", "the shader compiler", find_shader_compiler, "KhronosGroup.VulkanSDK", "1.4.321.1"),
)


def missing_needs(needs):
    """Prints one line per program and returns the missing ones."""
    missing = []
    for need in needs:
        place = need.find()
        print(f"  {'found  ' if place else 'MISSING'}  {need.name:<18} {place or need.purpose}")
        if not place:
            missing.append(need)
    return missing


def winget_command(need, accept):
    command = ["winget", "install", "--id", need.package, "--exact", "--source", "winget"]
    if need.version:
        command += ["--version", need.version]
    if need.arguments:
        command += ["--override", need.arguments]
    if accept:
        command += ["--accept-package-agreements", "--accept-source-agreements"]
    return command


def missing_apt_packages():
    result = subprocess.run(["dpkg-query", "-W", "-f=${Package} ${db:Status-Status}\n", *APT_PACKAGES], capture_output=True, text=True)
    installed = {line.split()[0] for line in result.stdout.splitlines() if line.endswith(" installed")}
    return [name for name in APT_PACKAGES if name not in installed]


def apt_commands(packages, accept, is_root):
    prefix = [] if is_root else ["sudo"]
    return [[*prefix, "apt-get", "update"], [*prefix, "apt-get", "install", *(["--yes"] if accept else []), *packages]]


def read_installed_environment():
    """Puts what the installers wrote into this process: a program that is running keeps the PATH it was started with."""
    import winreg

    places = (
        (winreg.HKEY_LOCAL_MACHINE, r"SYSTEM\CurrentControlSet\Control\Session Manager\Environment"),
        (winreg.HKEY_CURRENT_USER, "Environment"),
    )
    folders = os.environ.get("PATH", "").split(os.pathsep)
    for root, key_name in places:
        with winreg.OpenKey(root, key_name) as key:
            for name in ("Path", "VULKAN_SDK"):
                try:
                    value = os.path.expandvars(winreg.QueryValueEx(key, name)[0])
                except OSError:
                    continue
                if name == "Path":
                    folders += value.split(os.pathsep)
                else:
                    os.environ.setdefault(name, value)
    os.environ["PATH"] = os.pathsep.join(dict.fromkeys(folder for folder in folders if folder))  # each once, in this order


def agreed(question):
    try:
        return input(f"{question} [y/N] ").strip().lower() in ("y", "yes")
    except EOFError:
        return False


def install_on_windows(options):
    """True when every program is there at the end."""
    missing = missing_needs(WINDOWS_NEEDS)
    if not missing or options.check:
        return not missing
    if not shutil.which("winget"):
        print(
            f"winget is missing: install 'App Installer' from the Microsoft Store and start again, or install the programs by hand ({GUIDE})."
        )
        return False
    if not options.yes and not agreed("Install what is missing with winget? Windows may ask for permission for each program."):
        return False
    for need in missing:
        print(f"\nInstalling {need.name} ...", flush=True)
        subprocess.run(winget_command(need, options.yes))  # what counts is whether the program is there afterwards
    read_installed_environment()
    print("\nAfter installing:")
    missing = missing_needs(WINDOWS_NEEDS)
    if any(need.find is find_visual_studio for need in missing):
        # winget adds nothing to a Visual Studio that is there already
        print("If Visual Studio is installed, open 'Visual Studio Installer', choose Modify and tick 'Desktop development with C++'.")
    return not missing


def install_on_linux(options):
    """True when every package is there and CMake is new enough."""
    if not shutil.which("apt-get"):
        print(
            f"This system has no apt-get. Install the counterparts of these packages by hand, then run Tools/RunEditor.py --run ({GUIDE}):"
        )
        print("  " + " ".join(APT_PACKAGES))
        return False
    missing = missing_apt_packages()
    print("  MISSING  " + " ".join(missing) if missing else "  found    every package of the build")
    if missing and not options.check and (options.yes or agreed("Install them with apt-get?")):
        is_root = os.geteuid() == 0
        if not is_root and not shutil.which("sudo"):
            print("This user has no sudo. Run this as root, then start the setup again:")
            print("  apt-get install " + " ".join(missing))
            return False
        for command in apt_commands(missing, options.yes, is_root):
            print("\n" + " ".join(command), flush=True)
            if subprocess.run(command).returncode:
                return False
        missing = missing_apt_packages()
    if missing:
        return False
    if not find_cmake():
        print(
            f"  MISSING  CMake {MINIMUM_CMAKE[0]}.{MINIMUM_CMAKE[1]} or newer: this system's package is older. {GUIDE} (6. Linux) names a newer one."
        )
        return False
    if not find_shader_compiler():
        print(f"  Without the Vulkan SDK the editor shows a placeholder instead of the 3D picture. {GUIDE} says where to get it.")
    return True


def build_commands(windows, has_git_data):
    """A ZIP download holds no git data, so Deps.py clones the libraries there; RunEditor.py fetches them in a clone."""
    fetch = [] if has_git_data else [[sys.executable, "-I", "Tools/Deps.py", "init"]]
    release = ["--release"] if windows else []  # the only preset with a Release build that RunEditor.py starts is msvc
    return [*fetch, [sys.executable, "-IB", "Tools/RunEditor.py", *release, "--run"]]


def main(arguments=None):
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--check", action="store_true", help="only list what is found and what is missing")
    parser.add_argument("--yes", action="store_true", help="install without asking, and accept the licences of the packages")
    parser.add_argument("--no-build", action="store_true", help="stop after installing")
    options = parser.parse_args(arguments)
    windows = os.name == "nt"

    print("PrismLab needs:")
    if not (install_on_windows(options) if windows else install_on_linux(options)):
        print(f"\nSomething is still missing. {GUIDE} explains each program; run the setup again when it is installed.")
        return 1
    if options.check or options.no_build:
        print(f"\nEverything is there. To build and start the editor, run {'Setup.bat' if windows else './Setup.sh'} without options.")
        return 0

    print("\nBuilding the editor. The first build takes a while; the editor starts when it is done.", flush=True)
    for command in build_commands(windows, (ROOT / ".git").exists()):
        code = subprocess.run(command, cwd=ROOT).returncode
        if code:
            print(f"\nThis step failed: {' '.join(command[1:])}. Docs/TROUBLESHOOTING.md lists the known causes.")
            return code
    return 0


if __name__ == "__main__":
    sys.exit(main())
