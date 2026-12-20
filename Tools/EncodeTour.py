# Tools/EncodeTour.py
"""Encode numbered tour PNGs. Requires ffmpeg on PATH."""

import argparse
import shutil
import subprocess
import sys
from pathlib import Path


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("prefix", help="Frame path prefix passed to --tour-frames")
    parser.add_argument("output", help="Output video file")
    parser.add_argument("--fps", type=int, default=60, help="Frames per second (default: 60)")
    args = parser.parse_args()
    if args.fps <= 0:
        parser.error("--fps must be positive")
    if not Path(args.prefix + "000001.png").is_file():
        parser.error("first frame not found: " + args.prefix + "000001.png")
    ffmpeg = shutil.which("ffmpeg")
    if ffmpeg is None:
        print("ffmpeg was not found on PATH", file=sys.stderr)
        return 1
    return subprocess.call(
        [
            ffmpeg,
            "-framerate",
            str(args.fps),
            "-start_number",
            "1",
            "-i",
            args.prefix.replace("%", "%%") + "%06d.png",
            "-c:v",
            "libx264",
            "-pix_fmt",
            "yuv420p",
            args.output,
        ]
    )


if __name__ == "__main__":
    sys.exit(main())
