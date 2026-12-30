// Source/Render/Tests/EXRTestFile.h
// The parts of small OpenEXR files made in memory by the picture tests: one channel "R".

#pragma once

#include <bit>
#include <vector>

#include "Core/BasicTypes.h"

namespace exr_test
{
	inline constexpr u32 TILED_FLAG = 0x200;
	inline constexpr u32 TILE_DESCRIPTION_BYTES = 9;

	enum class Compression : u8
	{
		NONE = 0,
		RLE = 1,
		PIZ = 4,
	};

	enum class ChannelType : u8
	{
		UINT = 0,
		HALF = 1,
		FLOAT = 2,
	};

	enum class LineOrder : u8
	{
		INCREASING_Y = 0,
		DECREASING_Y = 1,
	};

	inline void AddU32(std::vector<u8>& bytes, u32 value)
	{
		for (u32 shift = 0; shift < 32; shift += 8)
		{
			bytes.push_back(static_cast<u8>(value >> shift)); // little endian
		}
	}

	inline void AddText(std::vector<u8>& bytes, const char* text)
	{
		do
		{
			bytes.push_back(static_cast<u8>(*text));
		} while (*text++ != '\0');
	}

	inline void AddAttribute(std::vector<u8>& bytes, const char* name, const char* type, const std::vector<u8>& value)
	{
		AddText(bytes, name);
		AddText(bytes, type);
		AddU32(bytes, static_cast<u32>(value.size()));
		bytes.insert(bytes.end(), value.begin(), value.end());
	}

	// Everything in front of the "tiles" attribute, or of the end of the header.
	inline void AddHeader
	(
		std::vector<u8>& bytes,
		i32 width,
		i32 height,
		LineOrder lineOrder,
		bool isTiled,
		Compression compression = Compression::NONE,
		ChannelType channelType = ChannelType::FLOAT
	)
	{
		constexpr u32 MAGIC_NUMBER = 0x01312f76;
		constexpr u32 FILE_VERSION = 2;
		AddU32(bytes, MAGIC_NUMBER);
		AddU32(bytes, FILE_VERSION | (isTiled ? TILED_FLAG : 0u));

		std::vector<u8> value;
		AddText(value, "R");
		AddU32(value, static_cast<u32>(channelType));
		AddU32(value, 0); // linear flag and reserved bytes
		AddU32(value, 1); // x sampling
		AddU32(value, 1); // y sampling
		value.push_back(0); // end of the channel list
		AddAttribute(bytes, "channels", "chlist", value);
		AddAttribute(bytes, "compression", "compression", { static_cast<u8>(compression) });

		value.clear();
		AddU32(value, 0);
		AddU32(value, 0);
		AddU32(value, static_cast<u32>(width - 1));
		AddU32(value, static_cast<u32>(height - 1));
		AddAttribute(bytes, "dataWindow", "box2i", value);
		AddAttribute(bytes, "displayWindow", "box2i", value);
		AddAttribute(bytes, "lineOrder", "lineOrder", { static_cast<u8>(lineOrder) });

		value.clear();
		AddU32(value, std::bit_cast<u32>(1.0f));
		AddAttribute(bytes, "pixelAspectRatio", "float", value);
		AddAttribute(bytes, "screenWindowWidth", "float", value);
		AddAttribute(bytes, "screenWindowCenter", "v2f", std::vector<u8>(8, u8{ 0 }));
	}
} // namespace exr_test
