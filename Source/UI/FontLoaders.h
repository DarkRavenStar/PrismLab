// Source/UI/FontLoaders.h
// Private to engine::ui_text: what a font loader hands to the atlas builder (MSDFAtlas.cpp).
//
// Loaders (two fill the same plain data):
//   - LoadFontWithFreeType (FreeTypeFont.cpp) is the default.
//   - LoadFontWithStb (MSDFAtlas.cpp) is the small alternative kept beside it.
//
// Data:
//   - Both give outlines in em units (1 = the font size, y up), advances and boxes.
//
// Kerning:
//   - Pair kerning is read afterwards by ReadKerningWithStb for both.
//   - FreeType cannot read the GPOS table (that is HarfBuzz's job).
//   - stb_truetype reads the legacy 'kern' table and GPOS pair adjustments.

#pragma once

#include <cstddef>
#include <vector>

#include "msdfgen.h"

#include "Core/Allocator.h"
#include "Core/BasicTypes.h"
#include "UI/MSDFText.h"

namespace ui
{
	// One glyph on its way into the atlas: its outline, its box in em and its place in the cell list.
	struct GlyphWork
	{
		// code point and advance are set by the loader, the atlas cell by the builder
		GlyphRecord m_Record;
		msdfgen::Shape m_Shape;
		f32 m_BoxLeftEm = 0.0f;
		f32 m_BoxBottomEm = 0.0f;
		f32 m_BoxWidthEm = 0.0f;
		f32 m_BoxHeightEm = 0.0f;
		bool m_HasOutline = false;
	};

	struct LoadedFont
	{
		std::vector<GlyphWork> m_Works; // in code point order, only glyphs the font has
		std::vector<KerningPair> m_Kerning; // sorted by (left, right); filled by ReadKerningWithStb
		f32 m_AscentEm = 0.0f;
		f32 m_DescentEm = 0.0f; // negative
		f32 m_LineGapEm = 0.0f;
	};

	// Both ranges include their endpoints; an extra range starting at zero is disabled.
	bool CodepointInRanges(u32 codepoint, const FontSettings& settings);

	// Kerning pairs for the glyphs already in `font` (stb_truetype: the 'kern' table and GPOS pair adjustments); em units.
	// stb_truetype allocates through `allocator` (STBTT_malloc with stbtt_fontinfo::userdata; core::LibraryAllocator). It runs on the calling
	// thread; the allocator needs no thread safety.
	void ReadKerningWithStb(const void* fontData, core::Allocator allocator, LoadedFont& font);

	// stb_truetype (public domain, ThirdParty/stb_truetype): TrueType and basic CFF outlines.
	// Its memory comes from `allocator`, like ReadKerningWithStb.
	bool LoadFontWithStb
	(
		const void* fontData,
		size_t fontSize,
		const FontSettings& settings,
		core::Allocator allocator,
		LoadedFont& font
	);

	// FreeType (FTL, ThirdParty/freetype): TrueType and CFF outlines. The library object is created with `allocator` as its memory
	// (FT_New_Library with an FT_Memory that calls core::AllocateUnsized and friends) and released before the call returns. FreeType
	// objects are not thread-safe, so this runs on the calling thread.
	bool LoadFontWithFreeType
	(
		const void* fontData,
		size_t fontSize,
		const FontSettings& settings,
		core::Allocator allocator,
		LoadedFont& font
	);
} // namespace ui
