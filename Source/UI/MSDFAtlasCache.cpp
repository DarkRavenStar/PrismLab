// Source/UI/MSDFAtlasCache.cpp
// See MSDFAtlasCache.h.

#include "UI/MSDFAtlasCache.h"

#include <bit>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <system_error>
#include <type_traits>
#include <utility>

#include "ft2build.h"
#include FT_FREETYPE_H

#include "Core/Hash.h"
#include "Platform/FileRead.h"
#include "Platform/FileWrite.h"

namespace
{

	// glyph rectangles are 16-bit (GlyphRecord), so an atlas side never exceeds this
	constexpr u32 MAXIMUM_ATLAS_SIDE = 0xffffu;
	constexpr u32 BYTES_PER_TEXEL = 4;

	// The file's first bytes. Every field is 4 or 8 bytes wide and in order, so the struct has no padding and is the file's layout.
	struct CacheHeader
	{
		u32 m_Magic = ui::ATLAS_CACHE_MAGIC;
		u32 m_FormatVersion = ui::ATLAS_CACHE_FORMAT_VERSION;
		u64 m_Key = 0;
		u32 m_Width = 0;
		u32 m_Height = 0;
		f32 m_PixelsPerEm = 0.0f;
		f32 m_FieldRangePixels = 0.0f;
		f32 m_AscentEm = 0.0f;
		f32 m_DescentEm = 0.0f;
		f32 m_LineGapEm = 0.0f;
		u32 m_GlyphCount = 0;
		u32 m_KerningCount = 0;
		u32 m_Reserved = 0; // zero; keeps the size a multiple of 8
	};

	static_assert(sizeof(CacheHeader) == ui::ATLAS_CACHE_HEADER_BYTES);
	static_assert(std::is_trivially_copyable_v<ui::GlyphRecord> && sizeof(ui::GlyphRecord) == 32);
	static_assert(std::is_trivially_copyable_v<ui::KerningPair> && sizeof(ui::KerningPair) == 12);

	template <typename T>
	void Append(std::vector<u8>& file, const T* items, size_t count)
	{
		const size_t bytes = count * sizeof(T);

		if (bytes != 0)
		{
			const size_t offset = file.size();
			file.resize(offset + bytes);
			std::memcpy(file.data() + offset, items, bytes);
		}
	}

	bool AreMetricsFinite(const CacheHeader& header)
	{
		const bool isPixelsPerEmFinite = std::isfinite(header.m_PixelsPerEm);
		const bool isFieldRangeFinite = std::isfinite(header.m_FieldRangePixels);
		const bool isAscentFinite = std::isfinite(header.m_AscentEm);
		const bool isDescentFinite = std::isfinite(header.m_DescentEm);
		const bool isLineGapFinite = std::isfinite(header.m_LineGapEm);

		return isPixelsPerEmFinite &&
			header.m_PixelsPerEm > 0.0f &&
			isFieldRangeFinite &&
			header.m_FieldRangePixels > 0.0f &&
			isAscentFinite &&
			isDescentFinite &&
			isLineGapFinite;
	}

	// Glyph cells inside the atlas, code points strictly increasing (BuildGlyphLookup and the binary search need that), finite metrics.
	bool AreGlyphsConsistent(const std::vector<ui::GlyphRecord>& glyphs, u32 width, u32 height)
	{
		for (size_t i = 0; i < glyphs.size(); ++i)
		{
			const ui::GlyphRecord& glyph = glyphs[i];

			const bool isAdvanceFinite = std::isfinite(glyph.m_AdvanceEm);
			const bool isLeftFinite = std::isfinite(glyph.m_LeftEm);
			const bool isBottomFinite = std::isfinite(glyph.m_BottomEm);
			const bool isRightFinite = std::isfinite(glyph.m_RightEm);
			const bool isTopFinite = std::isfinite(glyph.m_TopEm);

			if ((i > 0 && glyph.m_Codepoint <= glyphs[i - 1].m_Codepoint) ||
				static_cast<u32>(glyph.m_AtlasX) + glyph.m_AtlasWidth > width ||
				static_cast<u32>(glyph.m_AtlasY) + glyph.m_AtlasHeight > height ||
				!isAdvanceFinite ||
				!isLeftFinite ||
				!isBottomFinite ||
				!isRightFinite ||
				!isTopFinite)
			{
				return false;
			}
		}

		return true;
	}

	// Pairs sorted by (left, right), strictly: the same order BuildMSDFAtlas gives.
	bool IsKerningConsistent(const std::vector<ui::KerningPair>& kerning)
	{
		for (size_t i = 0; i < kerning.size(); ++i)
		{
			if (!std::isfinite(kerning[i].m_AdvanceEm))
			{
				return false;
			}

			if (i == 0)
			{
				continue;
			}

			const ui::KerningPair& before = kerning[i - 1];
			const ui::KerningPair& pair = kerning[i];

			if (pair.m_LeftCodepoint < before.m_LeftCodepoint ||
				(pair.m_LeftCodepoint == before.m_LeftCodepoint &&
					pair.m_RightCodepoint <= before.m_RightCodepoint))
			{
				return false;
			}
		}

		return true;
	}
} // namespace

