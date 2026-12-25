// Source/Fuzz/TextureCacheFuzz.cpp
// The KTX2 files of the texture cache: any bytes. A texture that parses must have its levels inside its data and must
// serialize and parse again unchanged. The file carries a hash of its content, so the mutator writes the hash that fits
// the mutated bytes; without it nothing changed would get past the check.

#include <algorithm>
#include <cstring>
#include <string_view>
#include <vector>

#include "Fuzz/FuzzSupport.h"

#include "Core/Hash.h"
#include "Render/TextureCache.h"

extern "C" std::size_t LLVMFuzzerMutate(u8* data, std::size_t size, std::size_t maxSize);

namespace
{
	// KTX2 layout (Khronos KTX 2.0): width and height in the header, then one {offset, length, unpacked length} per level
	constexpr std::size_t WIDTH_OFFSET = 20;
	constexpr std::size_t HEIGHT_OFFSET = 24;
	constexpr std::size_t LEVEL_COUNT_OFFSET = 40;
	constexpr std::size_t LEVEL_INDEX_OFFSET = 80;
	constexpr std::size_t LEVEL_INDEX_BYTES = 3 * sizeof(u64);
	constexpr u32 SEED_SIDE = 16;
	constexpr u64 SEED_KEY = 1;
	constexpr render::TextureFormat FORMATS[] =
	{
		render::TextureFormat::RGBA8,
		render::TextureFormat::RGBA8_SRGB,
		render::TextureFormat::BC7,
		render::TextureFormat::BC7_SRGB,
		render::TextureFormat::BC5,
		render::TextureFormat::BC4,
		render::TextureFormat::ASTC_4X4,
		render::TextureFormat::ASTC_4X4_SRGB,
	};

	const std::vector<u8>& SeedBytes()
	{
		static const std::vector<u8> bytes = []
		{
			const std::vector<u8> pixels(static_cast<std::size_t>(SEED_SIDE) * SEED_SIDE * 4, 128);
			render::CompressedTexture texture;
			render::CompressOptions options;
			options.m_Quality = render::CompressionQuality::FAST;
			const bool isCompressed = render::CompressTexture
			(
				pixels,
				SEED_SIDE,
				SEED_SIDE,
				render::TextureRole::COLOR,
				render::TextureFormat::BC7,
				options,
				texture
			);

			FUZZ_REQUIRE(isCompressed, "the seed texture does not compress");

			return render::SerializeCompressedTexture(texture, SEED_KEY);
		}();

		return bytes;
	}

	// The position behind the key `name` and its terminator, 0 when the bytes do not hold `valueBytes` there.
	std::size_t FindEntry(const u8* data, std::size_t size, std::string_view name, std::size_t valueBytes)
	{
		const std::string_view text(reinterpret_cast<const char*>(data), size);
		const std::size_t found = text.find(name);

		if (found == std::string_view::npos)
		{
			return 0;
		}

		const std::size_t value = found + name.size() + 1;

		if (value + valueBytes > size)
		{
			return 0;
		}

		return value;
	}

	// The hash of the levels the level index names, seeded with `hash`; false when a level lies outside the bytes.
	bool HashLevels(const u8* data, std::size_t size, u64& hash)
	{
		u32 levelCount = 0;
		std::memcpy(&levelCount, data + LEVEL_COUNT_OFFSET, sizeof levelCount);

		for (u32 level = 0; level < levelCount; ++level)
		{
			const std::size_t entry = LEVEL_INDEX_OFFSET + level * LEVEL_INDEX_BYTES;

			if (entry + LEVEL_INDEX_BYTES > size)
			{
				return false;
			}

			u64 offset = 0;
			u64 length = 0;
			std::memcpy(&offset, data + entry, sizeof offset);
			std::memcpy(&length, data + entry + sizeof offset, sizeof length);

			if (offset > size || length > size - offset)
			{
				return false;
			}

			hash = core::HashBytes64(data + offset, length, hash);
		}

		return true;
	}

	// Writes the content hash TextureCache.cpp checks, trying each format the cache holds until the file parses.
	void Seal(u8* data, std::size_t size)
	{
		const std::size_t role = FindEntry(data, size, "PrismLabRole", 1);
		const std::size_t check = FindEntry(data, size, "PrismLabCheck", sizeof(u64));

		if (size < LEVEL_INDEX_OFFSET || role == 0 || check == 0)
		{
			return;
		}

		u32 width = 0;
		u32 height = 0;
		std::memcpy(&width, data + WIDTH_OFFSET, sizeof width);
		std::memcpy(&height, data + HEIGHT_OFFSET, sizeof height);

		for (const render::TextureFormat format : FORMATS)
		{
			u64 hash = core::FNV1A_64_OFFSET_BASIS;

			for (const u64 value : { u64{ width }, u64{ height }, static_cast<u64>(format), u64{ data[role] } })
			{
				hash = core::Fnv1a64Bytes(&value, sizeof value, hash);
			}

			if (!HashLevels(data, size, hash))
			{
				return;
			}

			std::memcpy(data + check, &hash, sizeof hash);
			render::CompressedTexture texture;
			u64 key = 0;

			if (render::ParseCompressedTexture(data, size, texture, key))
			{
				return;
			}
		}
	}
} // namespace

extern "C" std::size_t LLVMFuzzerCustomMutator(u8* data, std::size_t size, std::size_t maxSize, u32 seed)
{
	const std::vector<u8>& start = SeedBytes();
	const std::size_t startSize = start.size();
	const bool isRestart = size < LEVEL_INDEX_OFFSET || seed % 64 == 0;

	if (isRestart && startSize <= maxSize)
	{
		std::memcpy(data, start.data(), startSize);
		size = startSize;
	}

	const std::size_t mutated = std::min(LLVMFuzzerMutate(data, size, maxSize), maxSize);
	Seal(data, mutated);

	return mutated;
}

extern "C" int LLVMFuzzerTestOneInput(const u8* data, std::size_t size)
{
	render::CompressedTexture texture;
	u64 key = 0;

	if (!render::ParseCompressedTexture(data, size, texture, key))
	{
		return 0;
	}

	for (const render::CompressedLevel& level : texture.m_Levels)
	{
		FUZZ_REQUIRE
		(
			level.m_Offset <= texture.m_Data.size() && level.m_Size <= texture.m_Data.size() - level.m_Offset,
			"a level lies outside the data"
		);
	}

	const std::vector<u8> bytes = render::SerializeCompressedTexture(texture, key);
	FUZZ_REQUIRE(!bytes.empty(), "a parsed texture does not serialize");
	render::CompressedTexture again;
	u64 againKey = 0;
	FUZZ_REQUIRE(render::ParseCompressedTexture(bytes.data(), bytes.size(), again, againKey), "our own bytes do not parse");
	FUZZ_REQUIRE(againKey == key && again.m_Data == texture.m_Data, "serialize and parse changes the texture");

	return 0;
}
