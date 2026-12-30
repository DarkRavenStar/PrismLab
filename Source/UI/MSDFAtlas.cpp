// Source/UI/MSDFAtlas.cpp
// MSDF glyph atlas generation: a font loader reads the outlines and metrics (FreeType by default, FreeTypeFont.cpp; stb_truetype
// stays beside it as the small alternative, FontSettings::m_OutlineBackend), msdfgen (ThirdParty/msdfgen, MIT) turns each outline
// into a three-channel distance field, PackRects places the glyph cells, jobs::ParallelFor fills them in parallel.
//
// Units: outlines are converted to em (1 = the font size) with y up before msdfgen sees them. A glyph cell is the outline's
// bounding box plus a margin of ceil(range / 2) texels on every side, so the field fades out inside the cell.
// Cells are separated by the same margin of zero texels (0 = far outside in every channel) so a shadow or outline sampled a
// little beyond a cell reads "outside", never a neighbouring glyph.

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <utility>

// stb_truetype allocates through STBTT_malloc / STBTT_free with the pointer stored in stbtt_fontinfo::userdata, which the loaders below
// point at a core::LibraryAllocator (Core/LibraryAllocators.h), so the memory comes from the allocator the caller passed.
#include "Core/LibraryAllocators.h"
#define STB_TRUETYPE_IMPLEMENTATION
#define STBTT_STATIC
#define STBTT_malloc(size, user) core::CallbackMalloc(user, size)
#define STBTT_free(memory, user) core::CallbackFree(user, memory)
#include "msdfgen.h"
#include "stb_truetype.h"

#include "FontLoaders.h"

#include "Jobs/JobSystem.h"
#include "UI/GlyphPacking.h"
#include "UI/MSDFText.h"

namespace
{

	constexpr f32 PI = 3.14159265358979f;
	constexpr f32 DEGREES_TO_RADIANS = PI / 180.0f;
	constexpr u32 MAX_CODEPOINT = 0x10ffffu;
	constexpr u8 OPAQUE_ALPHA = 255;
	// zero rows between the fonts of a packed sheet, so linear filtering at a cell's edge never reads the next font
	constexpr u32 PACKED_SLICE_GAP_TEXELS = 2;
	constexpr f32 BYTE_MAX = 255.0f;
	constexpr f32 MIN_PIXELS_PER_EM = 4.0f;
	// msdfgen README: the range must be at least 2 pixels for anti-aliasing
	constexpr f32 MIN_FIELD_RANGE = 2.0f;
	// glyph rectangles are 16-bit (PackRect, GlyphRecord)
	constexpr u32 MAXIMUM_ATLAS_SIDE = 0xffffu;

	// Settings the builder can work with: sizes that are numbers and fit the atlas, ranges of code points that
	// exist, and an atlas whose texels the 16-bit glyph rectangles can name.
	bool AreSettingsUsable(const ui::FontSettings& settings)
	{
		const bool isPixelsPerEmFinite = std::isfinite(settings.m_PixelsPerEm);
		const bool isFieldRangeFinite = std::isfinite(settings.m_FieldRangePixels);

		if (settings.m_MaxAtlasSize > MAXIMUM_ATLAS_SIDE || !isPixelsPerEmFinite || !isFieldRangeFinite)
		{
			return false;
		}

		return settings.m_PixelsPerEm >= MIN_PIXELS_PER_EM &&
			settings.m_FieldRangePixels >= MIN_FIELD_RANGE &&
			settings.m_FieldRangePixels <= static_cast<f32>(settings.m_MaxAtlasSize) &&
			settings.m_LastCodepoint >= settings.m_FirstCodepoint &&
			settings.m_LastCodepoint <= MAX_CODEPOINT &&
			settings.m_ExtraLastCodepoint <= MAX_CODEPOINT;
	}

	msdfgen::Point2 ToPoint(f32 x, f32 y, f32 emScale)
	{
		return msdfgen::Point2(static_cast<double>(x) * emScale, static_cast<double>(y) * emScale);
	}

