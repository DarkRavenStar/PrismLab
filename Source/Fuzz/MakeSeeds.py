# Source/Fuzz/MakeSeeds.py
"""Writes seed corpora for the fuzz targets of Source/Fuzz into <folder>/<target name>/.

Usage: python -I Source/Fuzz/MakeSeeds.py <folder>
Text seeds come from the repository's examples, tours and test fixtures; glTF, PNG, HDR and EXR seeds are made here.
"""

import base64
import json
import pathlib
import shutil
import struct
import sys
import zlib

ROOT = pathlib.Path(__file__).resolve().parents[2]


def png(width, height, color_type=6):
    channels = {0: 1, 2: 3, 6: 4}[color_type]
    rows = b"".join(b"\x00" + bytes((x * 7 + y * 13) & 255 for x in range(width * channels)) for y in range(height))

    def chunk(kind, data):
        return struct.pack(">I", len(data)) + kind + data + struct.pack(">I", zlib.crc32(kind + data))

    header = struct.pack(">IIBBBBB", width, height, 8, color_type, 0, 0, 0)

    return b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", header) + chunk(b"IDAT", zlib.compress(rows)) + chunk(b"IEND", b"")


def radiance(width, height):
    head = b"#?RADIANCE\nFORMAT=32-bit_rle_rgbe\n\n-Y %d +X %d\n" % (height, width)

    return head + bytes((128, 64, 32, 129)) * (width * height)


def exr(width, height):
    def attribute(name, kind, data):
        return name + b"\x00" + kind + b"\x00" + struct.pack("<I", len(data)) + data

    channels = b"".join(c + b"\x00" + struct.pack("<iiii", 1, 0, 1, 1) for c in (b"B", b"G", b"R")) + b"\x00"
    window = struct.pack("<iiii", 0, 0, width - 1, height - 1)
    header = struct.pack("<II", 20000630, 2)
    header += attribute(b"channels", b"chlist", channels)
    header += attribute(b"compression", b"compression", b"\x00")
    header += attribute(b"dataWindow", b"box2i", window) + attribute(b"displayWindow", b"box2i", window)
    header += attribute(b"lineOrder", b"lineOrder", b"\x00")
    header += attribute(b"pixelAspectRatio", b"float", struct.pack("<f", 1.0))
    header += attribute(b"screenWindowCenter", b"v2f", struct.pack("<ff", 0.0, 0.0))
    header += attribute(b"screenWindowWidth", b"float", struct.pack("<f", 1.0)) + b"\x00"
    line_size = width * 3 * 2
    first = len(header) + 8 * height
    offsets = b"".join(struct.pack("<Q", first + y * (8 + line_size)) for y in range(height))
    lines = b"".join(struct.pack("<iI", y, line_size) + struct.pack("<H", 0x3C00) * (width * 3) for y in range(height))

    return header + offsets + lines


def gltf_parts():
    """A two-triangle mesh with normals, uvs, a texture, a skinless node tree, a light and a sparse accessor."""

    positions = struct.pack("<12f", 0, 0, 0, 1, 0, 0, 0, 1, 0, 1, 1, 0)
    normals = struct.pack("<12f", *([0, 0, 1] * 4))
    uvs = struct.pack("<8f", 0, 0, 1, 0, 0, 1, 1, 1)
    indices = struct.pack("<6H", 0, 1, 2, 2, 1, 3)
    sparse_index = struct.pack("<H", 3) + b"\x00\x00"
    sparse_value = struct.pack("<3f", 2, 2, 0)
    image = png(4, 4)
    blob = b""
    views = []

    for part in (positions, normals, uvs, indices, sparse_index, sparse_value, image):
        while len(blob) % 4:
            blob += b"\x00"

        views.append({"buffer": 0, "byteOffset": len(blob), "byteLength": len(part)})
        blob += part

    while len(blob) % 4:
        blob += b"\x00"

    document = {
        "asset": {"version": "2.0"},
        "scene": 0,
        "scenes": [{"nodes": [0]}],
        "nodes": [
            {"mesh": 0, "children": [1], "translation": [0, 1, 0], "rotation": [0, 0, 0, 1], "scale": [1, 1, 1]},
            {"mesh": 0, "matrix": [1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 2, 0, 0, 1], "extensions": {"KHR_lights_punctual": {"light": 0}}},
        ],
        "extensionsUsed": ["KHR_lights_punctual"],
        "extensions": {"KHR_lights_punctual": {"lights": [{"type": "spot", "intensity": 5, "spot": {}}]}},
        "meshes": [{"primitives": [{"attributes": {"POSITION": 0, "NORMAL": 1, "TEXCOORD_0": 2}, "indices": 3, "material": 0}]}],
        "materials": [
            {
                "pbrMetallicRoughness": {"baseColorTexture": {"index": 0}, "metallicRoughnessTexture": {"index": 0}},
                "normalTexture": {"index": 0},
                "occlusionTexture": {"index": 0},
                "emissiveTexture": {"index": 0},
                "alphaMode": "MASK",
                "doubleSided": True,
            }
        ],
        "textures": [{"source": 0, "sampler": 0}],
        "samplers": [{"magFilter": 9729, "minFilter": 9987, "wrapS": 33071, "wrapT": 33648}],
        "images": [{"bufferView": 6, "mimeType": "image/png"}],
        "accessors": [
            {
                "bufferView": 0,
                "componentType": 5126,
                "count": 4,
                "type": "VEC3",
                "min": [0, 0, 0],
                "max": [1, 1, 0],
                "sparse": {"count": 1, "indices": {"bufferView": 4, "componentType": 5123}, "values": {"bufferView": 5}},
            },
            {"bufferView": 1, "componentType": 5126, "count": 4, "type": "VEC3"},
            {"bufferView": 2, "componentType": 5126, "count": 4, "type": "VEC2"},
            {"bufferView": 3, "componentType": 5123, "count": 6, "type": "SCALAR"},
        ],
        "bufferViews": views,
        "buffers": [{"byteLength": len(blob)}],
    }

    return document, blob


