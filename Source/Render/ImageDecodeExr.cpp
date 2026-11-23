// Source/Render/ImageDecodeExr.cpp
// OpenEXR decoding on tinyexr (vendored, see thirdparty/tinyexr/README.md); the one place that compiles it.
#include <cstdio>
#include <cstdlib>

#include "ImageDecode.h"

#define TINYEXR_USE_MINIZ 1
#define TINYEXR_USE_THREAD 0
#define TINYEXR_IMPLEMENTATION
#include "tinyexr/tinyexr.h"

namespace render
{
bool DecodeExrImage(const u8* data, u64 size, u32& width, u32& height, std::vector<f32>& rgb)
{
    float* rgba = nullptr;
    int w = 0;
    int h = 0;
    const char* error = nullptr;
    if (LoadEXRFromMemory(&rgba, &w, &h, data, static_cast<size_t>(size), &error) != TINYEXR_SUCCESS)
    {
        if (error != nullptr)
        {
            std::fprintf(stderr, "render: EXR decode failed: %s\n", error);
            FreeEXRErrorMessage(error);
        }
        return false;
    }
    width = static_cast<u32>(w);
    height = static_cast<u32>(h);
    const size_t pixelCount = static_cast<size_t>(w) * static_cast<size_t>(h);
    rgb.resize(pixelCount * 3);
    for (size_t i = 0; i < pixelCount; ++i)
    {
        rgb[i * 3 + 0] = rgba[i * 4 + 0];
        rgb[i * 3 + 1] = rgba[i * 4 + 1];
        rgb[i * 3 + 2] = rgba[i * 4 + 2];
    }
    std::free(rgba);
    return true;
}
}  // namespace render
