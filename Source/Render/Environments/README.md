# Showcase environment

`studio.exr` is the default lighting of the model viewer and of the `prismlab_render` captures (`--env studio`).
It is the CC0 "studio" HDRI from Blender's studio lights (1024 x 512, equirectangular, linear Rec.709, brightest texel about 118).

It is the same picture as [Assets/studio.exr](../../../Assets/studio.exr), re-encoded with ZIP compression and half floats (1.5 MB instead of 98 KB).
The bundled asset is DWAB compressed, and the vendored tinyexr reads NONE, RLE, ZIPS, ZIP and PIZ only.
The conversion is lossless: DWAB decodes to half floats and [convert_exr.py](convert_exr.py) checks that no texel changed.

`FindStudioEnvironment` (Source/Render/Ibl.cpp) looks for this file first and for `Assets/studio.exr` second, so re-encoding the asset in place with the script makes this copy unnecessary.
