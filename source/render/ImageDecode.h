// source/render/ImageDecode.h
// Image decoding on stb_image (PNG, JPEG, Radiance .hdr), the one place that compiles it. Host-free.
#pragma once

#include <vector>

#include <core/Allocator.h>
#include <core/BasicTypes.h>

namespace render
{
// stb_image has no per-call allocator, only compile-time macros, so each decode below points a thread-local at `allocator` for the
// duration of the call (the decoder's scratch and pixel memory come from it; the result is copied out and freed before returning).
// The allocator must be thread-safe when decodes run on several job threads (HeapAllocator is).
// 8-bit RGBA from PNG or JPEG bytes; false when the bytes are not one of them.
bool DecodeLdrImage(const u8* data, u64 size, u32& width, u32& height, std::vector<u8>& rgba, core::Allocator allocator = core::HeapAllocator());

// Linear float RGB (3 floats per pixel, row 0 on top) from a Radiance .hdr file's bytes; false otherwise.
bool DecodeHdrImage(const u8* data, u64 size, u32& width, u32& height, std::vector<f32>& rgb, core::Allocator allocator = core::HeapAllocator());

// Linear float RGB from an OpenEXR file's bytes (scanline or tiled, ZIP/PIZ/RLE/none; half or float channels); false otherwise.
bool DecodeExrImage(const u8* data, u64 size, u32& width, u32& height, std::vector<f32>& rgb);
}  // namespace render