	// Adds the edge a glyph outline vertex ends, from `current` to `target`, to `contour`.
	void AddOutlineEdge
	(
		msdfgen::Contour& contour,
		const stbtt_vertex& vertex,
		const msdfgen::Point2& current,
		const msdfgen::Point2& target,
		f32 emScale
	)
	{
		switch (vertex.type)
		{
			case STBTT_vline:
				if (!(target == current))
				{
					contour.addEdge(msdfgen::EdgeHolder(current, target));
				}

				break;
			case STBTT_vcurve:
				contour.addEdge(msdfgen::EdgeHolder(current, ToPoint(vertex.cx, vertex.cy, emScale), target));
				break;
			case STBTT_vcubic:
				contour.addEdge(msdfgen::EdgeHolder
				(
					current,
					ToPoint(vertex.cx, vertex.cy, emScale),
					ToPoint(vertex.cx1, vertex.cy1, emScale),
					target
				));

				break;
			default: break;
		}
	}

	// Copies a glyph outline (lines, quadratic and cubic curves) into an msdfgen shape in em units.
	void BuildShape(const stbtt_vertex* vertices, int vertexCount, f32 emScale, msdfgen::Shape& shape)
	{
		msdfgen::Contour* contour = nullptr;
		msdfgen::Point2 current;

		for (int i = 0; i < vertexCount; ++i)
		{
			const stbtt_vertex& v = vertices[i];
			const msdfgen::Point2 target = ToPoint(v.x, v.y, emScale);

			if (v.type == STBTT_vmove)
			{
				contour = &shape.addContour();
			}
			else if (contour != nullptr)
			{
				AddOutlineEdge(*contour, v, current, target, emScale);
			}

			current = target;
		}
	}

	u8 FieldToByte(float value)
	{
		return static_cast<u8>(std::lround(std::clamp(value, 0.0f, 1.0f) * BYTE_MAX));
	}

	// Generates the field of one glyph and writes it into its cell (row 0 of the atlas is the top, msdfgen's row 0 is the bottom).
	void GenerateGlyphField
	(
		ui::GlyphWork& work,
		const ui::FontSettings& settings,
		f32 marginTexels,
		u32 atlasWidth,
		std::vector<u8>& pixels
	)
	{
		const ui::GlyphRecord& record = work.m_Record;
		msdfgen::Shape& shape = work.m_Shape;
		shape.normalize();
		msdfgen::edgeColoringSimple(shape, static_cast<double>(settings.m_CornerAngleDegrees) * DEGREES_TO_RADIANS);

		msdfgen::Bitmap<float, 3> field(record.m_AtlasWidth, record.m_AtlasHeight);
		const f64 scale = settings.m_PixelsPerEm;
		const f64 offsetEm = marginTexels / scale;
		msdfgen::MSDFGeneratorConfig config;
		msdfgen::generateMSDF
		(
			field,
			shape,
			msdfgen::Projection
			(
				msdfgen::Vector2(scale, scale),
				msdfgen::Vector2(-work.m_BoxLeftEm + offsetEm, -work.m_BoxBottomEm + offsetEm)
			),
			msdfgen::Range(static_cast<double>(settings.m_FieldRangePixels) / scale),
			config
		);

		for (u32 y = 0; y < record.m_AtlasHeight; ++y)
		{
			const u32 atlasRow = record.m_AtlasY + (record.m_AtlasHeight - 1 - y);

			for (u32 x = 0; x < record.m_AtlasWidth; ++x)
			{
				const float* source = field(static_cast<int>(x), static_cast<int>(y));
				u8* target = &pixels[(static_cast<size_t>(atlasRow) * atlasWidth + record.m_AtlasX + x) * 4];
				target[0] = FieldToByte(source[0]);
				target[1] = FieldToByte(source[1]);
				target[2] = FieldToByte(source[2]);
				target[3] = OPAQUE_ALPHA;
			}
		}
	}

	// The atlas's glyph and kerning tables from the loaded font, and the layout's lookup tables over them.
	void FinishAtlasTables
	(
		const std::vector<ui::GlyphWork>& works,
		std::vector<ui::KerningPair>&& kerning,
		ui::MSDFAtlas& atlas
	)
	{
		atlas.m_Glyphs.reserve(works.size());

		for (const ui::GlyphWork& work : works)
		{
			atlas.m_Glyphs.push_back(work.m_Record);
		}

		atlas.m_Kerning = std::move(kerning);
		ui::BuildGlyphLookup(atlas);
	}

