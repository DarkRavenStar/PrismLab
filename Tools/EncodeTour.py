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
            args.output,
        ]
    )


if __name__ == "__main__":
    sys.exit(main())
