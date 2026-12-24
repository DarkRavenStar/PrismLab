# Source/Editor/Tests/CheckStoppedTour.py
"""Checks that a tour recording ends, and fails, when a step of the tour ends the tour.

Usage: python -I CheckStoppedTour.py <prismlab_editor> <tour file> <output folder>
Exit code: 0 passed, 1 failed.
The tour's first step opens a new document, which stops the tour. The recording once went on writing pictures without an end.
"""

import pathlib
import subprocess
import sys

RUN_TIMEOUT_SECONDS = 60
MESSAGE = "tour recording failed: the tour was stopped"


def main():
    editor, tour, folder = (pathlib.Path(argument).resolve() for argument in sys.argv[1:4])
    folder.mkdir(parents=True, exist_ok=True)
    command = [str(editor), "--tour", str(tour), "--tour-frames", str(folder / "frame-"), "--size", "640x360"]
    failures = []
    try:
        result = subprocess.run(command, capture_output=True, text=True, cwd=folder, timeout=RUN_TIMEOUT_SECONDS)
        text = result.stdout + result.stderr
        print(text[-2000:])
        if result.returncode != 1:
            failures.append(f"the editor exited with {result.returncode}, not 1")
        if MESSAGE not in text:
            failures.append(f"the log does not say '{MESSAGE}'")
    except subprocess.TimeoutExpired:
        failures.append(f"the recording did not end within {RUN_TIMEOUT_SECONDS} s")
    pictures = list(folder.glob("frame-*.png"))
    print(f"{len(pictures)} pictures")
    for picture in pictures:
        picture.unlink()
    for failure in failures:
        print("FAILED:", failure)
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