	// Sizes every outlined glyph's cell: the outline's box plus the field margin on every side.
	bool SizeGlyphCells(std::vector<ui::GlyphWork>& works, const ui::FontSettings& settings, f32 marginTexels)
	{
		for (ui::GlyphWork& work : works)
		{
			if (!work.m_HasOutline)
			{
				continue;
			}

			const f32 cellWidth = std::ceil(work.m_BoxWidthEm * settings.m_PixelsPerEm) + 2.0f * marginTexels;
			const f32 cellHeight = std::ceil(work.m_BoxHeightEm * settings.m_PixelsPerEm) + 2.0f * marginTexels;
			const f32 largestCell = static_cast<f32>(settings.m_MaxAtlasSize);

			if (!(cellWidth <= largestCell && cellHeight <= largestCell))
			{
				return false; // checked before the casts: a larger cell would be cut to 16 bits
			}

			work.m_Record.m_AtlasWidth = static_cast<u16>(cellWidth);
			work.m_Record.m_AtlasHeight = static_cast<u16>(cellHeight);
		}

		return true;
	}

	// Packs the cells (the atlas grows until they fit), sizes the atlas and clears its pixels.
	bool PackGlyphCells
	(
		const std::vector<ui::GlyphWork>& works,
		const ui::FontSettings& settings,
		f32 marginTexels,
		std::vector<ui::PackRect>& rects,
		ui::MSDFAtlas& atlas
	)
	{
		rects.resize(works.size());

		for (size_t i = 0; i < works.size(); ++i)
		{
			rects[i].m_Width = works[i].m_Record.m_AtlasWidth;
			rects[i].m_Height = works[i].m_Record.m_AtlasHeight;
		}

		u32 atlasWidth = 0;
		u32 atlasHeight = 0;

		if (!ui::PackRectsGrowing
		(
			rects.data(),
			static_cast<u32>(rects.size()),
			static_cast<u32>(marginTexels),
			settings.m_MaxAtlasSize,
			atlasWidth,
			atlasHeight
		))
		{
			return false;
		}

		atlas.m_Width = atlasWidth;
		atlas.m_Height = atlasHeight;
		atlas.m_Pixels.assign(static_cast<size_t>(atlasWidth) * atlasHeight * 4, 0);

		// Empty texels: black, alpha 255 (an unwritten texel means "far outside").
		for (size_t i = 3; i < atlas.m_Pixels.size(); i += 4)
		{
			atlas.m_Pixels[i] = OPAQUE_ALPHA;
		}

		return true;
	}

	// Writes each glyph's atlas position and its em-space quad.
	void PlaceGlyphRecords
	(
		std::vector<ui::GlyphWork>& works,
		const std::vector<ui::PackRect>& rects,
		const ui::FontSettings& settings,
		f32 marginTexels
	)
	{
		for (size_t i = 0; i < works.size(); ++i)
		{
			ui::GlyphRecord& record = works[i].m_Record;
			record.m_AtlasX = rects[i].x;
			record.m_AtlasY = rects[i].y;

			if (works[i].m_HasOutline)
			{
				const f32 inverseScale = 1.0f / settings.m_PixelsPerEm;
				record.m_LeftEm = works[i].m_BoxLeftEm - marginTexels * inverseScale;
				record.m_BottomEm = works[i].m_BoxBottomEm - marginTexels * inverseScale;
				record.m_RightEm = record.m_LeftEm + static_cast<f32>(record.m_AtlasWidth) * inverseScale;
				record.m_TopEm = record.m_BottomEm + static_cast<f32>(record.m_AtlasHeight) * inverseScale;
			}
		}
	}

