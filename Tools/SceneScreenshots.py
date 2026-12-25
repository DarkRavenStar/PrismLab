# Tools/SceneScreenshots.py
# Runs the editor headless on every demo scene with --screenshot for a preset (Windows tree or WSL) and checks the PNGs.
"""Usage: python -I Tools/SceneScreenshots.py [--compilers window,linux-gcc] [--after 5] [--config Debug]

For each compiler and each scene it runs
  PrismLabEditor --scene <scene> --screenshot Build/Screenshots/<compiler>-<scene>.png --after N
(dummy video driver, software renderer: no window, no input), then checks that the file is a PNG and not one flat colour
(the size is printed, not checked). Prints one row per compiler and scene; the exit code is the number of failures,
and a compiler whose toolchain is missing counts as one.
This checks headless runs on desktop platforms; results go to Docs/PLATFORM_STATUS.md.

       python -I Tools/SceneScreenshots.py --encode <frame prefix> <video> [--fps 60]
makes a video of the numbered pictures of a recorded tour (the path prefix passed to --tour-frames). Requires ffmpeg on PATH.
"""

import argparse
import importlib.util
import os
import shutil
import struct
import subprocess
import sys
import time
import zlib
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent

# The tools share Tools/ToolCommon.py. Isolated mode (python -I) keeps this folder off sys.path, so it is loaded by path (the same
# six lines open every tool; tool_common.load_tool loads the others).
tool_common = sys.modules.get("ToolCommon")
if tool_common is None:
    _spec = importlib.util.spec_from_file_location("ToolCommon", Path(__file__).resolve().with_name("ToolCommon.py"))
    tool_common = sys.modules["ToolCommon"] = importlib.util.module_from_spec(_spec)
    _spec.loader.exec_module(tool_common)
toolchains = tool_common.load_tool("Toolchains")
SCENES = ("pbr", "pbr_error", "material", "stress", "showcase", "empty")  # Editor/DemoScenes.cpp
SCREENSHOT_FOLDER_NAME = "Screenshots"  # the folder the editor is told to write (shot below) and this script reads: one spelling, or a case-sensitive host fails every scene
SCREENSHOT_DIR = ROOT / "Build" / SCREENSHOT_FOLDER_NAME
WINDOWS_PRESETS = toolchains.WINDOWS_PRESETS
# A rendered scene has at least this many distinct colours in the sampled rows: the pictures in Docs/Screenshots have
# 561 (128x128) to 39385, a cleared window with a speck or a lone panel has a handful.
MIN_DISTINCT_COLOURS = 64
DEFAULT_VIDEO_FPS = 60  # of --encode


def editor_screenshot_argument(name):
    """The --screenshot argument for a file called `name`, relative to the repository (the editor writes there on WSL and Linux)."""
    return f"Build/{SCREENSHOT_FOLDER_NAME}/" + name


def png_info(path):
    """(width, height, distinct pixel colours in sampled rows) of an 8-bit RGB/RGBA PNG, or None (also for a truncated or corrupt file)."""
    return png_info_of(path.read_bytes())


def png_info_of(data):
    """png_info of the bytes of a file."""
    try:
        return decode_png_info(data)
    except (struct.error, zlib.error, IndexError):
        return None


