// Source/Render/Tests/DamagedImageTests.cpp
// Picture files with damaged headers: a decode refuses them, it does not end the program or write outside its memory.

#include <algorithm>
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

	// An uncompressed OpenEXR file of 1 x 1 texel whose header says it has `blockCount` rows: its offset table has as many
	// entries, and all of them lead to the one row there is.
	std::vector<u8> MakeEXRWithBlockCount(u32 blockCount)
	{
		std::vector<u8> bytes;
		exr_test::AddHeader(bytes, 1, 1, exr_test::LineOrder::INCREASING_Y, false);

		std::vector<u8> value;
		exr_test::AddU32(value, blockCount);
		exr_test::AddAttribute(bytes, "chunkCount", "int", value);
		bytes.push_back(0); // end of the header

		constexpr u32 OFFSET_BYTES = 8;
		const u32 block = static_cast<u32>(bytes.size()) + blockCount * OFFSET_BYTES;

		for (u32 entry = 0; entry < blockCount; ++entry)
		{
			exr_test::AddU32(bytes, block);
			exr_test::AddU32(bytes, 0); // high half
		}

		exr_test::AddU32(bytes, 0); // row
		exr_test::AddU32(bytes, sizeof(f32));
		exr_test::AddU32(bytes, std::bit_cast<u32>(LEFT_TEXEL));

		return bytes;
	}

	// An OpenEXR file of 1 x 1 texel with `block` as its data. More bytes follow, so a read past the block is no read past
	// the file.
	std::vector<u8> MakeEXRWithBlock
	(
		exr_test::Compression compression,
		exr_test::ChannelType channelType,
		const std::vector<u8>& block
	)
	{
		constexpr u32 BYTES_AFTER_THE_BLOCK = 64;
		std::vector<u8> bytes;
		exr_test::AddHeader(bytes, 1, 1, exr_test::LineOrder::INCREASING_Y, false, compression, channelType);
		bytes.push_back(0); // end of the header

		constexpr u32 OFFSET_BYTES = 8;
		exr_test::AddU32(bytes, static_cast<u32>(bytes.size()) + OFFSET_BYTES);
		exr_test::AddU32(bytes, 0); // high half
		exr_test::AddU32(bytes, 0); // row
		exr_test::AddU32(bytes, static_cast<u32>(block.size()));
		bytes.insert(bytes.end(), block.begin(), block.end());
		bytes.resize(bytes.size() + BYTES_AFTER_THE_BLOCK);

		return bytes;
	}

	bool IsEXRDecoded(const std::vector<u8>& file)
	{
		u32 width = 0;
		u32 height = 0;
		std::vector<f32> rgb;

		return render::DecodeEXRImage(file.data(), file.size(), width, height, rgb);
	}

	void AddTexel(std::vector<u8>& bytes, exr_test::ChannelType channelType, bool isLeft)
	{
		if (channelType == exr_test::ChannelType::FLOAT)
		{
			exr_test::AddU32(bytes, std::bit_cast<u32>(isLeft ? LEFT_TEXEL : RIGHT_TEXEL));

			return;
		}

		// high bytes of the two texels as 16-bit floats, 0x3400 and 0x3a00
		constexpr u8 LEFT_HALF_HIGH = 0x34;
		constexpr u8 RIGHT_HALF_HIGH = 0x3a;
		bytes.push_back(0);
		bytes.push_back(isLeft ? LEFT_HALF_HIGH : RIGHT_HALF_HIGH);
	}

	// A sound, uncompressed OpenEXR file of 2 x 1 texels in tiles of `tileSize` x `tileSize`.
	std::vector<u8> MakeSoundTiledEXR(u32 tileSize, exr_test::ChannelType channelType)
	{
		constexpr u32 PICTURE_WIDTH = 2;
		constexpr u32 OFFSET_BYTES = 8;
		std::vector<u8> bytes;
		exr_test::AddHeader
		(
			bytes,
			PICTURE_WIDTH,
			1,
			exr_test::LineOrder::INCREASING_Y,
			true,
			exr_test::Compression::NONE,
			channelType
		);

		std::vector<u8> value;
		exr_test::AddU32(value, tileSize);
		exr_test::AddU32(value, tileSize);
		value.push_back(0); // one level
		exr_test::AddAttribute(bytes, "tiles", "tiledesc", value);
		bytes.push_back(0); // end of the header

		const u32 tileCount = (PICTURE_WIDTH + tileSize - 1) / tileSize;
		const u32 firstTile = static_cast<u32>(bytes.size()) + tileCount * OFFSET_BYTES;
		std::vector<u8> tiles;

		for (u32 tile = 0; tile < tileCount; ++tile)
		{
			exr_test::AddU32(bytes, firstTile + static_cast<u32>(tiles.size()));
			exr_test::AddU32(bytes, 0); // high half

			std::vector<u8> texels;
			const u32 left = tile * tileSize;

			for (u32 x = left; x < std::min(left + tileSize, PICTURE_WIDTH); ++x)
			{
				AddTexel(texels, channelType, x == 0);
			}

			exr_test::AddU32(tiles, tile);
			exr_test::AddU32(tiles, 0); // tile row
			exr_test::AddU32(tiles, 0); // level x
			exr_test::AddU32(tiles, 0); // level y
			exr_test::AddU32(tiles, static_cast<u32>(texels.size()));
			tiles.insert(tiles.end(), texels.begin(), texels.end());
		}

		bytes.insert(bytes.end(), tiles.begin(), tiles.end());

		return bytes;
	}

	// The Huffman data of a PIZ block with an empty bitmap: `codes` holds the code lengths of the symbols 0 to `largestSymbol`
	// (6 bits each), then the codes, of which `codeBits` bits count.
	std::vector<u8> MakePIZBlock(const std::vector<u8>& codes, u32 largestSymbol, u32 codeBits)
	{
		constexpr u32 HUFFMAN_HEADER_BYTES = 20;
		std::vector<u8> bytes = { 1, 0, 0, 0 }; // the first byte of the bitmap behind its last
		exr_test::AddU32(bytes, HUFFMAN_HEADER_BYTES + static_cast<u32>(codes.size()));
		exr_test::AddU32(bytes, 0); // smallest symbol
		exr_test::AddU32(bytes, largestSymbol);
		exr_test::AddU32(bytes, 0); // length of the table, which no reader needs
		exr_test::AddU32(bytes, codeBits);
		exr_test::AddU32(bytes, 0); // unused
		bytes.insert(bytes.end(), codes.begin(), codes.end());

		return bytes;
	}

	constexpr i32 PIZ_PICTURE_WIDTH = 3; // not a multiple of the tile size: the last tile is narrower
	constexpr i32 PIZ_PICTURE_HEIGHT = 2;

	f32 PIZTexel(i32 x, i32 y)
	{
		constexpr f32 STEP = 0.125f;

		return STEP * static_cast<f32>(y * PIZ_PICTURE_WIDTH + x + 1);
	}

	// A sound OpenEXR file of 3 x 2 texels in tiles of 2 x 2, PIZ compressed, with one 32-bit channel. A block that would
	// not get smaller is stored as it is, which is how every writer stores tiles as small as these.
	std::vector<u8> MakeTiledPIZEXR()
	{
		constexpr i32 TILE_SIZE = 2;
		constexpr i32 TILE_COUNT = 2;
		constexpr u32 OFFSET_BYTES = 8;
		std::vector<u8> bytes;
		exr_test::AddHeader
		(
			bytes,
			PIZ_PICTURE_WIDTH,
			PIZ_PICTURE_HEIGHT,
			exr_test::LineOrder::INCREASING_Y,
			true,
			exr_test::Compression::PIZ
		);

		std::vector<u8> value;
		exr_test::AddU32(value, TILE_SIZE);
		exr_test::AddU32(value, TILE_SIZE);
		value.push_back(0); // one level
		exr_test::AddAttribute(bytes, "tiles", "tiledesc", value);
		bytes.push_back(0); // end of the header

		std::vector<u8> offsets;
		std::vector<u8> tiles;
		const u32 firstTile = static_cast<u32>(bytes.size()) + TILE_COUNT * OFFSET_BYTES;

		for (i32 tile = 0; tile < TILE_COUNT; ++tile)
		{
			exr_test::AddU32(offsets, firstTile + static_cast<u32>(tiles.size()));
			exr_test::AddU32(offsets, 0); // high half

			const i32 left = tile * TILE_SIZE;
			const i32 width = std::min(TILE_SIZE, PIZ_PICTURE_WIDTH - left);
			exr_test::AddU32(tiles, static_cast<u32>(tile));
			exr_test::AddU32(tiles, 0); // tile row
			exr_test::AddU32(tiles, 0); // level x
			exr_test::AddU32(tiles, 0); // level y
			exr_test::AddU32(tiles, static_cast<u32>(width * PIZ_PICTURE_HEIGHT * i32{ sizeof(f32) }));

			for (i32 texel = 0; texel < width * PIZ_PICTURE_HEIGHT; ++texel)
			{
				exr_test::AddU32(tiles, std::bit_cast<u32>(PIZTexel(left + texel % width, texel / width)));
			}
		}

		bytes.insert(bytes.end(), offsets.begin(), offsets.end());
		bytes.insert(bytes.end(), tiles.begin(), tiles.end());

		return bytes;
	}

	constexpr i32 RUN_PICTURE_WIDTH = 16;
	constexpr u32 RUN_TEXEL_BITS = 0x3f003f00; // about 0.501: both halves alike, so the whole row is one run

	// A sound, PIZ compressed OpenEXR file of one row of equal texels, as a writer makes it when the code of a run is long:
	// the count of its only run ends in the last byte.
	std::vector<u8> MakePIZEXRThatEndsWithARun()
	{
		constexpr u32 BITMAP_BYTE = (RUN_TEXEL_BITS & 0xffff) / 8; // the bitmap has one bit for each 16-bit value
		constexpr u32 LAST_SYMBOL = 12; // it stands for a run
		constexpr u32 DATA_BITS = 22;
		std::vector<u8> huffman;
		exr_test::AddU32(huffman, 0); // first symbol
		exr_test::AddU32(huffman, LAST_SYMBOL);
		const std::vector<u8> codeLengths = { 0x04, 0x20, 0xc4, 0x14, 0x61, 0xc8, 0x24, 0xa2, 0xcc, 0x30 };
		exr_test::AddU32(huffman, static_cast<u32>(codeLengths.size()));
		exr_test::AddU32(huffman, DATA_BITS);
		exr_test::AddU32(huffman, 0); // reserved
		// 1, 2, ... 11, 12 and 12 bits for the 13 symbols, 6 bits for each length
		huffman.insert(huffman.end(), codeLengths.begin(), codeLengths.end());
		// 01: the value; 000000000001: a run; 00011111: 31 times; 00: not used
		const std::vector<u8> data = { 0x40, 0x04, 0x7c };
		huffman.insert(huffman.end(), data.begin(), data.end());

		std::vector<u8> block;
		exr_test::AddU32(block, BITMAP_BYTE | (BITMAP_BYTE << 16)); // first and last byte of the bitmap that is not 0
		block.push_back(1);
		exr_test::AddU32(block, static_cast<u32>(huffman.size()));
		block.insert(block.end(), huffman.begin(), huffman.end());

		std::vector<u8> bytes;
		exr_test::AddHeader(bytes, RUN_PICTURE_WIDTH, 1, exr_test::LineOrder::INCREASING_Y, false, exr_test::Compression::PIZ);

		bytes.push_back(0); // end of the header
		constexpr u32 OFFSET_BYTES = 8;
		exr_test::AddU32(bytes, static_cast<u32>(bytes.size()) + OFFSET_BYTES);
		exr_test::AddU32(bytes, 0); // high half
		exr_test::AddU32(bytes, 0); // row
		exr_test::AddU32(bytes, static_cast<u32>(block.size()));
		bytes.insert(bytes.end(), block.begin(), block.end());

		return bytes;
	}
} // namespace