	// The distance fields: one job per glyph, each writes only its own cell.
	void GenerateAtlasFields
	(
		jobs::JobSystem* jobs,
		std::vector<ui::GlyphWork>& works,
		const ui::FontSettings& settings,
		f32 marginTexels,
		ui::MSDFAtlas& atlas
	)
	{
		const u32 glyphCount = static_cast<u32>(works.size());
		const u32 atlasWidth = atlas.m_Width;
		auto generateRange = [&](u32 begin, u32 end, u32 chunk)
		{
			MARK_UNUSED(chunk);

			for (u32 i = begin; i < end; ++i)
			{
				if (works[i].m_HasOutline)
				{
					GenerateGlyphField(works[i], settings, marginTexels, atlasWidth, atlas.m_Pixels);
				}
			}
		};

		jobs::ParallelFor(jobs, "ui.msdf_atlas", glyphCount, 1, generateRange);
	}

	// Appends the kerning of the glyph `left` with every glyph of the atlas as its right neighbour.
	void AppendKerningOfLeft
	(
		const stbtt_fontinfo& font,
		const std::vector<int>& glyphIndices,
		size_t left,
		f32 emScale,
		ui::LoadedFont& loaded
	)
	{
		for (size_t right = 0; right < loaded.m_Works.size(); ++right)
		{
			const int kern = stbtt_GetGlyphKernAdvance(&font, glyphIndices[left], glyphIndices[right]);

			if (kern != 0)
			{
				loaded.m_Kerning.push_back
				(
					{
						.m_LeftCodepoint = loaded.m_Works[left].m_Record.m_Codepoint,
						.m_RightCodepoint = loaded.m_Works[right].m_Record.m_Codepoint,
						.m_AdvanceEm = static_cast<f32>(kern) * emScale,
					}
				);
			}
		}
	}
} // namespace

namespace ui
{
	bool CodepointInRanges(u32 codepoint, const ui::FontSettings& settings)
	{
		const bool inFirst = codepoint >= settings.m_FirstCodepoint && codepoint <= settings.m_LastCodepoint;
		const bool inExtra = settings.m_ExtraFirstCodepoint != 0 &&
			codepoint >= settings.m_ExtraFirstCodepoint &&
			codepoint <= settings.m_ExtraLastCodepoint;

		return inFirst || inExtra;
	}

	// Kerning of every pair of the atlas glyphs through stb_truetype, whichever backend made the outlines.
	// Cost: glyphCount squared lookups. The default ranges (ASCII and Latin-1 supplement) are 191 glyphs, about 36,000
	// lookups at start-up; ranges of thousands of code points would make this quadratic, and the cache (MSDFAtlasCache.h)
	// skips it on a warm start. The font bytes are read by stb_truetype, which has no bounds checks: bundled or trusted
	// fonts only.
	void ReadKerningWithStb(const void* fontData, core::Allocator allocator, LoadedFont& loaded)
	{
		const u8* bytes = static_cast<const u8*>(fontData);
		core::LibraryAllocator adaptor{ .m_Allocator = allocator };
		stbtt_fontinfo font;
		font.userdata = &adaptor; // stbtt_InitFont keeps it
		const int fontOffset = stbtt_GetFontOffsetForIndex(bytes, 0);

		if (fontOffset < 0)
		{
			return;
		}

		const bool isInitialized = stbtt_InitFont(&font, bytes, fontOffset) != 0;

		if (!isInitialized)
		{
			return;
		}

		const f32 emScale = stbtt_ScaleForMappingEmToPixels(&font, 1.0f);
		std::vector<int> glyphIndices;

		for (const ui::GlyphWork& work : loaded.m_Works)
		{
			glyphIndices.push_back(stbtt_FindGlyphIndex(&font, static_cast<int>(work.m_Record.m_Codepoint)));
		}

		for (size_t left = 0; left < loaded.m_Works.size(); ++left)
		{
			AppendKerningOfLeft(font, glyphIndices, left, emScale, loaded);
		}
	}

