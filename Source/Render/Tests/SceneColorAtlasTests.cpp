// Source/Render/Tests/SceneColorAtlasTests.cpp
// Host-free tests of the scene colour atlas layout (SceneColorAtlas.h): how many levels a picture gets, where each level sits in
// the atlas, and that no two levels overlap or leave the texture. The shaders repeat this arithmetic; a change here shows as
// a failure of the GPU test (TransmissionGPUTest.cpp) too.

#include <vector>

#include "doctest/doctest.h"

#include "Render/SceneColorAtlas.h"

TEST_CASE("SceneColorLevelExtentHandlesLargeLevels")
{
	constexpr u32 MAX_EDGE = 0xffffffffu;

	CHECK(render::SceneColorLevelExtent(MAX_EDGE, render::SCENE_COLOR_SHIFT_LIMIT - 1) == 1);
	CHECK(render::SceneColorLevelExtent(MAX_EDGE, render::SCENE_COLOR_SHIFT_LIMIT) == 1);
	CHECK(render::SceneColorLevelExtent(MAX_EDGE, render::SCENE_COLOR_SHIFT_LIMIT * 3) == 1);
}

TEST_CASE("SceneColorLevelCountStopsAtTheMinimumEdge")
{
	// 1024 .. 16, capped at seven levels
	CHECK(render::SceneColorLevelCount(1024, 1024) == render::SCENE_COLOR_MAX_LEVELS);

	CHECK(render::SceneColorLevelCount(128, 128) == 5); // 128, 64, 32, 16, 8
	CHECK(render::SceneColorLevelCount(96, 96) == 4); // 96, 48, 24, 12; the next, 6, is under the minimum
	CHECK(render::SceneColorLevelCount(1920, 40) == 3); // the short side decides: 40, 20, 10
	CHECK(render::SceneColorLevelCount(8, 8) == 1);
	CHECK(render::SceneColorLevelCount(1, 1) == 1);
	CHECK(render::SceneColorLevelCount(0, 0) == 1);
}

TEST_CASE("SceneColorLevelRectsTileTheAtlasWithoutOverlap")
{
	const u32 sizes[][2] =
	{
		{ 96, 96 },
		{ 128, 72 },
		{ 1920, 1080 },
		{ 257, 129 },
		{ 64, 1000 },
	};

	for (const auto& size : sizes)
	{
		const u32 width = size[0];
		const u32 height = size[1];
		const u32 atlasWidth = render::SceneColorAtlasWidth(width);
		const u32 levels = render::SceneColorLevelCount(width, height);
		CHECK(render::SceneColorLevelRect(width, height, 0).m_X == 0);
		CHECK(render::SceneColorLevelRect(width, height, 0).m_Width == width);
		std::vector<u8> covered(static_cast<size_t>(atlasWidth) * height, 0);
		bool isInside = true;
		bool isOverlapping = false;

		for (u32 level = 0; level < levels; ++level)
		{
			const render::SceneColorRect rect = render::SceneColorLevelRect(width, height, level);
			isInside = isInside && rect.m_X + rect.m_Width <= atlasWidth && rect.m_Y + rect.m_Height <= height;

			if (!isInside)
			{
				break;
			}

			for (u32 y = rect.m_Y; y < rect.m_Y + rect.m_Height; ++y)
			{
				for (u32 x = rect.m_X; x < rect.m_X + rect.m_Width; ++x)
				{
					isOverlapping = isOverlapping || covered[static_cast<size_t>(y) * atlasWidth + x] != 0;
					covered[static_cast<size_t>(y) * atlasWidth + x] = 1;
				}
			}
		}

		CHECK(isInside);
		CHECK(!isOverlapping);
	}
}

// The atlas is half as wide again as the picture, so with glass a picture can be too large that fits without it.
TEST_CASE("SceneColorAtlasFitsUpToTwoThirdsOfTheLargestTexture")
{
	constexpr u32 MAX_TEXTURE_SIDE = 16384;
	constexpr u32 LARGEST_PICTURE = 10923; // 10923 + 5461

	CHECK(render::DoesSceneColorAtlasFit(LARGEST_PICTURE, MAX_TEXTURE_SIDE));
	CHECK(!render::DoesSceneColorAtlasFit(LARGEST_PICTURE + 1, MAX_TEXTURE_SIDE));
	CHECK(render::DoesSceneColorAtlasFit(MAX_TEXTURE_SIDE, 0xffffffffu)); // a device that names no limit
}

TEST_CASE("SceneColorLevelRectsOfASmallPicture")
{
	// 96 x 96: level 0 at the left, level 1 (48 x 48) at the top of the column, level 2 (24 x 24) below it, level 3 (12 x 12) below that.
	CHECK(render::SceneColorAtlasWidth(96) == 144);
	const render::SceneColorRect level1 = render::SceneColorLevelRect(96, 96, 1);
	CHECK((level1.m_X == 96 && level1.m_Y == 0 && level1.m_Width == 48 && level1.m_Height == 48));
	const render::SceneColorRect level2 = render::SceneColorLevelRect(96, 96, 2);
	CHECK((level2.m_X == 96 && level2.m_Y == 48 && level2.m_Width == 24 && level2.m_Height == 24));
	const render::SceneColorRect level3 = render::SceneColorLevelRect(96, 96, 3);
	CHECK((level3.m_X == 96 && level3.m_Y == 72 && level3.m_Width == 12 && level3.m_Height == 12));
}