namespace ui
{
	u64 MakeMSDFAtlasCacheKey(const void* fontData, size_t fontSize, const FontSettings& settings)
	{
		// the font's bytes, then the values that decide the atlas as 32-bit words, chained through the seed
		const u64 fontHash = core::HashBytes64(fontData, fontSize);
		const u32 words[] =
		{
			ATLAS_GENERATOR_REVISION,
			ATLAS_MSDFGEN_VERSION,
			FREETYPE_MAJOR * 10000u + FREETYPE_MINOR * 100u + FREETYPE_PATCH,
			static_cast<u32>(fontSize),
			static_cast<u32>(settings.m_OutlineBackend),
			std::bit_cast<u32>(settings.m_PixelsPerEm),
			std::bit_cast<u32>(settings.m_FieldRangePixels),
			std::bit_cast<u32>(settings.m_CornerAngleDegrees),
			settings.m_FirstCodepoint,
			settings.m_LastCodepoint,
			settings.m_ExtraFirstCodepoint,
			settings.m_ExtraLastCodepoint,
			settings.m_MaxAtlasSize,
		};

		return core::HashBytes64(words, sizeof words, fontHash);
	}

	std::string MakeMSDFAtlasCachePath(const char* directory, u32 slot)
	{
		if (directory == nullptr || directory[0] == '\0')
		{
			return {};
		}

		std::string path = directory;

		// Only Windows treats a backslash as a separator; on POSIX it is a valid file-name character.
		const char lastCharacter = path.back();
#ifdef _WIN32
		const bool isSeparator = lastCharacter == '/' || lastCharacter == '\\';
#else
		const bool isSeparator = lastCharacter == '/';
#endif

		if (!isSeparator)
		{
			path += '/';
		}

		char name[48];
		std::snprintf(name, sizeof name, "msdf_atlas_%u.bin", slot);

		return path + name;
	}

	std::vector<u8> EncodeMSDFAtlasCache(const ui::MSDFAtlas& atlas, u64 key)
	{
		CacheHeader header;
		header.m_Key = key;
		header.m_Width = atlas.m_Width;
		header.m_Height = atlas.m_Height;
		header.m_PixelsPerEm = atlas.m_PixelsPerEm;
		header.m_FieldRangePixels = atlas.m_FieldRangePixels;
		header.m_AscentEm = atlas.m_AscentEm;
		header.m_DescentEm = atlas.m_DescentEm;
		header.m_LineGapEm = atlas.m_LineGapEm;
		header.m_GlyphCount = static_cast<u32>(atlas.m_Glyphs.size());
		header.m_KerningCount = static_cast<u32>(atlas.m_Kerning.size());

		std::vector<u8> file;
		file.reserve
		(
			sizeof header + atlas.m_Pixels.size() + atlas.m_Glyphs.size() * sizeof(ui::GlyphRecord) +
			atlas.m_Kerning.size() * sizeof(ui::KerningPair) + ui::ATLAS_CACHE_FOOTER_BYTES
		);

		Append(file, &header, 1);
		Append(file, atlas.m_Pixels.data(), atlas.m_Pixels.size());
		Append(file, atlas.m_Glyphs.data(), atlas.m_Glyphs.size());
		Append(file, atlas.m_Kerning.data(), atlas.m_Kerning.size());
		const u64 hash = core::HashBytes64(file.data(), file.size());
		Append(file, &hash, 1);

		return file;
	}

