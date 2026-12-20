// Source/Render/MipResidency.h
// How many bytes of a texture's mip chain a screen of a given size needs. Host-free and header-only: pure functions of sizes.
//
//   // A 4096 x 4096 BC7 texture shown whole across a 1920 pixel wide screen has more texels than pixels at level 0, so its
//   // chain can start at level 1:
//   const u64 residentBytes = render::GetResidentMipBytes(4096, 4096, render::TextureFormat::BC7, 1920); // 5592432
//   const u64 fullBytes = render::GetMipChainBytes(4096, 4096, render::TextureFormat::BC7, 0);          // 22369648
//
// The result is an estimate for a texture that fits the screen once: the whole texture visible, no magnification and no
// partial view. A texture viewed in part (cropped, zoomed, a small part of a large UV range) or magnified shows fewer texels
// than the texture holds across the same pixels and needs finer levels than the estimate keeps; the inputs here carry no
// UV, zoom or derivative information, so the function cannot bound what a view can sample.
//
// The levels follow CompressTexture (TextureCompression.h): each level halves both sides, rounded down, to at least 1,
// until both sides are 1. Level sizes come from TextureLevelBytes (RenderFormat.h), so block padding is counted.

#pragma once

#include <algorithm>

#include "RenderFormat.h"

#include "Core/BasicTypes.h"

namespace render
{
	// The finest level a texture of width x height needs when the whole texture is shown at most `screenSide` pixels across:
	// the finest level whose longer side is still at least `screenSide`. Finer levels hold more texels than the screen has
	// pixels, so for a full, unmagnified view they are never the sharper choice (not so for a partial or magnified view).
	// 0 when the longer side is not above `screenSide`. A `screenSide` of 0 counts as 1, so the result stays inside the chain.
	constexpr u32 GetFirstResidentMipLevel(u32 width, u32 height, u32 screenSide)
	{
		const u32 neededSide = std::max(screenSide, 1u);
		u32 longerSide = std::max(width, height);
		u32 level = 0;

		while ((longerSide >> 1) >= neededSide)
		{
			longerSide >>= 1;
			++level;
		}

		return level;
	}

	// Bytes of the levels of one format from `firstLevel` down to 1 x 1. 0 for a size of 0 or a first level past the end of
	// the chain.
	constexpr u64 GetMipChainBytes(u32 width, u32 height, TextureFormat format, u32 firstLevel)
	{
		if (width == 0 || height == 0)
		{
			return 0;
		}

		u64 bytes = 0;
		u32 level = 0;
		u32 levelWidth = width;
		u32 levelHeight = height;
		bool isLastLevel = false;

		while (!isLastLevel)
		{
			if (level >= firstLevel)
			{
				bytes += TextureLevelBytes(format, levelWidth, levelHeight);
			}

			isLastLevel = levelWidth == 1 && levelHeight == 1;
			levelWidth = std::max(1u, levelWidth >> 1);
			levelHeight = std::max(1u, levelHeight >> 1);
			++level;
		}

		return bytes;
	}

	// Bytes of the chain cut at the level a screen `screenSide` pixels across needs (GetFirstResidentMipLevel): what stays in
	// memory when the finer levels are streamed out, for a texture that fits the screen once.
	constexpr u64 GetResidentMipBytes(u32 width, u32 height, TextureFormat format, u32 screenSide)
	{
		return GetMipChainBytes(width, height, format, GetFirstResidentMipLevel(width, height, screenSide));
	}
} // namespace render
