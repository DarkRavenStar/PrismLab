// Source/Render/Tests/DamagedImageTests.cpp
// Picture files with damaged headers: a decode refuses them, it does not end the program or write outside its memory.

#include <bit>
#include <vector>

#include "doctest/doctest.h"

#include "EXRTestFile.h"

#include "Render/ImageDecode.h"

namespace
{
	constexpr f32 LEFT_TEXEL = 0.25f;
	constexpr f32 RIGHT_TEXEL = 0.75f;

	// An uncompressed OpenEXR file of 2 x 1 texels in two tiles of one texel, with one 32-bit channel.
	// `tileBytes` is the size of the "tiles" attribute, `firstTileX` the position the first tile says it has.
	std::vector<u8> MakeTiledEXR(u32 tileBytes, i32 firstTileX)
	{
		std::vector<u8> bytes;
		exr_test::AddHeader(bytes, 2, 1, exr_test::LineOrder::INCREASING_Y, true);

		std::vector<u8> value;
		exr_test::AddU32(value, 1); // tile width
		exr_test::AddU32(value, 1); // tile height
		value.push_back(0); // one level
		value.resize(tileBytes);
		exr_test::AddAttribute(bytes, "tiles", "tiledesc", value);
		bytes.push_back(0); // end of the header

		constexpr u32 TILE_COUNT = 2;
		constexpr u32 OFFSET_BYTES = 8;
		constexpr u32 TILE_CHUNK_BYTES = 24; // position and level (4 x 4), data size (4), one texel (4)
		const u32 firstChunk = static_cast<u32>(bytes.size()) + TILE_COUNT * OFFSET_BYTES;

		for (u32 tile = 0; tile < TILE_COUNT; ++tile)
		{
			exr_test::AddU32(bytes, firstChunk + tile * TILE_CHUNK_BYTES);
			exr_test::AddU32(bytes, 0); // high half
		}

		for (u32 tile = 0; tile < TILE_COUNT; ++tile)
		{
			exr_test::AddU32(bytes, tile == 0 ? static_cast<u32>(firstTileX) : tile);
			exr_test::AddU32(bytes, 0); // tile row
			exr_test::AddU32(bytes, 0); // level x
			exr_test::AddU32(bytes, 0); // level y
			exr_test::AddU32(bytes, sizeof(f32));
			exr_test::AddU32(bytes, std::bit_cast<u32>(tile == 0 ? LEFT_TEXEL : RIGHT_TEXEL));
		}

		return bytes;
	}
} // namespace

TEST_CASE("TiledEXRIsDecoded")
{
	const std::vector<u8> file = MakeTiledEXR(exr_test::TILE_DESCRIPTION_BYTES, 0);
	u32 width = 0;
	u32 height = 0;
	std::vector<f32> rgb;

	REQUIRE(render::DecodeEXRImage(file.data(), file.size(), width, height, rgb));
	CHECK(width == 2);
	CHECK(height == 1);
	CHECK((rgb == std::vector<f32>{ LEFT_TEXEL, LEFT_TEXEL, LEFT_TEXEL, RIGHT_TEXEL, RIGHT_TEXEL, RIGHT_TEXEL }));
}

TEST_CASE("TiledEXRWithATileLeftOfThePictureIsRefused")
{
	constexpr i32 TILE_LEFT_OF_THE_PICTURE = -1;
	const std::vector<u8> file = MakeTiledEXR(exr_test::TILE_DESCRIPTION_BYTES, TILE_LEFT_OF_THE_PICTURE);
	u32 width = 0;
	u32 height = 0;
	std::vector<f32> rgb;

	CHECK_FALSE(render::DecodeEXRImage(file.data(), file.size(), width, height, rgb));
	CHECK(rgb.empty());
}

TEST_CASE("TiledEXRWithACutTileDescriptionIsRefused")
{
	for (u32 tileBytes = 1; tileBytes < exr_test::TILE_DESCRIPTION_BYTES; ++tileBytes)
	{
		CAPTURE(tileBytes);
		const std::vector<u8> file = MakeTiledEXR(tileBytes, 0);
		CHECK_FALSE(render::IsEXRWithinPixelLimit(file.data(), file.size()));
	}
}

TEST_CASE("JPEGWithMoreThan256HuffmanCodesIsRefused")
{
	constexpr u32 CODE_LENGTHS = 16;
	constexpr u32 FIRST_CROWDED_LENGTH = 9; // shorter codes would run out before 256 are given
	constexpr u8 CODES_PER_LENGTH = 200;
	constexpr u32 CODE_COUNT = (CODE_LENGTHS - FIRST_CROWDED_LENGTH + 1) * CODES_PER_LENGTH;
	constexpr u32 SEGMENT_BYTES = 2 + 1 + CODE_LENGTHS + CODE_COUNT;

	std::vector<u8> file =
	{
		0xff,
		0xd8, // start of the picture
		0xff,
		0xc4, // Huffman table
		static_cast<u8>(SEGMENT_BYTES >> 8),
		static_cast<u8>(SEGMENT_BYTES & 0xff),
		0x00, // first DC table
	};

	for (u32 length = 1; length <= CODE_LENGTHS; ++length)
	{
		file.push_back(length < FIRST_CROWDED_LENGTH ? u8{ 0 } : CODES_PER_LENGTH);
	}

	file.resize(file.size() + CODE_COUNT);
	u32 width = 0;
	u32 height = 0;

	// The address sanitizer or the bounds check of the undefined behaviour sanitizer sees the write past the table.
	CHECK_FALSE(render::ReadImageSize(file.data(), file.size(), width, height));
}
