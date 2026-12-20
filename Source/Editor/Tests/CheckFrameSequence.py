# Source/Editor/Tests/CheckFrameSequence.py
"""Records a short tour with the native Vulkan renderer in a hidden window and checks the numbered PNG files.

Usage: python -I CheckFrameSequence.py <prismlab_editor> <tour file> <output folder> <width> <height>
Exit code: 0 passed, 1 failed, 77 skipped (no Vulkan 1.3 device, or no video device: the editor itself exits 77).
Checks: the editor exits 0 and says it drew with vulkan-native; the files are numbered 000001 up without a gap; every file is a PNG
of the window size (IHDR); the first and a later picture are not one colour (decoded here with zlib, no third-party package);
the frame sequence line counts as many files as exist.
"""

import pathlib
import re
import struct
import subprocess
import sys
import zlib

SKIPPED_EXIT_CODE = 77
PNG_SIGNATURE = b"\x89PNG\r\n\x1a\n"
RUN_TIMEOUT_SECONDS = 240
MINIMUM_FILE_COUNT = 3  # the run records at least three frames
COLOUR_TYPE_RGB = 2
COLOUR_TYPE_RGBA = 6
BYTES_PER_PIXEL_OF_COLOUR_TYPE = {COLOUR_TYPE_RGB: 3, COLOUR_TYPE_RGBA: 4}
FRAME_PREFIX = "frame-"


def read_chunks(data):
    position = len(PNG_SIGNATURE)
    while position < len(data):
        (length,) = struct.unpack(">I", data[position : position + 4])
        name = data[position + 4 : position + 8]
        yield name, data[position + 8 : position + 8 + length]
        position += 12 + length


def decode_png(path):
    """Width, height, bytes per pixel and the decoded rows of an 8-bit RGB or RGBA PNG (what SDL writes)."""
    data = path.read_bytes()
    if not data.startswith(PNG_SIGNATURE):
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


def main():
    editor, tour, folder, width, height = sys.argv[1:6]
    width, height = int(width), int(height)
    output = pathlib.Path(folder)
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
    result = subprocess.run(command, capture_output=True, text=True, timeout=RUN_TIMEOUT_SECONDS)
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


if __name__ == "__main__":
    sys.exit(main())
