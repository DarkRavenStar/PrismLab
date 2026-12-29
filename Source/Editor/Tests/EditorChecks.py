# Source/Editor/Tests/EditorChecks.py
"""The tests that start the built editor in a hidden window and judge what it does from outside. Each is one rule of the table
RULES at the end of this file.

Usage: python -I EditorChecks.py --list                                                          the rules, one line each
       python -I EditorChecks.py --rule console-window <PrismLabEditor> <tour file> <output folder>
       python -I EditorChecks.py --rule frame-sequence <PrismLabEditor> <tour file> <output folder> <width> <height>
       python -I EditorChecks.py --rule stopped-tour <PrismLabEditor> <tour file> <output folder>
Exit code: 0 passed, 1 failed, 2 wrong usage, 77 skipped. What each rule checks is written above its code.
"""

import ctypes
import importlib.util
import re
import struct
import subprocess
import sys
import time
import zlib
from pathlib import Path

# Loaded by path, as the tools load each other: isolated mode (python -I) keeps Tools/ off sys.path.
tool_common = sys.modules.get("ToolCommon")

if tool_common is None:
    _spec = importlib.util.spec_from_file_location("ToolCommon", Path(__file__).resolve().parents[3] / "Tools" / "ToolCommon.py")
    tool_common = sys.modules["ToolCommon"] = importlib.util.module_from_spec(_spec)
    _spec.loader.exec_module(tool_common)

FRAME_PREFIX = "frame-"
SMALL_WINDOW_SIZE = "640x360"  # of the runs whose pictures are not judged


# ---- rule console-window --------------------------------------------------------------------------------------
# The editor, started the way a double-click starts it, keeps no console window that ends it when it is closed.
# The editor gets a console of its own, as from Explorer, but hidden, and plays a tour in a hidden window. A console window that
# still belongs to it after the start is a fault: closing that window ends the process without the question about unsaved changes.

CONSOLE_CLASS = "ConsoleWindowClass"
CLASS_NAME_CAPACITY = 64
SETTLE_SECONDS = 1.0  # the console exists for a moment before main() runs
WAIT_SECONDS = 15.0
POLL_SECONDS = 0.1
END_TIMEOUT_SECONDS = 30


def has_console_window(process_id):
    from ctypes import wintypes  # Windows only, like this rule

    user32 = ctypes.windll.user32
    found = []

    def visit(window, _):
        name = ctypes.create_unicode_buffer(CLASS_NAME_CAPACITY)
        user32.GetClassNameW(window, name, CLASS_NAME_CAPACITY)
        owner = wintypes.DWORD()
        user32.GetWindowThreadProcessId(window, ctypes.byref(owner))

        if name.value == CONSOLE_CLASS and owner.value == process_id:
            found.append(window)

        return True

    visitor = ctypes.WINFUNCTYPE(wintypes.BOOL, wintypes.HWND, wintypes.LPARAM)
    user32.EnumWindows(visitor(visit), 0)

    return bool(found)


def run_console_window(arguments):
    editor, tour, folder = (Path(argument).resolve() for argument in arguments[:3])
    folder.mkdir(parents=True, exist_ok=True)
    startup = subprocess.STARTUPINFO()
    startup.dwFlags = subprocess.STARTF_USESHOWWINDOW
    startup.wShowWindow = subprocess.SW_HIDE
    command = [str(editor), "--tour", str(tour), "--tour-frames", str(folder / FRAME_PREFIX), "--size", SMALL_WINDOW_SIZE]
    process = subprocess.Popen(command, startupinfo=startup, creationflags=subprocess.CREATE_NEW_CONSOLE, cwd=folder)

    try:
        time.sleep(SETTLE_SECONDS)
        end = time.monotonic() + WAIT_SECONDS

        while process.poll() is None and has_console_window(process.pid):
            if time.monotonic() > end:
                print("FAIL: the editor still owns a console window; closing it would end the editor without a question")

                return 1

            time.sleep(POLL_SECONDS)

        if process.poll() is not None:
            print(f"FAIL: the editor ended (exit code {process.returncode}) while its console window was looked for")

            return 1

        print("the editor let go of its console window and still runs")

        return 0
    finally:
        if process.poll() is None:
            process.terminate()
            process.wait(END_TIMEOUT_SECONDS)


