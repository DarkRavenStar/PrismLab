// Source/Render/Tests/EXRLineOrderTests.cpp
// OpenEXR files written from the bottom row up: the line order says how the rows are stored, not where they belong.

#include <bit>
#include <vector>

#include "doctest/doctest.h"

#include "EXRTestFile.h"

#include "Render/ImageDecode.h"

namespace
{
	constexpr f32 TOP_TEXEL = 0.25f;
	constexpr f32 BOTTOM_TEXEL = 0.75f;
	constexpr u32 ROW_COUNT = 2;
	constexpr u32 OFFSET_BYTES = 8;

	void CheckTopAndBottom(const std::vector<u8>& file)
	{
		u32 width = 0;
		u32 height = 0;
		std::vector<f32> rgb;

		REQUIRE(render::DecodeEXRImage(file.data(), file.size(), width, height, rgb));
		CHECK(width == 1);
		CHECK(height == ROW_COUNT);
		CHECK((rgb == std::vector<f32>{ TOP_TEXEL, TOP_TEXEL, TOP_TEXEL, BOTTOM_TEXEL, BOTTOM_TEXEL, BOTTOM_TEXEL }));
	}

	// 1 x 2 texels, one row per block. Each block states its row; the offset table always starts with the top row.
	std::vector<u8> MakeScanlineEXR(exr_test::LineOrder lineOrder)
	{
		constexpr u32 ROW_BLOCK_BYTES = 12; // row (4), data size (4), one texel (4)
		std::vector<u8> bytes;
		exr_test::AddHeader(bytes, 1, ROW_COUNT, lineOrder, false);
		bytes.push_back(0); // end of the header

		const bool isBottomFirst = lineOrder == exr_test::LineOrder::DECREASING_Y;
		const u32 firstBlock = static_cast<u32>(bytes.size()) + ROW_COUNT * OFFSET_BYTES;

		for (u32 row = 0; row < ROW_COUNT; ++row)
		{
			const u32 place = isBottomFirst ? ROW_COUNT - 1 - row : row;
			exr_test::AddU32(bytes, firstBlock + place * ROW_BLOCK_BYTES);
			exr_test::AddU32(bytes, 0); // high half
		}

		for (u32 place = 0; place < ROW_COUNT; ++place)
		{
			const u32 row = isBottomFirst ? ROW_COUNT - 1 - place : place;
			exr_test::AddU32(bytes, row);
			exr_test::AddU32(bytes, sizeof(f32));
			exr_test::AddU32(bytes, std::bit_cast<u32>(row == 0 ? TOP_TEXEL : BOTTOM_TEXEL));
		}

		return bytes;
	}

	// 1 x 2 texels in one tile. The rows inside a tile always run from top to bottom.
	std::vector<u8> MakeTiledEXR(exr_test::LineOrder lineOrder)
	{
		std::vector<u8> bytes;
		exr_test::AddHeader(bytes, 1, ROW_COUNT, lineOrder, true);

		std::vector<u8> value;
		exr_test::AddU32(value, 1); // tile width
		exr_test::AddU32(value, ROW_COUNT); // tile height
		value.push_back(0); // one level
		exr_test::AddAttribute(bytes, "tiles", "tiledesc", value);
		bytes.push_back(0); // end of the header

		exr_test::AddU32(bytes, static_cast<u32>(bytes.size()) + OFFSET_BYTES);
		exr_test::AddU32(bytes, 0); // high half

		for (u32 i = 0; i < 4; ++i)
		{
			exr_test::AddU32(bytes, 0); // tile column, tile row, level x, level y
		}

		exr_test::AddU32(bytes, ROW_COUNT * sizeof(f32));
		exr_test::AddU32(bytes, std::bit_cast<u32>(TOP_TEXEL));
		exr_test::AddU32(bytes, std::bit_cast<u32>(BOTTOM_TEXEL));

		return bytes;
	}
} // namespace

TEST_CASE("RowsOfAnEXRStayInPlaceWhateverTheLineOrder")
{
	CheckTopAndBottom(MakeScanlineEXR(exr_test::LineOrder::INCREASING_Y));
	CheckTopAndBottom(MakeScanlineEXR(exr_test::LineOrder::DECREASING_Y));
}

TEST_CASE("RowsInTheTilesOfAnEXRStayInPlaceWhateverTheLineOrder")
{
	CheckTopAndBottom(MakeTiledEXR(exr_test::LineOrder::INCREASING_Y));
	CheckTopAndBottom(MakeTiledEXR(exr_test::LineOrder::DECREASING_Y));
}
