// source/render/image_decode.h
// Image decoding on stb_image (PNG, JPEG, Radiance .hdr), the one place that compiles it. Host-free.
#pragma once

#include <vector>

#include <core/BasicTypes.h>

namespace render
{
// 8-bit RGBA from PNG or JPEG bytes; false when the bytes are not one of them.
bool DecodeLdrImage(const u8* data, u64 size, u32& width, u32& height, std::vector<u8>& rgba);

// Linear float RGB (3 floats per pixel, row 0 on top) from a Radiance .hdr file's bytes; false otherwise.
bool DecodeHdrImage(const u8* data, u64 size, u32& width, u32& height, std::vector<f32>& rgb);

// Linear float RGB from an OpenEXR file's bytes (scanline or tiled, ZIP/PIZ/RLE/none; half or float channels); false otherwise.
bool DecodeExrImage(const u8* data, u64 size, u32& width, u32& height, std::vector<f32>& rgb);
}  // namespace render