def decode_png_info(data):
    """png_info of the bytes of a file; raises struct.error, zlib.error or IndexError when the file is cut short."""
    header = tool_common.read_png_header(data)
    if header is None:
        return None
    width, height, depth, color_type = header
    idat, pos, is_ended = b"", 8, False
    while pos < len(data):
        length, kind = struct.unpack(">I4s", data[pos : pos + 8])
        if pos + 12 + length > len(data):
            raise struct.error("a chunk runs past the end of the file")
        if kind == b"IDAT":
            idat += data[pos + 8 : pos + 8 + length]
        is_ended = is_ended or kind == b"IEND"
        pos += 12 + length
    if not is_ended:
        raise struct.error("no IEND chunk: the file is cut short")
    channels = {2: 3, 6: 4}.get(color_type)
    if depth != 8 or not channels:
        return None
    raw = zlib.decompress(idat)
    stride = 1 + width * channels
    previous = bytearray(width * channels)
    values = set()
    for row in range(height):
        start = row * stride
        filter_type = raw[start]
        scanline = bytearray(raw[start + 1 : start + stride])
        for index in range(len(scanline)):
            left = scanline[index - channels] if index >= channels else 0
            above = previous[index]
            upper_left = previous[index - channels] if index >= channels else 0
            if filter_type == 1:
                scanline[index] = (scanline[index] + left) & 255
            elif filter_type == 2:
                scanline[index] = (scanline[index] + above) & 255
            elif filter_type == 3:
                scanline[index] = (scanline[index] + ((left + above) // 2)) & 255
            elif filter_type == 4:
                predictor = left + above - upper_left
                distances = (abs(predictor - left), abs(predictor - above), abs(predictor - upper_left))
                nearest = (left, above, upper_left)[distances.index(min(distances))]
                scanline[index] = (scanline[index] + nearest) & 255
            elif filter_type != 0:
                return None
        if row % max(1, height // 40) == 0:
            values.update(tuple(scanline[index : index + channels]) for index in range(0, len(scanline), channels))
            if len(values) >= MIN_DISTINCT_COLOURS:
                break
        previous = scanline
    return width, height, len(values)


def encode_tour(prefix, output, fps):
    """Encodes the numbered PNG files <prefix>000001.png and on, as --tour-frames writes them, into the video `output`."""
    ffmpeg = shutil.which("ffmpeg")
    if ffmpeg is None:
        print("ffmpeg was not found on PATH", file=sys.stderr)
        return 1
    return subprocess.call(
        [
            ffmpeg,
            "-framerate",
            str(fps),
            "-start_number",
            "1",
            "-i",
            prefix.replace("%", "%%") + "%06d.png",
            # yuv420p keeps the file playable everywhere but stores colour at half resolution, which softens thin
            # coloured text: convert with the accurate chroma filter and tag the matrix, so the softening is only the
            # unavoidable subsampling and the colours do not shift in a player that guesses another matrix
            "-vf",
            "scale=out_color_matrix=bt709:out_range=tv:flags=lanczos+accurate_rnd+full_chroma_int",
            "-c:v",
            "libx264",
            "-pix_fmt",
            "yuv420p",
            "-crf",
            "14",
            "-preset",
            "slow",
            "-colorspace",
            "bt709",
            "-color_primaries",
            "bt709",
            "-color_trc",
            "bt709",
            "-color_range",
            "tv",
            output,
        ]
    )


def selftest():
    """Judgements of this script on synthetic PNGs: no editor is started. Returns the exit code."""

    def chunk(kind, body):
        return struct.pack(">I", len(body)) + kind + body + struct.pack(">I", zlib.crc32(kind + body))

    def make_png(rows):
        header = struct.pack(">IIBBBBB", len(rows[0]), len(rows), 8, 2, 0, 0, 0)
        raw = b"".join(b"\x00" + b"".join(bytes(pixel) for pixel in row) for row in rows)
        return tool_common.PNG_SIGNATURE + chunk(b"IHDR", header) + chunk(b"IDAT", zlib.compress(raw)) + chunk(b"IEND", b"")

    flat = make_png([[(9, 9, 9)] * 4] * 4)
    varied = make_png([[(0, 0, 0), (255, 255, 255), (9, 9, 9), (1, 2, 3)]] * 4)
    enough = make_png([[(shade, 0, 0) for shade in range(MIN_DISTINCT_COLOURS)]])
    speck = make_png([[(9, 9, 9)] * 3 + [(10, 9, 9)]] * 4)
    expectations = (
        ("a flat picture with a speck has too few colours", decode_png_info(speck)[2] < MIN_DISTINCT_COLOURS, True),
        ("a picture at the threshold passes", decode_png_info(enough)[2], MIN_DISTINCT_COLOURS),
        ("a flat picture has one colour", decode_png_info(flat), (4, 4, 1)),
        ("a varied picture has more", decode_png_info(varied)[2] > 1, True),
        ("a truncated picture is no picture, not a traceback", [png_info_of(flat[:cut]) for cut in (60, len(flat) - 20)], [None, None]),
        ("a picture without its data chunk is no picture", png_info_of(flat[: flat.index(b"IDAT") - 4]), None),
        (
            "the file the editor is told to write is the file this script reads",
            (ROOT / editor_screenshot_argument("x.png")).parent,
            SCREENSHOT_DIR,
        ),
        ("a picture cut off before its end chunk is no picture", png_info_of(flat[: flat.index(b"IEND") - 4]), None),
    )
    failures = 0
    for name, found, expected in expectations:
        if found != expected:
            print(f"selftest failed: {name}: {found!r}, expected {expected!r}")
            failures += 1
    print("scene_screenshots selftest: " + ("failed" if failures else "ok"))
    return 1 if failures else 0


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--selftest", action="store_true", help="check the PNG reader on synthetic files and exit; renders nothing")
    parser.add_argument("--compilers", default="window" if os.name == "nt" else "linux-gcc")
    parser.add_argument("--after", type=int, default=5)
    parser.add_argument("--config", default="Debug")
    parser.add_argument(
        "--encode",
        nargs=2,
        metavar=("PREFIX", "VIDEO"),
        help="encode the numbered tour PNGs PREFIX000001.png on into VIDEO; renders nothing",
    )
    parser.add_argument("--fps", type=int, default=DEFAULT_VIDEO_FPS, help="frames per second of --encode (default: %(default)s)")
    options = parser.parse_args()
    if options.selftest:
        return selftest()
    if options.encode:
        prefix, output = options.encode
        if options.fps <= 0:
            parser.error("--fps must be positive")
        if not Path(prefix + "000001.png").is_file():
            parser.error("first frame not found: " + prefix + "000001.png")
        return encode_tour(prefix, output, options.fps)
    SCREENSHOT_DIR.mkdir(parents=True, exist_ok=True)
    failures = 0
    print(f"{'compiler':<12}{'scene':<10}{'result':<8}{'size':<12}{'sec':>6}  file")
    for preset in options.compilers.split(","):
        info = toolchains.resolve(preset)
        if not info["found"]:
            # A requested preset that cannot run is a failure: nothing of it was rendered.
            print(f"{preset:<12}{'-':<10}{'MISSING':<8}{'':<12}{'':>6}  {info['detail']}")
            failures += 1
            continue
        exe_dir = toolchains.build_folder(preset) / "Bin" / options.config
        exe = exe_dir / ("PrismLabEditor.exe" if preset in WINDOWS_PRESETS and os.name == "nt" else "PrismLabEditor")
        if not exe.is_file():
            print(f"{preset:<12}{'-':<10}{'MISSING':<8}{'':<12}{'':>6}  {exe} is not built")
            failures += 1
            continue
        for scene in SCENES:
            png = SCREENSHOT_DIR / f"{preset}-{scene}.png"
            png.unlink(missing_ok=True)
            target = ("./" + exe.relative_to(ROOT).as_posix()) if info["wsl"] or os.name != "nt" else str(exe)
            shot = editor_screenshot_argument(png.name) if info["wsl"] or os.name != "nt" else str(png)
            start = time.time()
            code, out = toolchains.invoke(
                preset, [target, "--scene", scene, "--screenshot", shot, "--after", str(options.after)], ROOT, info, 300
            )
            seconds = time.time() - start
            result, size = "FAIL", ""
            if code == 0 and png.exists():
                png_data = png_info(png)
                if png_data and png_data[2] >= MIN_DISTINCT_COLOURS:
                    result, size = "PASS", f"{png_data[0]}x{png_data[1]}"
            failures += result == "FAIL"
            print(f"{preset:<12}{scene:<10}{result:<8}{size:<12}{seconds:>6.1f}  {png.relative_to(ROOT).as_posix()}")
            if result == "FAIL":
                print("   " + "\n   ".join(out.strip().splitlines()[-6:]))
    return failures


if __name__ == "__main__":
    sys.exit(main())
