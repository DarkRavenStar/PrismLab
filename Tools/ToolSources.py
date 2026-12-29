# Tools/ToolSources.py
"""Whether a program of Tools/Bin was built from the sources of this checkout. The dates of the files do not say it: a clone gives
every source the time of the clone, and a program from a release archive has the archive's date.

Usage: python -IB Tools/ToolSources.py <Metagen|CodeFormat|PrismLabLint>   print the source hash of this checkout

A program prints the hash of the sources it was built from with --source-hash; Tools/Common/SourceHash.cmake builds it in and says
how the hash is made. Tools/Common/ToolSources.txt lists the sources. Tools/TestToolSources.py checks that both give one value."""

import hashlib
import os
import sys

sys.dont_write_bytecode = True  # only light modules are imported up front: Tools/Lint.py loads this file on every run
ROOT = os.path.dirname(os.path.dirname(os.path.realpath(__file__)))
SOURCE_LIST = "Tools/Common/ToolSources.txt"
SOURCE_SUFFIXES = (".h", ".cpp", ".inl", ".cmake", ".txt")  # of the files below a listed folder, as in SourceHash.cmake
UNKNOWN_HASH = "unknown"  # what a program built outside the repository prints
ANSWER_TIMEOUT_SECONDS = 10  # a program that waits for input is not one of ours


def source_files(tool, root=ROOT):
    """The files `tool` is built from; none when one of the listed paths is not there."""

    with open(os.path.join(root, SOURCE_LIST), encoding="utf-8") as rows:
        paths = [row.split(None, 1)[1].strip() for row in rows if row.startswith(tool + " ")]

    files = []

    for path in paths:
        absolute = os.path.join(root, *path.split("/"))

        if os.path.isdir(absolute):
            for folder, _, names in os.walk(absolute):
                files += [os.path.join(folder, name) for name in names if name.endswith(SOURCE_SUFFIXES)]
        elif os.path.isfile(absolute):
            files.append(absolute)
        else:
            return []

    return files


def source_hash(tool, root=ROOT):
    """The hash of the sources of `tool` in this checkout; UNKNOWN_HASH without sources."""

    lines = []

    for path in source_files(tool, root):
        with open(path, "rb") as source:
            text = source.read().replace(b"\r\n", b"\n")

        relative = os.path.relpath(path, root).replace(os.sep, "/").lower()
        lines.append(f"{relative} {hashlib.sha256(text).hexdigest()}\n")

    return hashlib.sha256("".join(sorted(lines)).encode("utf-8")).hexdigest() if lines else UNKNOWN_HASH


def program_hash(program):
    """What `program --source-hash` prints; "" for an older program without the option and for one that does not run here."""

    import subprocess

    try:
        answer = subprocess.run(
            [str(program), "--source-hash"],
            stdin=subprocess.DEVNULL,
            capture_output=True,
            text=True,
            errors="replace",
            timeout=ANSWER_TIMEOUT_SECONDS,
        )
    except (OSError, subprocess.SubprocessError):
        return ""

    return answer.stdout.strip() if answer.returncode == 0 else ""


def is_tool_current(program, tool, root=ROOT):
    """True when `program` exists, runs here and was built from the sources of this checkout."""

    if not os.path.isfile(program):
        return False

    expected = source_hash(tool, root)

    return expected != UNKNOWN_HASH and program_hash(program) == expected


def publish_tool(built, target):
    """Copies a built program to its place in Tools/Bin. False when that fails (the program there is running): the caller goes on
    with the built one."""

    import shutil

    try:
        os.makedirs(os.path.dirname(target), exist_ok=True)
        shutil.copyfile(built, target)
        shutil.copymode(built, target)
    except OSError:
        return False

    return True


if __name__ == "__main__":
    if len(sys.argv) != 2 or not source_files(sys.argv[1]):
        sys.exit(__doc__)

    print(source_hash(sys.argv[1]))
