# Tools/run_editor.py
"""Build the editor, from a fresh clone or an existing one, and optionally start it. The F5 and "Run Editor" tasks call it.

Usage: python -IB Tools/run_editor.py [--release] [--run]
Fetches the submodules and configures the preset when they are missing, then builds: on Windows the msvc preset through
Tools/toolchains.py (Debug, or Release with --release), on Linux the linux-gcc preset. --run starts the editor afterwards."""
import argparse
import os
import pathlib
import subprocess
import sys

ROOT = pathlib.Path(__file__).resolve().parent.parent
PRESET = "msvc" if os.name == "nt" else "linux-gcc"


def call(command):
    subprocess.check_call([str(part) for part in command], cwd=ROOT)


def in_toolchain(*command):
    call([sys.executable, "-IB", ROOT / "Tools" / "toolchains.py", "run", PRESET, "--", *command])


def has_missing_submodules():
    status = subprocess.check_output(["git", "submodule", "status"], cwd=ROOT, text=True)
    return any(line.startswith("-") for line in status.splitlines())


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--release", action="store_true", help="build the Release configuration (Windows)")
    parser.add_argument("--run", action="store_true", help="start the editor after the build")
    options = parser.parse_args()

    if has_missing_submodules():
        call(["git", "submodule", "update", "--init", "--recursive"])

    # build.ninja is written only by a configure that finished; CMakeCache.txt is left behind by a failed one too.
    build = ROOT / "build" / PRESET

    if not (build / "build.ninja").is_file():
        in_toolchain("cmake", "--preset", PRESET)

    build_preset = "msvc-release" if PRESET == "msvc" and options.release else PRESET
    in_toolchain("cmake", "--build", "--preset", build_preset)

    if options.run:
        configuration = ("Release" if options.release else "Debug") if PRESET == "msvc" else ""
        call([build / "bin" / configuration / ("prismlab_editor.exe" if os.name == "nt" else "prismlab_editor")])

    return 0


if __name__ == "__main__":
    try:
        sys.exit(main())
    except subprocess.CalledProcessError as error:
        sys.exit(error.returncode)