# ---- rule frame-sequence --------------------------------------------------------------------------------------
# A short tour recorded with the native Vulkan renderer in a hidden window writes the right numbered PNG files.
# Exit code 77 = skipped (no Vulkan 1.3 device, or no video device: the editor itself exits 77).
# Checks: the editor exits 0 and says it drew with vulkan-native; the files are numbered 000001 up without a gap; every file is a
# PNG of the window size (IHDR); the first and a later picture are not one colour (decoded here with zlib, no third-party package);
# the frame sequence line counts as many files as exist.

SKIPPED_EXIT_CODE = 77
FRAME_RUN_TIMEOUT_SECONDS = 240
MINIMUM_FILE_COUNT = 3  # the run records at least three frames
COLOUR_TYPE_RGB = 2
COLOUR_TYPE_RGBA = 6
BYTES_PER_PIXEL_OF_COLOUR_TYPE = {COLOUR_TYPE_RGB: 3, COLOUR_TYPE_RGBA: 4}


def read_chunks(data):
    position = len(tool_common.PNG_SIGNATURE)

    while position < len(data):
        (length,) = struct.unpack(">I", data[position : position + 4])
        name = data[position + 4 : position + 8]
        yield name, data[position + 8 : position + 8 + length]
        position += 12 + length


def decode_png(path):
    """Width, height, bytes per pixel and the decoded rows of an 8-bit RGB or RGBA PNG (what SDL writes)."""

    data = path.read_bytes()

    if not data.startswith(tool_common.PNG_SIGNATURE):
        raise ValueError("not a PNG")

    width = height = pixel_size = 0
    compressed = b""

    for name, body in read_chunks(data):
        if name == b"IHDR":
            width, height, depth, colour_type = struct.unpack(">IIBB", body[:10])

            if depth != 8 or colour_type not in BYTES_PER_PIXEL_OF_COLOUR_TYPE:
                raise ValueError("expected 8-bit RGB or RGBA, got depth %d colour type %d" % (depth, colour_type))

            pixel_size = BYTES_PER_PIXEL_OF_COLOUR_TYPE[colour_type]
        elif name == b"IDAT":
            compressed += body

    raw = zlib.decompress(compressed)
    stride = width * pixel_size
    rows = []
    previous = bytearray(stride)
    position = 0

    for _ in range(height):
        filter_type = raw[position]
        row = bytearray(raw[position + 1 : position + 1 + stride])
        position += 1 + stride

        for index in range(stride):
            left = row[index - pixel_size] if index >= pixel_size else 0
            up = previous[index]
            up_left = previous[index - pixel_size] if index >= pixel_size else 0

            if filter_type == 1:
                row[index] = (row[index] + left) & 0xFF
            elif filter_type == 2:
                row[index] = (row[index] + up) & 0xFF
            elif filter_type == 3:
                row[index] = (row[index] + (left + up) // 2) & 0xFF
            elif filter_type == 4:
                estimate = left + up - up_left
                distances = (abs(estimate - left), abs(estimate - up), abs(estimate - up_left))
                best = (left, up, up_left)[distances.index(min(distances))]
                row[index] = (row[index] + best) & 0xFF

        rows.append(bytes(row))
        previous = row

    return width, height, pixel_size, rows


def distinct_colour_count(rows, pixel_size):
    colours = set()

    for row in rows:
        for index in range(0, len(row), pixel_size):
            colours.add(row[index : index + pixel_size])

    return len(colours)


def run_frame_sequence(arguments):
    editor, tour, folder, width, height = arguments[:5]
    width, height = int(width), int(height)
    output = Path(folder)
    output.mkdir(parents=True, exist_ok=True)

    for old in output.glob(FRAME_PREFIX + "*.png"):
        old.unlink()

    command = [
        editor,
        "--tour",
        tour,
        "--tour-frames",
        str(output / FRAME_PREFIX),
        "--renderer",
        "vulkan-native",
        "--size",
        "%dx%d" % (width, height),
    ]

    result = subprocess.run(command, capture_output=True, text=True, timeout=FRAME_RUN_TIMEOUT_SECONDS)
    text = result.stdout + result.stderr
    print(text[-4000:])

    if result.returncode == SKIPPED_EXIT_CODE:
        return SKIPPED_EXIT_CODE

    failures = []

    if result.returncode != 0:
        failures.append("the editor exited with %d" % result.returncode)

    if "renderer vulkan-native" not in text:
        failures.append("the log does not say the run drew with vulkan-native")

    files = sorted(output.glob(FRAME_PREFIX + "*.png"))

    if len(files) < MINIMUM_FILE_COUNT:
        failures.append("only %d files were written" % len(files))

    for number, path in enumerate(files, start=1):
        if path.name != "%s%06d.png" % (FRAME_PREFIX, number):
            failures.append("file %d is %s: the numbering has a gap" % (number, path.name))
            break

    counted = re.search(r"frame sequence: (\d+) files", text)

    if counted is None or int(counted.group(1)) != len(files):
        failures.append("the frame sequence line does not count %d files" % len(files))

    if files:
        for path in (files[0], files[len(files) // 2], files[-1]):
            try:
                picture_width, picture_height, pixel_size, rows = decode_png(path)
            except (ValueError, zlib.error, struct.error, IndexError) as error:
                failures.append("%s cannot be read: %s" % (path.name, error))
                continue

            if (picture_width, picture_height) != (width, height):
                failures.append("%s is %dx%d, not %dx%d" % (path.name, picture_width, picture_height, width, height))
            elif distinct_colour_count(rows, pixel_size) < 2:
                failures.append("%s is one colour" % path.name)

    for failure in failures:
        print("FAILED:", failure)

    print("checked %d files in %s" % (len(files), output))

    return 1 if failures else 0


# ---- rule stopped-tour ----------------------------------------------------------------------------------------
# A tour recording ends, and fails, when a step of the tour ends the tour. The tour's first step opens a new document, which stops
# the tour. The recording must then stop.

STOPPED_RUN_TIMEOUT_SECONDS = 240  # 7 s in a normal build; over 60 s under AddressSanitizer on GitHub's machines
STOPPED_TOUR_MESSAGE = "tour recording failed: the tour was stopped"


def run_stopped_tour(arguments):
    editor, tour, folder = (Path(argument).resolve() for argument in arguments[:3])
    folder.mkdir(parents=True, exist_ok=True)
    command = [str(editor), "--tour", str(tour), "--tour-frames", str(folder / FRAME_PREFIX), "--size", SMALL_WINDOW_SIZE]
    failures = []

    try:
        result = subprocess.run(command, capture_output=True, text=True, cwd=folder, timeout=STOPPED_RUN_TIMEOUT_SECONDS)
        text = result.stdout + result.stderr
        print(text[-2000:])

        if result.returncode != 1:
            failures.append(f"the editor exited with {result.returncode}, not 1")

        if STOPPED_TOUR_MESSAGE not in text:
            failures.append(f"the log does not say '{STOPPED_TOUR_MESSAGE}'")
    except subprocess.TimeoutExpired:
        failures.append(f"the recording did not end within {STOPPED_RUN_TIMEOUT_SECONDS} s")

    pictures = list(folder.glob(FRAME_PREFIX + "*.png"))
    print(f"{len(pictures)} pictures")

    for picture in pictures:
        picture.unlink()

    for failure in failures:
        print("FAILED:", failure)

    return 1 if failures else 0


RULES = (
    tool_common.Rule("console-window", run_console_window, "a double-clicked editor keeps no console window"),
    tool_common.Rule("frame-sequence", run_frame_sequence, "a recorded tour writes the right numbered pictures"),
    tool_common.Rule("stopped-tour", run_stopped_tour, "a stopped recording ends and reports a failure"),
)


if __name__ == "__main__":
    sys.exit(tool_common.run_rule("Source/Editor/Tests/EditorChecks.py", RULES, sys.argv[1:]))
