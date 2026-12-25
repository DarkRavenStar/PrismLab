// Source/Fuzz/ImageFuzz.cpp
// Model textures and environment files (PNG, JPEG, Radiance .hdr, OpenEXR): any bytes.

#include <vector>

#include "Fuzz/FuzzSupport.h"

#include "Core/Allocator.h"
#include "Render/ImageDecode.h"

extern "C" int LLVMFuzzerTestOneInput(const u8* data, std::size_t size)
{
	u32 width = 0;
	u32 height = 0;
	std::vector<u8> rgba;
	std::vector<f32> rgb;

	if (render::DecodeLdrImage(data, size, width, height, rgba, core::HeapAllocator()))
	{
		FUZZ_REQUIRE(rgba.size() == static_cast<std::size_t>(width) * height * 4, "LDR size");
	}

	if (render::DecodeHDRImage(data, size, width, height, rgb, core::HeapAllocator()))
	{
		FUZZ_REQUIRE(rgb.size() == static_cast<std::size_t>(width) * height * 3, "HDR size");
	}

	if (render::DecodeEXRImage(data, size, width, height, rgb))
	{
		FUZZ_REQUIRE(rgb.size() == static_cast<std::size_t>(width) * height * 3, "EXR size");
	}

	return 0;
}