// The code of the last run ends in the last byte of the data. A decoder that left this run out would make these texels, up to
// 255 values of a block, black.
TEST_CASE("PIZEXRThatEndsWithARunIsDecodedToItsLastTexel")
{
	const std::vector<u8> file = MakePIZEXRThatEndsWithARun();
	u32 width = 0;
	u32 height = 0;
	std::vector<f32> rgb;

	REQUIRE(render::DecodeEXRImage(file.data(), file.size(), width, height, rgb));
	REQUIRE(width == RUN_PICTURE_WIDTH);
	REQUIRE(height == 1);

	for (size_t value = 0; value < rgb.size(); ++value)
	{
		CAPTURE(value);
		CHECK(rgb[value] == std::bit_cast<f32>(RUN_TEXEL_BITS));
	}
}

// The last tile is narrower than the others: looking for its rows as if it had the full width would read past the end of its
// data.
TEST_CASE("TiledPIZEXRWithANarrowLastTileIsDecoded")
{
	const std::vector<u8> file = MakeTiledPIZEXR();
	u32 width = 0;
	u32 height = 0;
	std::vector<f32> rgb;

	REQUIRE(render::DecodeEXRImage(file.data(), file.size(), width, height, rgb));
	REQUIRE(width == PIZ_PICTURE_WIDTH);
	REQUIRE(height == PIZ_PICTURE_HEIGHT);

	for (i32 texel = 0; texel < PIZ_PICTURE_WIDTH * PIZ_PICTURE_HEIGHT; ++texel)
	{
		CAPTURE(texel);
		CHECK(rgb[static_cast<size_t>(texel) * 3] == PIZTexel(texel % PIZ_PICTURE_WIDTH, texel / PIZ_PICTURE_WIDTH));
	}
}

