# Tools/RunEditor.py
"""Build the editor, from a fresh clone or an existing one, and optionally start it. The F5 and "Run Editor" tasks call it.

Usage: python -IB Tools/RunEditor.py [--release] [--run] [--preset NAME]
--preset picks another compiler: clang-cl (Windows, Debug only) or window (MinGW, Debug only); the default is the one below.
Fetches the submodules and configures the preset when they are missing, then builds: on Windows the msvc preset through
Tools/Toolchains.py (Debug, or Release with --release), on Linux the linux-gcc preset. --run starts the editor afterwards."""

import argparse
import os
import pathlib
import subprocess
import sys

ROOT = pathlib.Path(__file__).resolve().parent.parent
DEFAULT_PRESET = "msvc" if os.name == "nt" else "linux-gcc"
PRESETS = ("msvc", "clang-cl", "window") if os.name == "nt" else ("linux-gcc", "linux-clang")
PRESET = DEFAULT_PRESET  # set from --preset in main(); the helpers below read it


def call(command):
    subprocess.check_call([str(part) for part in command], cwd=ROOT)


def in_toolchain(*command):
    call([sys.executable, "-IB", ROOT / "Tools" / "Toolchains.py", "run", PRESET, "--", *command])


def has_missing_submodules():
    status = subprocess.check_output(["git", "submodule", "status"], cwd=ROOT, text=True)
    return any(line.startswith("-") for line in status.splitlines())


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

    if has_missing_submodules():
        call(["git", "submodule", "update", "--init", "--recursive"])

    # build.ninja is written only by a configure that finished; CMakeCache.txt is left behind by a failed one too.
    build = ROOT / "build" / PRESET

    if not (build / "build.ninja").is_file():
        in_toolchain("cmake", "--preset", PRESET)

    build_preset = "msvc-release" if PRESET == "msvc" and options.release else PRESET
    in_toolchain("cmake", "--build", "--preset", build_preset)

    if options.run:
        configuration = "Release" if PRESET == "msvc" and options.release else "Debug"
        call([build / "bin" / configuration / ("prismlab_editor.exe" if os.name == "nt" else "prismlab_editor")])

    return 0


if __name__ == "__main__":
    try:
        sys.exit(main())
    except subprocess.CalledProcessError as error:
        sys.exit(error.returncode)
