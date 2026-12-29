// Source/Render/SceneColorAtlas.h
// The layout of the blurred copies of the opaque scene that transmissive surfaces refract (KHR_materials_transmission). The viewer
// draws the opaque geometry, makes the scene's mip-like chain and packs every level into one texture, the atlas.
//
// Layout:
//   - Each level of the chain is half the size of the one before, blurred by a 13-tap downsample.
//   - Level 0 fills the left part of the atlas.
//   - Levels 1 and up are stacked in a column to its right.
//
// Shader copies:
//   - Shaders/PBR.hlsl (SampleSceneColor) and Shaders/Post.hlsl (PSSceneAtlas) repeat the same arithmetic.
//   - This header is its host-free reference, tested in Tests/SceneColorAtlasTests.cpp.
//
//   +----------------+--------+
//   |                | level 1|
//   |    level 0     +----+---+
//   |                | l2 |l3.|
//   +----------------+----+---+   (levels 3 and up continue down the column)

#pragma once

#include <algorithm>

#include "Core/BasicTypes.h"

namespace render
{
	// Levels of the chain at most, level 0 included (Post.hlsl names six textures for levels 1 and up).
	inline constexpr u32 SCENE_COLOR_MAX_LEVELS = 7;
	// The smallest edge a level may have on its short side; the chain stops before a level goes below it.
	inline constexpr u32 SCENE_COLOR_MIN_LEVEL_EDGE = 8;

	struct SceneColorRect
	{
		u32 m_X = 0;
		u32 m_Y = 0;
		u32 m_Width = 0;
		u32 m_Height = 0;
	};

	// A u32 shifted by this many bits or more is undefined behaviour, so such levels are answered without shifting.
	constexpr u32 SCENE_COLOR_SHIFT_LIMIT = 32;

	// Edge of level `level` for a scene edge of `edge`: halved per level, rounding down, never below 1 texel.
	constexpr u32 SceneColorLevelExtent(u32 edge, u32 level)
	{
		return level >= SCENE_COLOR_SHIFT_LIMIT ? 1u : std::max(1u, edge >> level);
	}

	// Number of levels (level 0 included) for a scene of width x height: as many as keep SCENE_COLOR_MIN_LEVEL_EDGE texels on the
	// short side, between 1 and SCENE_COLOR_MAX_LEVELS.
	constexpr u32 SceneColorLevelCount(u32 width, u32 height)
	{
		u32 count = 1;

		while (count < SCENE_COLOR_MAX_LEVELS)
		{
			const u32 shortSide = std::min(SceneColorLevelExtent(width, count), SceneColorLevelExtent(height, count));

			if (shortSide < SCENE_COLOR_MIN_LEVEL_EDGE)
			{
				break;
			}

			++count;
		}

		return count;
	}

	// Size of the atlas texture: the scene's width plus level 1's width, and the scene's height (the column of levels 1 and up is
	// never taller than level 0).
	constexpr u32 SceneColorAtlasWidth(u32 width)
	{
		return width + SceneColorLevelExtent(width, 1);
	}

	// Whether the atlas of a scene this wide fits into a texture of the device (Capabilities::m_MaxTextureSide).
	constexpr bool DoesSceneColorAtlasFit(u32 width, u32 maxTextureSide)
	{
		return SceneColorAtlasWidth(width) <= maxTextureSide;
	}

	// The rectangle of `level` in the atlas.
	constexpr SceneColorRect SceneColorLevelRect(u32 width, u32 height, u32 level)
	{
		SceneColorRect rect;
		rect.m_Width = SceneColorLevelExtent(width, level);
		rect.m_Height = SceneColorLevelExtent(height, level);

		if (level == 0)
		{
			return rect;
		}

		rect.m_X = width;

		for (u32 below = 1; below < level; ++below)
		{
			rect.m_Y += SceneColorLevelExtent(height, below);
		}

		return rect;
	}
} // namespace render
