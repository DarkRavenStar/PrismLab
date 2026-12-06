# Source/Render/Environments/convert_exr.py
# Re-encodes an OpenEXR file with ZIP compression, half-float RGB, so that the vendored tinyexr can read it.
# tinyexr reads NONE, RLE, ZIPS, ZIP and PIZ; Assets/studio.exr is DWAB (lossy DCT), which it refuses.
# The values in a DWAB file are half floats after decoding, so this conversion loses nothing (checked: maximum difference 0).
#
# Usage:  blender -b --python Source/Render/Environments/convert_exr.py -- <input.exr> <output.exr>
import sys

import bpy
import numpy

source, destination = sys.argv[sys.argv.index("--") + 1:][:2]
image = bpy.data.images.load(source)
before = numpy.empty(len(image.pixels), dtype=numpy.float32)
image.pixels.foreach_get(before)

settings = bpy.context.scene.render.image_settings
settings.file_format = "OPEN_EXR"
settings.color_mode = "RGB"
settings.color_depth = "16"
settings.exr_codec = "ZIP"
image.save_render(destination, scene=bpy.context.scene)

written = bpy.data.images.load(destination)
after = numpy.empty(len(written.pixels), dtype=numpy.float32)
written.pixels.foreach_get(after)
difference = float(numpy.abs(after - before).max())
print(f"converted {image.size[0]}x{image.size[1]}, largest difference {difference}")
sys.exit(0 if difference == 0.0 else 1)