	bool DecodeMSDFAtlasCache(std::span<const u8> file, u64 key, ui::MSDFAtlas& atlas)
	{
		if (file.size() < ui::ATLAS_CACHE_HEADER_BYTES + ui::ATLAS_CACHE_FOOTER_BYTES)
		{
			return false;
		}

		const size_t bodySize = file.size() - ui::ATLAS_CACHE_FOOTER_BYTES;
		u64 stored = 0;
		std::memcpy(&stored, file.data() + bodySize, sizeof stored);

		if (stored != core::HashBytes64(file.data(), bodySize))
		{
			return false;
		}

		CacheHeader header;
		std::memcpy(&header, file.data(), sizeof header);

		const bool areMetricsFinite = AreMetricsFinite(header);

		if (header.m_Magic != ATLAS_CACHE_MAGIC ||
			header.m_FormatVersion != ATLAS_CACHE_FORMAT_VERSION ||
			header.m_Key != key ||
			header.m_Reserved != 0 ||
			header.m_Width == 0 ||
			header.m_Height == 0 ||
			header.m_Width > MAXIMUM_ATLAS_SIDE ||
			header.m_Height > MAXIMUM_ATLAS_SIDE ||
			!areMetricsFinite)
		{
			return false;
		}

		// 64-bit sums: the counts come from the file (at most 2^32 x 32 bytes + 2^32 x 12 bytes, no overflow)
		const u64 pixelBytes = static_cast<u64>(header.m_Width) * header.m_Height * BYTES_PER_TEXEL;
		const u64 glyphBytes = static_cast<u64>(header.m_GlyphCount) * sizeof(ui::GlyphRecord);
		const u64 kerningBytes = static_cast<u64>(header.m_KerningCount) * sizeof(ui::KerningPair);

		if (ui::ATLAS_CACHE_HEADER_BYTES + pixelBytes + glyphBytes + kerningBytes != bodySize)
		{
			return false;
		}

		ui::MSDFAtlas loaded;
		loaded.m_Width = header.m_Width;
		loaded.m_Height = header.m_Height;
		loaded.m_PixelsPerEm = header.m_PixelsPerEm;
		loaded.m_FieldRangePixels = header.m_FieldRangePixels;
		loaded.m_AscentEm = header.m_AscentEm;
		loaded.m_DescentEm = header.m_DescentEm;
		loaded.m_LineGapEm = header.m_LineGapEm;
		const u8* cursor = file.data() + ui::ATLAS_CACHE_HEADER_BYTES;
		loaded.m_Glyphs.resize(header.m_GlyphCount);
		loaded.m_Kerning.resize(header.m_KerningCount);
		cursor += pixelBytes; // the pixels are copied last, once the tables are known to be good

		// an empty table's data() may be null; memcpy(nullptr, ..., 0) is undefined
		if (glyphBytes > 0)
		{
			std::memcpy(loaded.m_Glyphs.data(), cursor, glyphBytes);
		}

		cursor += glyphBytes;

		if (kerningBytes > 0)
		{
			std::memcpy(loaded.m_Kerning.data(), cursor, kerningBytes);
		}

		const bool areGlyphsConsistent = AreGlyphsConsistent(loaded.m_Glyphs, loaded.m_Width, loaded.m_Height);

		if (!areGlyphsConsistent)
		{
			return false;
		}

		const bool isKerningConsistent = IsKerningConsistent(loaded.m_Kerning);

		if (!isKerningConsistent)
		{
			return false;
		}

		loaded.m_Pixels.assign
		(
			file.data() + ui::ATLAS_CACHE_HEADER_BYTES,
			file.data() + ui::ATLAS_CACHE_HEADER_BYTES + pixelBytes
		);

		BuildGlyphLookup(loaded);
		atlas = std::move(loaded);

		return true;
	}

	bool LoadMSDFAtlasCache(const std::string& path, u64 key, ui::MSDFAtlas& atlas)
	{
		if (path.empty())
		{
			return false;
		}

		// refuse an unreadable or oversized file before allocating anything for it
		// the path is UTF-8 text, so it is read as UTF-8 and not as the narrow code page of the system
		std::error_code sizeError;
		const std::filesystem::path filePath(reinterpret_cast<const char8_t*>(path.c_str()));
		const std::uintmax_t fileBytes = std::filesystem::file_size(filePath, sizeError);

		if (sizeError || fileBytes > MAX_MSDF_ATLAS_CACHE_BYTES)
		{
			return false;
		}

		std::vector<u8> file;

		const bool isFileRead = platform::TryReadWholeFile(path.c_str(), file);

		if (!isFileRead)
		{
			return false;
		}

		if (file.size() > MAX_MSDF_ATLAS_CACHE_BYTES)
		{
			return false;
		}

		const bool isDecoded = DecodeMSDFAtlasCache(file, key, atlas);

		return isDecoded;
	}

	bool SaveMSDFAtlasCache(const std::string& path, u64 key, const ui::MSDFAtlas& atlas)
	{
		const bool isPathEmpty = path.empty();
		const bool arePixelsEmpty = atlas.m_Pixels.empty();

		if (isPathEmpty || arePixelsEmpty)
		{
			return false;
		}

		const std::vector<u8> file = EncodeMSDFAtlasCache(atlas, key);

		return platform::WriteFileAtomically(path.c_str(), file, platform::FailedReplaceOp::REMOVE_TEMPORARY) ==
			platform::PlatformStatus::OK;
	}

	bool BuildMSDFAtlasCached
	(
		const void* fontData,
		size_t fontSize,
		const FontSettings& settings,
		jobs::JobSystem* jobs,
		ui::MSDFAtlas& atlas,
		core::Allocator allocator,
		const char* cacheDirectory,
		u32 slot,
		bool* isFromCache
	)
	{
		if (isFromCache != nullptr)
		{
			*isFromCache = false;
		}

		const std::string path = MakeMSDFAtlasCachePath(cacheDirectory, slot);

		const bool isPathEmpty = path.empty();

		if (isPathEmpty || fontData == nullptr || fontSize == 0)
		{
			return BuildMSDFAtlas(fontData, fontSize, settings, jobs, atlas, allocator);
		}

		const u64 key = MakeMSDFAtlasCacheKey(fontData, fontSize, settings);

		if (LoadMSDFAtlasCache(path, key, atlas))
		{
			if (isFromCache != nullptr)
			{
				*isFromCache = true;
			}

			return true;
		}

		if (!BuildMSDFAtlas(fontData, fontSize, settings, jobs, atlas, allocator))
		{
			return false;
		}

		// a failed save only means the next start bakes again
		MARK_UNUSED(SaveMSDFAtlasCache(path, key, atlas));

		return true;
	}
} // namespace ui
