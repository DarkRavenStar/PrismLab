// Source/Render/TextureKTX2Writer.cpp
// See TextureKTX2Writer.h. Layout of the file (KTX 2.0 specification, section "File structure"): identifier (12 bytes), header
// (68 bytes), level index (24 bytes per level), data format descriptor, key/value data, then the level data from the smallest
// level to the base level, each level aligned to lcm(texel block size, 4).

#include "TextureKTX2Writer.h"

#include <cstdlib>
#include <cstring>
#include <numeric>

#include "dfdutils/dfd.h"
#include "ktx.h"

namespace
{
	constexpr u8 IDENTIFIER[12] =
	{
		0xAB,
		'K',
		'T',
		'X',
		' ',
		'2',
		'0',
		0xBB,
		'\r',
		'\n',
		0x1A,
		'\n',
	};
	constexpr u32 IDENTIFIER_BYTES = 12;
	// identifier + header + the index of the descriptor, key/value and supercompression blocks
	constexpr u32 HEADER_BYTES = 80;
	constexpr u32 LEVEL_INDEX_ENTRY_BYTES = 24;
	constexpr u32 WORD_ALIGNMENT = 4;

	u64 AlignUp(u64 value, u64 alignment)
	{
		return (value + alignment - 1) / alignment * alignment;
	}

	void Put32(std::vector<u8>& bytes, size_t offset, u32 value)
	{
		for (u32 i = 0; i < 4; ++i)
		{
			bytes[offset + i] = static_cast<u8>(value >> (8 * i));
		}
	}

	void Put64(std::vector<u8>& bytes, size_t offset, u64 value)
	{
		for (u32 i = 0; i < 8; ++i)
		{
			bytes[offset + i] = static_cast<u8>(value >> (8 * i));
		}
	}

	// The key/value pairs as KTX key/value data (malloc'd, the caller frees); empty when there are none.
	bool SerializeKeyValues(const std::vector<render::KTX2KeyValue>& keyValues, u32& keyValueBytes, u8*& keyValueData)
	{
		ktxHashList list;
		ktxHashList_Construct(&list);
		bool ok = true;

		for (const render::KTX2KeyValue& pair : keyValues)
		{
			if (!ok)
			{
				continue;
			}

			const ktx_error_code_e added = ktxHashList_AddKVPair(&list, pair.m_Key, pair.m_ValueSize, pair.m_Value);
			ok = added == KTX_SUCCESS;
		}

		const bool hasKeyValues = !keyValues.empty();

		if (ok && hasKeyValues)
		{
			ok = ktxHashList_Serialize(&list, &keyValueBytes, &keyValueData) == KTX_SUCCESS;
		}

		ktxHashList_Destruct(&list);

		return ok;
	}
} // namespace

namespace render
{
	bool WriteKTX2
	(
		u32 vkFormat,
		u32 width,
		u32 height,
		const std::vector<KTX2Level>& levels,
		u32 blockBytes,
		const std::vector<KTX2KeyValue>& keyValues,
		std::vector<u8>& bytes
	)
	{
		bytes.clear();

		const bool hasNoLevels = levels.empty();

		if (hasNoLevels || width == 0 || height == 0 || blockBytes == 0)
		{
			return false;
		}

		u32* descriptor = vk2dfd(static_cast<enum VkFormat>(vkFormat));

		if (descriptor == nullptr)
		{
			return false;
		}

		// the first word is the total size, itself included
		const u32 descriptorBytes = descriptor[0];

		u32 keyValueBytes = 0;
		u8* keyValueData = nullptr;
		const bool ok = SerializeKeyValues(keyValues, keyValueBytes, keyValueData);

		if (!ok)
		{
			std::free(descriptor);
			std::free(keyValueData);

			return false;
		}

		const u32 levelCount = static_cast<u32>(levels.size());
		const u64 descriptorOffset = HEADER_BYTES + static_cast<u64>(levelCount) * LEVEL_INDEX_ENTRY_BYTES;
		const u64 keyValueOffset = descriptorOffset + descriptorBytes;
		const u64 levelAlignment = std::lcm(static_cast<u64>(blockBytes), static_cast<u64>(WORD_ALIGNMENT));
		std::vector<u64> levelOffsets(levelCount);
		u64 cursor = AlignUp(keyValueOffset + keyValueBytes, levelAlignment);

		for (u32 level = levelCount; level-- > 0;) // the smallest level comes first in the file
		{
			levelOffsets[level] = cursor;
			cursor = AlignUp(cursor + levels[level].m_Size, levelAlignment);
		}
		const u64 totalBytes = levelOffsets[0] + levels[0].m_Size;

		bytes.assign(static_cast<size_t>(totalBytes), 0);
		std::memcpy(bytes.data(), IDENTIFIER, IDENTIFIER_BYTES);
		Put32(bytes, 12, vkFormat);
		Put32(bytes, 16, 1); // typeSize: 1 for block-compressed and 8-bit formats
		Put32(bytes, 20, width);
		Put32(bytes, 24, height);
		Put32(bytes, 28, 0); // pixelDepth: 2D
		Put32(bytes, 32, 0); // layerCount: not an array
		Put32(bytes, 36, 1); // faceCount
		Put32(bytes, 40, levelCount);
		Put32(bytes, 44, 0); // supercompressionScheme: none
		Put32(bytes, 48, static_cast<u32>(descriptorOffset));
		Put32(bytes, 52, descriptorBytes);
		Put32(bytes, 56, keyValueBytes != 0 ? static_cast<u32>(keyValueOffset) : 0);
		Put32(bytes, 60, keyValueBytes);
		Put64(bytes, 64, 0); // supercompression global data offset
		Put64(bytes, 72, 0); // and length

		for (u32 level = 0; level < levelCount; ++level)
		{
			const size_t entry = HEADER_BYTES + static_cast<size_t>(level) * LEVEL_INDEX_ENTRY_BYTES;
			Put64(bytes, entry, levelOffsets[level]);
			Put64(bytes, entry + 8, levels[level].m_Size);
			// uncompressed size: the same without supercompression
			Put64(bytes, entry + 16, levels[level].m_Size);

			std::memcpy(bytes.data() + levelOffsets[level], levels[level].m_Data, static_cast<size_t>(levels[level].m_Size));
		}

		std::memcpy(bytes.data() + descriptorOffset, descriptor, descriptorBytes);

		if (keyValueBytes != 0)
		{
			std::memcpy(bytes.data() + keyValueOffset, keyValueData, keyValueBytes);
		}

		std::free(descriptor);
		std::free(keyValueData);

		return true;
	}

	bool IsKTX2FormatDescriptor(u32 vkFormat, std::span<const u8> descriptor)
	{
		u32* const expected = vk2dfd(static_cast<enum VkFormat>(vkFormat));

		if (expected == nullptr)
		{
			return false;
		}

		// the first word is the total size, itself included
		const bool isSameSize = descriptor.size() == expected[0];
		const bool isEqual = isSameSize && std::memcmp(descriptor.data(), expected, descriptor.size()) == 0;
		std::free(expected);

		return isEqual;
	}
} // namespace render
