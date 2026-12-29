// Source/Render/MipFootprint.h
// Which source texels one texel of the next mip level reads along one axis, shared by the two mip filters
// (BuildImageMipChain in ModelAsset.h and BuildMipChain in TextureCompression.h).
//
// How it works:
//   - The next level halves a size and rounds down.
//   - An even size gives each destination texel two source texels with equal weights.
//   - An odd size 2n + 1 leaves a bit more than two for each of the n destination texels.
//   - Each then reads three, weighted by how much of them its share of the level covers.
//   - So every source texel counts the same in total and the last row and column are not dropped.

#pragma once

#include "Core/BasicTypes.h"

namespace render
{
	inline constexpr u32 MIP_FOOTPRINT_MAX_TEXELS = 3;

	struct MipFootprint
	{
		u32 m_First = 0; // the first source texel read; the others follow it
		u32 m_Count = 1; // source texels read
		// whole numbers that add up to m_TotalWeight
		u32 m_Weights[MIP_FOOTPRINT_MAX_TEXELS] =
		{
			1,
			0,
			0,
		};
		u32 m_TotalWeight = 1;
	};

	// Texel `destination` (below max(1, sourceSize / 2)) of the level made from one of `sourceSize` texels.
	inline MipFootprint GetMipFootprint(u32 sourceSize, u32 destination)
	{
		if (sourceSize == 1)
		{
			return {};
		}

		const u32 half = sourceSize / 2;

		if (sourceSize % 2 == 0)
		{
			return
			{
				.m_First = destination * 2,
				.m_Count = 2,
				.m_Weights = { 1, 1, 0 },
				.m_TotalWeight = 2,
			};
		}

		return
		{
			.m_First = destination * 2,
			.m_Count = 3,
			.m_Weights = { half - destination, half, destination + 1 },
			.m_TotalWeight = sourceSize,
		};
	}
} // namespace render