// Writing each row of an uncompressed file at the place of its entry in the offset table would go far past a picture of one
// row.
TEST_CASE("EXRThatSaysItHasMoreRowsThanItsPictureIsReadInsideThePicture")
{
	constexpr u32 FALSE_BLOCK_COUNT = 1'000'000; // 4 MB of rows behind a picture of 4 bytes
	const std::vector<u8> file = MakeEXRWithBlockCount(FALSE_BLOCK_COUNT);
	u32 width = 0;
	u32 height = 0;
	std::vector<f32> rgb;

	REQUIRE(render::DecodeEXRImage(file.data(), file.size(), width, height, rgb));
	CHECK(width == 1);
	CHECK(height == 1);
	CHECK((rgb == std::vector<f32>{ LEFT_TEXEL, LEFT_TEXEL, LEFT_TEXEL }));
}

// Decoding any of these would read bytes from behind its block, so the file is refused.
TEST_CASE("EXRBlocksShorterThanTheirContentAreRefused")
{
	// An empty bitmap (its first byte behind its last), then Huffman data of no bytes.
	const std::vector<u8> pizBlock = { 1, 0, 0, 0, 0, 0, 0, 0 };
	CHECK_FALSE(IsEXRDecoded(MakeEXRWithBlock(exr_test::Compression::PIZ, exr_test::ChannelType::FLOAT, pizBlock)));

	// "twice 0", then "twice" without the byte to repeat
	const std::vector<u8> rleBlock = { 1, 0, 1 };
	CHECK_FALSE(IsEXRDecoded(MakeEXRWithBlock(exr_test::Compression::RLE, exr_test::ChannelType::FLOAT, rleBlock)));

	const std::vector<u8> cutInteger = { 0, 0, 0 };
	CHECK_FALSE(IsEXRDecoded(MakeEXRWithBlock(exr_test::Compression::NONE, exr_test::ChannelType::UINT, cutInteger)));
}

