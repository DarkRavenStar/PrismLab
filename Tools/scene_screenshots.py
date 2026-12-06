# Tools/scene_screenshots.py
# Runs the editor headless on every demo scene with --screenshot for a preset (Windows tree or WSL) and checks the PNGs.
"""Usage: python -I Tools/scene_screenshots.py [--compilers window,linux-gcc] [--after 5] [--config Debug]

For each compiler and each scene it runs
  prismlab_editor --scene <scene> --screenshot build/screenshots/<compiler>-<scene>.png --after N
(dummy video driver, software renderer: no window, no input), then checks that the file is a PNG and not one flat colour
(the size is printed, not checked). Prints one row per compiler and scene; the exit code is the number of failures,
and a compiler whose toolchain is missing counts as one.
This is the headless-run evidence for desktop platforms; results go to Docs/PLATFORM_STATUS.md.
"""
import argparse
import importlib.util
import os
import struct
import sys
import time
import zlib
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent

# The tools share Tools/tool_common.py. Isolated mode (python -I) keeps this folder off sys.path, so it is loaded by path (the same
# six lines open every tool; tool_common.load_tool loads the others).
tool_common = sys.modules.get("tool_common")
if tool_common is None:
    _spec = importlib.util.spec_from_file_location("tool_common", Path(__file__).resolve().with_name("tool_common.py"))
    tool_common = sys.modules["tool_common"] = importlib.util.module_from_spec(_spec)
    _spec.loader.exec_module(tool_common)
toolchains = tool_common.load_tool("toolchains")
SCENES = ("pbr", "pbr_error", "material", "stress", "showcase", "empty")  # Editor/DemoScenes.cpp
SCREENSHOT_DIR = ROOT / "build" / "screenshots"
WINDOWS_PRESETS = toolchains.WINDOWS_PRESETS


def png_info(path):
    """(width, height, distinct pixel colours in sampled rows) of an 8-bit RGB/RGBA PNG, or None."""
    data = path.read_bytes()
    header = tool_common.read_png_header(data)
    if header is None:
        return None
    width, height, depth, color_type = header
    idat, pos = b"", 8
    while pos < len(data):
        length, kind = struct.unpack(">I4s", data[pos:pos + 8])
        if kind == b"IDAT":
            idat += data[pos + 8:pos + 8 + length]
        pos += 12 + length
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
        scanline = bytearray(raw[start + 1:start + stride])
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
            values.update(tuple(scanline[index:index + channels]) for index in range(0, len(scanline), channels))
            if len(values) > 1:
                break
        previous = scanline
    return width, height, len(values)


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--compilers", default="window" if os.name == "nt" else "linux-gcc")
    parser.add_argument("--after", type=int, default=5)
    parser.add_argument("--config", default="Debug")
    options = parser.parse_args()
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
        exe_dir = ROOT / "build" / preset / "bin" / options.config
        exe = exe_dir / ("prismlab_editor.exe" if preset in WINDOWS_PRESETS and os.name == "nt" else "prismlab_editor")
        for scene in SCENES:
            png = SCREENSHOT_DIR / f"{preset}-{scene}.png"
            png.unlink(missing_ok=True)
            target = ("./" + exe.relative_to(ROOT).as_posix()) if info["wsl"] or os.name != "nt" else str(exe)
            shot = ("build/screenshots/" + png.name) if info["wsl"] or os.name != "nt" else str(png)
            start = time.time()
            code, out = toolchains.invoke(preset, [target, "--scene", scene, "--screenshot", shot, "--after", str(options.after)],
                                  ROOT, info, 300)
            seconds = time.time() - start
            result, size = "FAIL", ""
            if code == 0 and png.exists():
                png_data = png_info(png)
                if png_data and png_data[2] != 1:
                    result, size = "PASS", f"{png_data[0]}x{png_data[1]}"
            failures += result == "FAIL"
            print(f"{preset:<12}{scene:<10}{result:<8}{size:<12}{seconds:>6.1f}  {png.relative_to(ROOT).as_posix()}")
            if result == "FAIL":
                print("   " + "\n   ".join(out.strip().splitlines()[-6:]))
    return failures


if __name__ == "__main__":
    sys.exit(main())