	bool LoadFontWithStb
	(
		const void* fontData,
		size_t fontSize,
		const ui::FontSettings& settings,
		core::Allocator allocator,
		LoadedFont& loaded
	)
	{
		MARK_UNUSED(fontSize);
		const u8* bytes = static_cast<const u8*>(fontData);
		core::LibraryAllocator adaptor{ .m_Allocator = allocator };
		stbtt_fontinfo font;
		font.userdata = &adaptor; // stbtt_InitFont keeps it
		const int fontOffset = stbtt_GetFontOffsetForIndex(bytes, 0);

		if (fontOffset < 0)
		{
			return false;
		}

		const bool isInitialized = stbtt_InitFont(&font, bytes, fontOffset) != 0;

		if (!isInitialized)
		{
			return false;
		}

		const f32 emScale = stbtt_ScaleForMappingEmToPixels(&font, 1.0f);
		int ascent = 0;
		int descent = 0;
		int lineGap = 0;
		stbtt_GetFontVMetrics(&font, &ascent, &descent, &lineGap);
		loaded.m_AscentEm = static_cast<f32>(ascent) * emScale;
		loaded.m_DescentEm = static_cast<f32>(descent) * emScale;
		loaded.m_LineGapEm = static_cast<f32>(lineGap) * emScale;

		// Outlines and metrics (serial: stb_truetype allocates), in code point order.
		const u32 rangeBegin = settings.m_ExtraFirstCodepoint != 0
			? std::min(settings.m_FirstCodepoint, settings.m_ExtraFirstCodepoint)
			: settings.m_FirstCodepoint; // the extra range may lie below the first one
		const u32 rangeEnd = std::max(settings.m_LastCodepoint, settings.m_ExtraLastCodepoint);

		for (u32 codepoint = rangeBegin; codepoint <= rangeEnd; ++codepoint)
		{
			if (!CodepointInRanges(codepoint, settings))
			{
				continue;
			}

			const int glyph = stbtt_FindGlyphIndex(&font, static_cast<int>(codepoint));

			if (glyph == 0)
			{
				continue; // not in the font
			}

			ui::GlyphWork& work = loaded.m_Works.emplace_back();
			int advance = 0;
			int leftBearing = 0;
			stbtt_GetGlyphHMetrics(&font, glyph, &advance, &leftBearing);
			work.m_Record.m_Codepoint = codepoint;
			work.m_Record.m_AdvanceEm = static_cast<f32>(advance) * emScale;
			int x0 = 0;
			int y0 = 0;
			int x1 = 0;
			int y1 = 0;
			stbtt_vertex* vertices = nullptr;
			const int vertexCount = stbtt_GetGlyphShape(&font, glyph, &vertices);
			const bool hasBox = stbtt_GetGlyphBox(&font, glyph, &x0, &y0, &x1, &y1) != 0;

			if (vertexCount > 0 && hasBox && x1 > x0 && y1 > y0)
			{
				BuildShape(vertices, vertexCount, emScale, work.m_Shape);
				work.m_HasOutline = !work.m_Shape.contours.empty();
			}

			if (vertices != nullptr)
			{
				stbtt_FreeShape(&font, vertices);
			}

			if (work.m_HasOutline)
			{
				work.m_BoxLeftEm = static_cast<f32>(x0) * emScale;
				work.m_BoxBottomEm = static_cast<f32>(y0) * emScale;
				work.m_BoxWidthEm = static_cast<f32>(x1 - x0) * emScale;
				work.m_BoxHeightEm = static_cast<f32>(y1 - y0) * emScale;
			}
		}

		return true;
	}

	bool BuildMSDFAtlas
	(
		const void* fontData,
		size_t fontSize,
		const ui::FontSettings& settings,
		jobs::JobSystem* jobs,
		ui::MSDFAtlas& atlas,
		core::Allocator allocator
	)
	{
		atlas = ui::MSDFAtlas{};

		const bool areSettingsUsable = AreSettingsUsable(settings);

		if (fontData == nullptr || fontSize == 0 || !areSettingsUsable)
		{
			return false;
		}

		LoadedFont loaded;
		const bool isLoaded = settings.m_OutlineBackend == GlyphOutlineBackend::FREETYPE
			? LoadFontWithFreeType(fontData, fontSize, settings, allocator, loaded)
			: LoadFontWithStb(fontData, fontSize, settings, allocator, loaded);

		const bool hasGlyphWorks = !loaded.m_Works.empty();

		if (!isLoaded || !hasGlyphWorks)
		{
			return false;
		}

		ReadKerningWithStb(fontData, allocator, loaded);
		atlas.m_PixelsPerEm = settings.m_PixelsPerEm;
		atlas.m_FieldRangePixels = settings.m_FieldRangePixels;
		atlas.m_AscentEm = loaded.m_AscentEm;
		atlas.m_DescentEm = loaded.m_DescentEm;
		atlas.m_LineGapEm = loaded.m_LineGapEm;

		const f32 marginTexels = std::ceil(settings.m_FieldRangePixels * 0.5f);
		std::vector<ui::GlyphWork>& works = loaded.m_Works;
		std::vector<PackRect> rects;

		const bool isSized = SizeGlyphCells(works, settings, marginTexels);

		if (!isSized)
		{
			return false;
		}

		const bool isPacked = PackGlyphCells(works, settings, marginTexels, rects, atlas);

		if (!isPacked)
		{
			return false;
		}

		PlaceGlyphRecords(works, rects, settings, marginTexels);
		GenerateAtlasFields(jobs, works, settings, marginTexels, atlas);
		FinishAtlasTables(works, std::move(loaded.m_Kerning), atlas);

		return true;
	}

