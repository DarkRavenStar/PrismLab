// source/render/image_decode.cpp
#include "image_decode.h"

#define STB_IMAGE_IMPLEMENTATION
#define STBI_ONLY_PNG
#define STBI_ONLY_JPEG
#define STBI_ONLY_HDR
#define STBI_NO_STDIO
#include <stb/stb_image.h>

namespace render
{
bool DecodeLdrImage(const u8* data, u64 size, u32& width, u32& height, std::vector<u8>& rgba)
{
    int w = 0;
    int h = 0;
    int channels = 0;
    u8* pixels = stbi_load_from_memory(data, static_cast<int>(size), &w, &h, &channels, 4);
    if (pixels == nullptr)
    {
        return false;
    }
    width = static_cast<u32>(w);
    height = static_cast<u32>(h);
    rgba.assign(pixels, pixels + static_cast<size_t>(w) * static_cast<size_t>(h) * 4);
    stbi_image_free(pixels);
    return true;
}

bool DecodeHdrImage(const u8* data, u64 size, u32& width, u32& height, std::vector<f32>& rgb)
{
    if (!stbi_is_hdr_from_memory(data, static_cast<int>(size)))
    {
        return false;
    }
    int w = 0;
    int h = 0;
    int channels = 0;
    f32* pixels = stbi_loadf_from_memory(data, static_cast<int>(size), &w, &h, &channels, 3);
    if (pixels == nullptr)
    {
        return false;
    }
    width = static_cast<u32>(w);
    height = static_cast<u32>(h);
    rgb.assign(pixels, pixels + static_cast<size_t>(w) * static_cast<size_t>(h) * 3);
    stbi_image_free(pixels);
    return true;
}
}  // namespace render