// Taking the missing values for zero would open the file as a black picture.
TEST_CASE("PIZBlockWhoseHuffmanDataEndsEarlyIsRefused")
{
	constexpr exr_test::Compression PIZ = exr_test::Compression::PIZ;
	constexpr exr_test::ChannelType FLOAT = exr_test::ChannelType::FLOAT;

	// The symbols 0 and 1 have codes of one bit (000001 000001). The texel is two 16-bit values: two codes.
	const std::vector<u8> codes = { 0b0000'0100, 0b0001'0000, 0 };
	CHECK(IsEXRDecoded(MakeEXRWithBlock(PIZ, FLOAT, MakePIZBlock(codes, 1, 2))));
	CHECK_FALSE(IsEXRDecoded(MakeEXRWithBlock(PIZ, FLOAT, MakePIZBlock(codes, 1, 1))));

	// no code lengths
	CHECK_FALSE(IsEXRDecoded(MakeEXRWithBlock(PIZ, FLOAT, MakePIZBlock({}, 0, 0))));
}

// Taking the bits of the integers for those of 32-bit floats would give a black picture.
TEST_CASE("EXRWithIntegerChannelsIsDecodedToItsValues")
{
	const std::vector<u8> three = { 3, 0, 0, 0 };
	const std::vector<u8> file = MakeEXRWithBlock(exr_test::Compression::NONE, exr_test::ChannelType::UINT, three);
	u32 width = 0;
	u32 height = 0;
	std::vector<f32> rgb;

	REQUIRE(render::DecodeEXRImage(file.data(), file.size(), width, height, rgb));
	CHECK((rgb == std::vector<f32>{ 3.0f, 3.0f, 3.0f }));
}

TEST_CASE("TiledEXRWithLargeOrVerySmallTilesIsDecoded")
{
	constexpr u32 LARGER_THAN_THE_PICTURE = 64;

	for (const exr_test::ChannelType channelType : { exr_test::ChannelType::FLOAT, exr_test::ChannelType::HALF })
	{
		for (const u32 tileSize : { 1u, LARGER_THAN_THE_PICTURE })
		{
			CAPTURE(channelType);
			CAPTURE(tileSize);
			const std::vector<u8> file = MakeSoundTiledEXR(tileSize, channelType);
			u32 width = 0;
			u32 height = 0;
			std::vector<f32> rgb;

			CHECK(render::DecodeEXRImage(file.data(), file.size(), width, height, rgb));
			CHECK(width == 2);
			CHECK(height == 1);
			CHECK((rgb == std::vector<f32>{ LEFT_TEXEL, LEFT_TEXEL, LEFT_TEXEL, RIGHT_TEXEL, RIGHT_TEXEL, RIGHT_TEXEL }));
		}
	}
}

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