	bool PackMSDFAtlases(ui::MSDFAtlas* const* fonts, u32 fontCount, ui::MSDFAtlas& sheet)
	{
		if (fontCount == 0 || fonts == nullptr)
		{
			return false;
		}

		u64 sheetWidth = 0;
		u64 sheetHeight = 0;

		for (u32 i = 0; i < fontCount; ++i)
		{
			const ui::MSDFAtlas& font = *fonts[i];

			const size_t pixelByteCount = font.m_Pixels.size();

			if (font.m_Width == 0 ||
				font.m_Height == 0 ||
				pixelByteCount != static_cast<size_t>(font.m_Width) * font.m_Height * 4 ||
				font.m_PixelsPerEm != fonts[0]->m_PixelsPerEm ||
				font.m_FieldRangePixels != fonts[0]->m_FieldRangePixels)
			{
				return false;
			}

			sheetWidth = std::max<u64>(sheetWidth, font.m_Width);
			sheetHeight += font.m_Height + (i > 0 ? PACKED_SLICE_GAP_TEXELS : 0);
		}

		if (sheetWidth > MAX_PACKED_SHEET_SIDE || sheetHeight > MAX_PACKED_SHEET_SIDE)
		{
			return false;
		}

		sheet = ui::MSDFAtlas{};
		sheet.m_Width = static_cast<u32>(sheetWidth);
		sheet.m_Height = static_cast<u32>(sheetHeight);
		sheet.m_PixelsPerEm = fonts[0]->m_PixelsPerEm;
		sheet.m_FieldRangePixels = fonts[0]->m_FieldRangePixels;
		sheet.m_AscentEm = fonts[0]->m_AscentEm;
		sheet.m_DescentEm = fonts[0]->m_DescentEm;
		sheet.m_LineGapEm = fonts[0]->m_LineGapEm;
		// 0 = far outside in every channel, the value the cells' margins and gaps already hold; A = 255 like the fonts' own atlases
		sheet.m_Pixels.assign(static_cast<size_t>(sheet.m_Width) * sheet.m_Height * 4, 0);

		for (size_t i = 3; i < sheet.m_Pixels.size(); i += 4)
		{
			sheet.m_Pixels[i] = OPAQUE_ALPHA;
		}

		u32 rowOffset = 0;

		for (u32 i = 0; i < fontCount; ++i)
		{
			ui::MSDFAtlas& font = *fonts[i];
			const size_t sourceRowBytes = static_cast<size_t>(font.m_Width) * 4;

			for (u32 row = 0; row < font.m_Height; ++row)
			{
				std::memcpy
				(
					&sheet.m_Pixels[(static_cast<size_t>(rowOffset) + row) * sheet.m_Width * 4],
					&font.m_Pixels[static_cast<size_t>(row) * sourceRowBytes],
					sourceRowBytes
				);
			}

			for (ui::GlyphRecord& glyph : font.m_Glyphs)
			{
				glyph.m_AtlasY = static_cast<u16>(glyph.m_AtlasY + rowOffset);
			}

			rowOffset += font.m_Height + PACKED_SLICE_GAP_TEXELS;
			font.m_Width = sheet.m_Width;
			font.m_Height = sheet.m_Height;
			std::vector<u8>().swap(font.m_Pixels); // the sheet owns the pixels now
		}

		return true;
	}
} // namespace ui