def glb(document, blob):
    text = json.dumps(document, separators=(",", ":")).encode()
    text += b" " * (-len(text) % 4)
    total = 12 + 8 + len(text) + 8 + len(blob)

    return (
        struct.pack("<III", 0x46546C67, 2, total)
        + struct.pack("<II", len(text), 0x4E4F534A)
        + text
        + struct.pack("<II", len(blob), 0x004E4942)
        + blob
    )


def gltf_text(document, blob):
    text_document = json.loads(json.dumps(document))
    text_document["buffers"][0]["uri"] = "data:application/octet-stream;base64," + base64.b64encode(blob).decode()

    return json.dumps(text_document).encode()


def main():
    if len(sys.argv) != 2:
        print(__doc__)

        return 2

    out = pathlib.Path(sys.argv[1])

    def folder(name):
        path = out / name
        path.mkdir(parents=True, exist_ok=True)

        return path

    def copy(name, pattern):
        for source in ROOT.glob(pattern):
            shutil.copyfile(source, folder(name) / source.name)

    def write(name, file, data):
        (folder(name) / file).write_bytes(data)

    copy("fuzz_materialx", "Examples/*.mtlx")
    copy("fuzz_materialx", "Source/Material/Tests/Mtlx/*.mtlx")
    copy("fuzz_tour", "Source/Editor/Tours/*.tour.json")
    copy("fuzz_tour", "Source/Editor/Tests/Data/*.tour.json")

    write(
        "fuzz_tour",
        "pointer.tour.json",
        json.dumps(
            {
                "m_Version": 2,
                "m_Steps": [
                    {"m_Command": "ADD_NODE", "m_NodeType": "Value"},
                    {"m_Command": "CLICK", "m_Target": "Workspace/BeginMenu/View > Workspace/MenuItem/Grid"},
                    {"m_Command": "DRAG", "m_Target": "value:0:Value", "m_DragOffset": [80, 0], "m_Modifiers": "Ctrl+Shift"},
                    {"m_Command": "TYPE_TEXT", "m_Target": "node:0", "m_TypedText": "x"},
                    {"m_Command": "PRESS_KEY", "m_Key": "F1"},
                    {"m_Command": "WHEEL", "m_Target": "canvas:centre", "m_Wheel": [0, 2]},
                    {"m_Command": "RUN_COMMAND", "m_TypedText": "Grid"},
                ],
            }
        ).encode(),
    )

    node = '{"m_Type":"%s","m_Position":[%d,0]}'
    nodes = ",".join([node % ("OpenPbrSurface", 0), node % ("MaterialOutput", 300), node % ("RGB", -300)])

    body = (
        '"m_Nodes":[' + nodes + '],"m_Links":[{"m_FromNode":0,"m_FromOutput":0,"m_ToNode":1,"m_ToInput":0},'
        '{"m_FromNode":2,"m_FromOutput":0,"m_ToNode":0,"m_ToInput":1}],"m_Values":[{"m_Node":0,"m_Input":3,'
        '"m_Value":[0.5,0.25,1,0]}],"m_Frames":[{"m_Title":"f","m_Position":[0,0],"m_Size":[100,100]}]}'
    )

    write("fuzz_document", "small.prismdoc", ('{"m_Version":2,"m_Type":"material",' + body).encode())
    # a clipboard text names "<document type> nodes" and carries no frames (Editor/NodeClipboard.h)
    copied = body[: body.index(',"m_Frames"')] + "}"
    write("fuzz_clipboard", "small.json", ('{"m_Version":2,"m_Type":"material nodes",' + copied).encode())
    write("fuzz_settings", "small.json", b'{"m_Version":1,"m_Settings":{"m_ShowGrid":false}}')

    write(
        "fuzz_scene",
        "small.json",
        b'{"m_FileVersion":1,"m_Names":["a","b"],"m_Parents":[4294967295,0],'
        b'"m_Locals":[{},{}],"m_IsVisible":[1,1],"m_ModelInstances":[4294967295,4294967295],'
        b'"m_SourceNodes":[4294967295,4294967295]}',
    )

    write("fuzz_image", "a.png", png(8, 8))
    write("fuzz_image", "gray.png", png(3, 5, 0))
    write("fuzz_image", "a.hdr", radiance(4, 4))
    write("fuzz_image", "a.exr", exr(4, 4))
    document, blob = gltf_parts()
    write("fuzz_gltf", "quad.glb", glb(document, blob))
    write("fuzz_gltf", "quad.gltf", gltf_text(document, blob))
    folder("fuzz_texture_cache")
    folder("fuzz_undo_file")
    print("seeds written to", out)

    return 0


if __name__ == "__main__":
    sys.exit(main())
