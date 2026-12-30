# Tools/RunEditor.py
"""Build the editor, from a fresh clone or an existing one, and optionally start it. The F5 and "Run Editor" tasks call it.

Usage: python -IB Tools/RunEditor.py [--release] [--run] [--preset NAME]
--preset picks another compiler: clang-cl (Windows, Debug only) or window (MinGW, Debug only); the default is the one below.
Fetches the submodules and configures the preset when they are missing, then builds: on Windows the msvc preset through
Tools/Toolchains.py (Debug, or Release with --release), on Linux the linux-gcc preset. After the build it writes
compile_commands.json at the repository root when that is missing or older than a CMake file. --run starts the editor afterwards."""

import argparse
import importlib.util
import os
import pathlib
import subprocess
import sys

# The tools share Tools/ToolCommon.py. Isolated mode (python -I) keeps this folder off sys.path, so it is loaded by path (the same
# five lines as in Tools/Check.py).
tool_common = sys.modules.get("ToolCommon")

if tool_common is None:
    _spec = importlib.util.spec_from_file_location("ToolCommon", pathlib.Path(__file__).resolve().with_name("ToolCommon.py"))
    tool_common = sys.modules["ToolCommon"] = importlib.util.module_from_spec(_spec)
    _spec.loader.exec_module(tool_common)

ROOT = pathlib.Path(__file__).resolve().parent.parent
DEFAULT_PRESET = "msvc" if os.name == "nt" else "linux-gcc"
PRESETS = ("msvc", "clang-cl", "window") if os.name == "nt" else ("linux-gcc", "linux-clang")
PRESET = DEFAULT_PRESET  # set from --preset in main(); the helpers below read it


def call(command):
    subprocess.check_call([str(part) for part in command], cwd=ROOT)


def in_toolchain(*command):
    call([sys.executable, "-IB", ROOT / "Tools" / "Toolchains.py", "run", PRESET, "--", *command])


def main():
    global PRESET
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--preset", choices=PRESETS, default=DEFAULT_PRESET, help="compiler preset to build (default: %(default)s)")
    parser.add_argument("--release", action="store_true", help="build the Release configuration (the msvc preset only)")
    parser.add_argument("--run", action="store_true", help="start the editor after the build")
    options = parser.parse_args()
    PRESET = options.preset

    if options.release and PRESET != "msvc":
        print(f"RunEditor.py: --release changes only the msvc preset; {PRESET} builds Debug", file=sys.stderr)

    tool_common.fetch_missing_submodules()

    # build.ninja is written only by a configure that finished; CMakeCache.txt is left behind by a failed one too.
    build = tool_common.load_tool("Toolchains").build_folder(PRESET)

    if not (build / "build.ninja").is_file():
        in_toolchain("cmake", "--preset", PRESET)

    build_preset = "msvc-release" if PRESET == "msvc" and options.release else PRESET
    in_toolchain("cmake", "--build", "--preset", build_preset)

    # IntelliSense reads compile_commands.json at the repository root. VS Code runs the folder-open task that writes it only
    # when automatic tasks are allowed (off by default), so a build writes it too.
    if (build / "compile_commands.json").is_file():
        call([sys.executable, "-IB", ROOT / "Tools" / "GenCompileCommands.py", "--if-stale", "--from-build", build])

    if options.run:
        configuration = "Release" if PRESET == "msvc" and options.release else "Debug"
        call([build / "Bin" / configuration / ("PrismLabEditor.exe" if os.name == "nt" else "PrismLabEditor")])

    return 0


if __name__ == "__main__":
    try:
        sys.exit(main())
    except subprocess.CalledProcessError as error:
        sys.exit(error.returncode)
