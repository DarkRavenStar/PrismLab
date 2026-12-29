// Source/UI/MSDFAtlasCache.h
// The on-disk form of a baked MSDF atlas.
//
// Why:
//   - A start-up that already baked the same font with the same settings loads it instead.
//   - It does not generate every glyph field again.
//
// File:
//   - One file per atlas: `<directory>/msdf_atlas_<slot>.bin`.
//   - Same shape as the pipeline cache file of the Vulkan backend (VulkanPipelineCacheFile.h).
//   - That shape is: payload, then an 8-byte hash footer.
//
// Why the hash is XXH3 and not FNV-1a:
//   - The file is megabytes (the editor's 3 faces: 2.3 MB of fonts, 3.1 MB of pixels).
//   - Byte-wise FNV-1a cost 4.0 ms of the 5.9 ms warm start where XXH3 costs 0.2 ms.
//   - See Core/Hash.h: bytes read at run time use HashBytes64.
//
// Fields are written as the little-endian host stores them (every supported target is little endian).
//
// Layout:
//   - header: magic, format version, content key, atlas size, metrics, glyph / kerning counts (56 bytes).
//   - pixels: RGBA8, width x height x 4 bytes.
//   - glyphs: GlyphRecord x glyph count.
//   - kerning: KerningPair x kerning count.
//   - footer: core::HashBytes64 (XXH3, 64 bit) of everything before it (8 bytes).
//
// Content key:
//   - It is core::HashBytes64 over the font file's bytes and every FontSettings value that changes the pixels or the tables.
//   - ATLAS_GENERATOR_REVISION is added, bumped when the generator's output changes.
//   - So a changed font or setting never reads a stale file.
//
// Checks on load:
//   - A file is used only when its footer, magic, version and key match and its tables are consistent.
//   - Consistent means glyph cells inside the atlas, code points and kerning pairs sorted.
//   - Anything else is baked again and the file replaced.
//
// Saving:
//   - It writes `<file>.tmp` and renames it (platform::WriteFileAtomically), so a crash leaves the old file or the new one.
//
// Host-free: no SDL; the caller names the directory (the editor uses SDL_GetPrefPath, tests use their own temporary folder).

#pragma once

#include <span>
#include <string>
#include <vector>

#include "Core/Allocator.h"
#include "Core/BasicTypes.h"
#include "UI/MSDFText.h"

namespace ui
{
	inline constexpr u32 ATLAS_CACHE_MAGIC = 0x4344534du; // "MSDC" in a little-endian file
	inline constexpr u32 ATLAS_CACHE_FORMAT_VERSION = 1;
	// Bump when BuildMSDFAtlas gives different pixels or tables for the same font and settings (it is part of the content key).
	inline constexpr u32 ATLAS_GENERATOR_REVISION = 1;
	// Version of ThirdParty/msdfgen as major * 100 + minor (1.13, Docs/THIRD_PARTY_NOTICES.md): an upgrade changes the fields,
	// so it changes the content key. Bump it with the library; the vendored copy has no version macro. The FreeType version
	// comes from its header.
	inline constexpr u32 ATLAS_MSDFGEN_VERSION = 113;
	inline constexpr u32 ATLAS_CACHE_HEADER_BYTES = 56;
	inline constexpr u32 ATLAS_CACHE_FOOTER_BYTES = sizeof(u64);

	// Largest cache file LoadMSDFAtlasCache reads (a bigger one is treated as damaged and the atlas is baked):
	// the biggest supported atlas (8192 x 8192 RGBA8), up to every Unicode code point as a 32-byte glyph record
	// (0x110000), up to 2^20 12-byte kerning pairs, plus header and footer.
	inline constexpr u64 MAX_SUPPORTED_ATLAS_SIDE = 8192;
	inline constexpr u64 MAX_CACHED_GLYPHS = 0x110000;
	inline constexpr u64 MAX_CACHED_KERNING_PAIRS = u64{ 1 } << 20;
	inline constexpr u64 MAX_MSDF_ATLAS_CACHE_BYTES = ATLAS_CACHE_HEADER_BYTES +
		MAX_SUPPORTED_ATLAS_SIDE * MAX_SUPPORTED_ATLAS_SIDE * 4 + MAX_CACHED_GLYPHS * 32 + MAX_CACHED_KERNING_PAIRS * 12 +
		ATLAS_CACHE_FOOTER_BYTES;

	// XXH3 64 of the font bytes, used as the seed of a second one over the generator revision and the atlas settings.
	u64 MakeMSDFAtlasCacheKey(const void* fontData, size_t fontSize, const FontSettings& settings);

	// `directory` (with or without a trailing separator) + `msdf_atlas_<slot>.bin`; empty when the directory is null or empty.
	// The caller creates a missing directory (SaveMSDFAtlasCache fails when it does not exist).
	std::string MakeMSDFAtlasCachePath(const char* directory, u32 slot);

	// The bytes of the cache file for `atlas` (its pixels, glyphs and kerning), tagged with `key`.
	std::vector<u8> EncodeMSDFAtlasCache(const MSDFAtlas& atlas, u64 key);

	// Rebuilds `atlas` (lookup tables included) from a file's bytes. False, with `atlas` untouched, when the file is cut, damaged,
	// of another format version or key, or its tables are inconsistent.
	bool DecodeMSDFAtlasCache(std::span<const u8> file, u64 key, MSDFAtlas& atlas);

	// Read + decode the file at `path`; false when it is missing or not usable.
	bool LoadMSDFAtlasCache(const std::string& path, u64 key, MSDFAtlas& atlas);

	// Encode + atomic write; false when the path is empty or the write failed (the cache then lives for this run only).
	bool SaveMSDFAtlasCache(const std::string& path, u64 key, const MSDFAtlas& atlas);

	// BuildMSDFAtlas through the cache file of `slot` in `cacheDirectory`: loads it when it matches this font and these settings,
	// otherwise bakes (jobs, allocator as BuildMSDFAtlas) and writes the file. A null or empty directory bakes without a file.
	// `isFromCache` (optional) tells which happened. Returns false exactly when BuildMSDFAtlas would.
	bool BuildMSDFAtlasCached
	(
		const void* fontData,
		size_t fontSize,
		const FontSettings& settings,
		jobs::JobSystem* jobs,
		MSDFAtlas& atlas,
		core::Allocator allocator,
		const char* cacheDirectory,
		u32 slot,
		bool* isFromCache = nullptr
	);
} // namespace ui
