// Source/UI/Tests/MSDFAtlasTests.cpp
// The MSDF glyph atlas and the text shader's C++ twin: atlas content (inside / outside of a stem, glyph cells), identical result
// with and without a job system, layout, style limits, and sharpness of the rendered edges from 0.25x to 8x.
// The tests load the font named by ENGINE_UI_TEST_FONT; without one they print a message and the run reports a skip
// (exit code 77), and they fail when the named file cannot be read.

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <limits>
#include <string>
#include <vector>

#include "doctest/doctest.h"

#include "Core/Hash.h"
#include "Core/TrackingAllocator.h"
#include "Jobs/JobSystem.h"
#include "Platform/FileRead.h"
#include "Platform/FileWrite.h"
#include "Test/TestSkip.h"
#include "UI/MSDFAtlasCache.h"
#include "UI/MSDFText.h"

namespace
{
	constexpr f32 UI_FONT_SIZE = 16.0f; // world size of node text at zoom 1
	constexpr u32 IMAGE_SIZE = 256;
	constexpr u32 WORKER_COUNT = 3;

	enum class FontRead : u8
	{
		NOT_CONFIGURED,
		UNREADABLE,
		LOADED,
	};

	// The whole file at `path`; "" means that no font is configured.
	FontRead ReadFontFile(const char* path, std::vector<u8>& bytes)
	{
		if (path[0] == '\0')
		{
			return FontRead::NOT_CONFIGURED;
		}

		std::FILE* file = std::fopen(path, "rb");

		if (file == nullptr)
		{
			return FontRead::UNREADABLE;
		}

		std::fseek(file, 0, SEEK_END);
		const long size = std::ftell(file);
		std::fseek(file, 0, SEEK_SET);
		bytes.resize(size > 0 ? static_cast<size_t>(size) : 0);
		const size_t read = std::fread(bytes.data(), 1, bytes.size(), file);
		std::fclose(file);

		return !bytes.empty() && read == bytes.size() ? FontRead::LOADED : FontRead::UNREADABLE;
	}

	// False when no font is configured: the test then has nothing to do. A configured font that cannot be read fails
	// the test.
	bool LoadFont(std::vector<u8>& bytes)
	{
#ifdef ENGINE_UI_TEST_FONT
		const char* path = ENGINE_UI_TEST_FONT;
#else
		const char* path = "";
#endif
		const FontRead result = ReadFontFile(path, bytes);

		if (result == FontRead::NOT_CONFIGURED)
		{
			std::printf("skipped: ENGINE_UI_TEST_FONT is not set\n");
			engine::test::MarkTestSkipped();

			return false;
		}

		REQUIRE_MESSAGE(result == FontRead::LOADED, "the configured font cannot be read: ", path);

		return true;
	}

	f32 MedianOfTexel(const ui::MSDFAtlas& atlas, u32 x, u32 y)
	{
		const u8* texel = &atlas.m_Pixels[(static_cast<size_t>(y) * atlas.m_Width + x) * 4];
		const f32 r = texel[0] / 255.0f;
		const f32 g = texel[1] / 255.0f;
		const f32 b = texel[2] / 255.0f;

		return std::fmax(std::fmin(r, g), std::fmin(std::fmax(r, g), b));
	}

	// Renders `text` at `pixelsPerEm` into a transparent IMAGE_SIZE image; the alpha channel is the coverage.
	std::vector<u8> Render(
		const ui::MSDFAtlas& atlas,
		const char* text,
		f32 pixelsPerEm,
		f32 x,
		f32 baseline,
		const ui::TextStyle& style
	)
	{
		std::vector<ui::TextVertex> vertices;
		ui::AppendTextQuads
		(
			atlas,
			text,
			pixelsPerEm,
			x,
			baseline,
			0xffffffffu,
			ui::StyleReachEm(ui::ClampTextStyle(atlas, style)),
			vertices
		);

		std::vector<u8> image(static_cast<size_t>(IMAGE_SIZE) * IMAGE_SIZE * 4, 0);
		ui::RasterizeTextQuads(atlas, style, vertices, IMAGE_SIZE, IMAGE_SIZE, image.data());

		return image;
	}

	u8 AlphaAt(const std::vector<u8>& image, u32 x, u32 y)
	{
		return image[(static_cast<size_t>(y) * IMAGE_SIZE + x) * 4 + 3];
	}
} // namespace

TEST_CASE("MSDFTestFontThatCannotBeReadIsNotASkip")
{
	std::vector<u8> bytes;
	CHECK(ReadFontFile("", bytes) == FontRead::NOT_CONFIGURED);
	CHECK(ReadFontFile("there-is-no-such-font.ttf", bytes) == FontRead::UNREADABLE);
}

TEST_CASE("MSDFAtlasHoldsInsideAndOutsideOfAStem")
{
	std::vector<u8> font;

	if (!LoadFont(font))
	{
		return;
	}

	ui::MSDFAtlas atlas;
	CHECK(ui::BuildMSDFAtlas(font.data(), font.size(), ui::FontSettings{}, nullptr, atlas, core::HeapAllocator()));

	const ui::GlyphRecord* capitalI = ui::FindGlyph(atlas, 'I');
	REQUIRE(capitalI != nullptr);
	CHECK((capitalI->m_AtlasWidth > 0 && capitalI->m_AtlasHeight > 0));
	// The middle of the cell is on the stem (inside: above 0.5); the corners of the cell are in the margin (outside: below 0.5).
	const u32 centreX = capitalI->m_AtlasX + capitalI->m_AtlasWidth / 2;
	const u32 centreY = capitalI->m_AtlasY + capitalI->m_AtlasHeight / 2;
	CHECK(MedianOfTexel(atlas, centreX, centreY) > 0.5f);
	CHECK(MedianOfTexel(atlas, capitalI->m_AtlasX, capitalI->m_AtlasY) < 0.5f);
	CHECK
	(
		MedianOfTexel
		(
			atlas,
			capitalI->m_AtlasX + capitalI->m_AtlasWidth - 1u,
			capitalI->m_AtlasY + capitalI->m_AtlasHeight - 1u
		) < 0.5f
	);
}

TEST_CASE("MSDFAtlasGlyphCellsAreInsideAndSeparate")
{
	std::vector<u8> font;

	if (!LoadFont(font))
	{
		return;
	}

	ui::MSDFAtlas atlas;
	CHECK(ui::BuildMSDFAtlas(font.data(), font.size(), ui::FontSettings{}, nullptr, atlas, core::HeapAllocator()));

	CHECK(atlas.m_Glyphs.size() >= 95);
	CHECK(atlas.m_Pixels.size() == static_cast<size_t>(atlas.m_Width) * atlas.m_Height * 4);
	const ui::GlyphRecord* space = ui::FindGlyph(atlas, ' ');
	REQUIRE(space != nullptr);
	CHECK((space->m_AtlasWidth == 0 && space->m_AdvanceEm > 0.0f));

	for (size_t i = 0; i < atlas.m_Glyphs.size(); ++i)
	{
		const ui::GlyphRecord& a = atlas.m_Glyphs[i];
		CHECK
		(
			(static_cast<u32>(a.m_AtlasX + a.m_AtlasWidth) <= atlas.m_Width &&
			 static_cast<u32>(a.m_AtlasY + a.m_AtlasHeight) <= atlas.m_Height)
		);

		CHECK((i == 0 || atlas.m_Glyphs[i - 1].m_Codepoint < a.m_Codepoint));

		for (size_t j = i + 1; j < atlas.m_Glyphs.size(); ++j)
		{
			const ui::GlyphRecord& b = atlas.m_Glyphs[j];

			if (a.m_AtlasWidth == 0 || b.m_AtlasWidth == 0)
			{
				continue;
			}

			const bool overlap = a.m_AtlasX < b.m_AtlasX + b.m_AtlasWidth && b.m_AtlasX < a.m_AtlasX + a.m_AtlasWidth &&
				a.m_AtlasY < b.m_AtlasY + b.m_AtlasHeight && b.m_AtlasY < a.m_AtlasY + a.m_AtlasHeight;
			CHECK(!overlap);
		}
	}
}

TEST_CASE("MSDFAtlasIsTheSameWithAndWithoutJobs")
{
	std::vector<u8> font;

	if (!LoadFont(font))
	{
		return;
	}

	ui::MSDFAtlas serial;
	ui::MSDFAtlas parallel;
	jobs::JobSystem jobSystem(WORKER_COUNT);
	CHECK(ui::BuildMSDFAtlas(font.data(), font.size(), ui::FontSettings{}, nullptr, serial, core::HeapAllocator()));

	CHECK(ui::BuildMSDFAtlas(font.data(), font.size(), ui::FontSettings{}, &jobSystem, parallel, core::HeapAllocator()));

	CHECK((serial.m_Width == parallel.m_Width && serial.m_Height == parallel.m_Height));
	CHECK(serial.m_Pixels == parallel.m_Pixels);
}

TEST_CASE("MSDFAtlasRejectsBadInput")
{
	std::vector<u8> font;

	if (!LoadFont(font))
	{
		return;
	}

	ui::MSDFAtlas atlas;
	const u8 garbage[16] = {};
	CHECK(!ui::BuildMSDFAtlas(garbage, sizeof garbage, ui::FontSettings{}, nullptr, atlas, core::HeapAllocator()));

	CHECK(!ui::BuildMSDFAtlas(nullptr, 0, ui::FontSettings{}, nullptr, atlas, core::HeapAllocator()));

	ui::FontSettings tooLarge;
	tooLarge.m_PixelsPerEm = 256.0f;
	tooLarge.m_MaxAtlasSize = 256;
	CHECK(!ui::BuildMSDFAtlas(font.data(), font.size(), tooLarge, nullptr, atlas, core::HeapAllocator()));

	ui::FontSettings emptyRange;
	emptyRange.m_FirstCodepoint = 100;
	emptyRange.m_LastCodepoint = 50;
	CHECK(!ui::BuildMSDFAtlas(font.data(), font.size(), emptyRange, nullptr, atlas, core::HeapAllocator()));
}

// Sizes that are no numbers, or that the 16-bit glyph rectangles cannot hold, are refused before any cell is sized.
TEST_CASE("MSDFAtlasRejectsSizesItCannotHold")
{
	std::vector<u8> font;

	if (!LoadFont(font))
	{
		return;
	}

	const f32 notANumber = std::numeric_limits<f32>::quiet_NaN();
	const f32 infinity = std::numeric_limits<f32>::infinity();
	const auto isBuilt = [&](const ui::FontSettings& settings)
	{
		ui::MSDFAtlas atlas;

		return ui::BuildMSDFAtlas(font.data(), font.size(), settings, nullptr, atlas, core::HeapAllocator());
	};

	CHECK(!isBuilt({ .m_PixelsPerEm = notANumber }));
	CHECK(!isBuilt({ .m_PixelsPerEm = infinity }));
	CHECK(!isBuilt({ .m_PixelsPerEm = 1.0e9f }));
	CHECK(!isBuilt({ .m_FieldRangePixels = notANumber }));
	CHECK(!isBuilt({ .m_FieldRangePixels = infinity }));
	CHECK(!isBuilt({ .m_FieldRangePixels = 1.0e9f }));
	CHECK(!isBuilt({ .m_MaxAtlasSize = 1u << 20 }));
}

// The extra range may lie below the first one.
TEST_CASE("MSDFAtlasHoldsBothRangesInAnyOrder")
{
	std::vector<u8> font;

	if (!LoadFont(font))
	{
		return;
	}

	for (const ui::GlyphOutlineBackend backend : { ui::GlyphOutlineBackend::FREETYPE, ui::GlyphOutlineBackend::STB_TRUETYPE })
	{
		const ui::FontSettings settings
		{
			.m_OutlineBackend = backend,
			.m_FirstCodepoint = 'A',
			.m_LastCodepoint = 'B',
			.m_ExtraFirstCodepoint = '0',
			.m_ExtraLastCodepoint = '1',
		};

		ui::MSDFAtlas atlas;
		REQUIRE(ui::BuildMSDFAtlas(font.data(), font.size(), settings, nullptr, atlas, core::HeapAllocator()));

		CHECK(atlas.m_Glyphs.size() == 4);
		CHECK(ui::FindGlyph(atlas, '0') != nullptr);
		CHECK(ui::FindGlyph(atlas, 'B') != nullptr);
	}
}

TEST_CASE("MSDFTextLayoutMeasuresAndAppendsQuads")
{
	std::vector<u8> font;

	if (!LoadFont(font))
	{
		return;
	}

	ui::MSDFAtlas atlas;
	CHECK(ui::BuildMSDFAtlas(font.data(), font.size(), ui::FontSettings{}, nullptr, atlas, core::HeapAllocator()));

	const f32 widthA = ui::MeasureTextWidth(atlas, "A", 10.0f);
	CHECK(std::fabs(widthA - ui::FindGlyph(atlas, 'A')->m_AdvanceEm * 10.0f) < 1.0e-4f);
	CHECK(ui::MeasureTextWidth(atlas, "AA", 10.0f) > widthA);
	CHECK(ui::MeasureTextWidth(atlas, "", 10.0f) == 0.0f);
	std::vector<ui::TextVertex> vertices;
	const u32 quads = ui::AppendTextQuads(atlas, "A B", 20.0f, 5.0f, 40.0f, 0xff0000ffu, 0.0f, vertices);

	CHECK(quads == 2); // the space draws nothing
	CHECK(vertices.size() == 2 * ui::VERTICES_PER_GLYPH);
	CHECK((vertices[0].x < vertices[1].x && vertices[0].y < vertices[3].y));
	// Characters outside the atlas fall back to '?'.
	vertices.clear();
	CHECK(ui::AppendTextQuads(atlas, "\xe2\x82\xac", 20.0f, 0.0f, 20.0f, 0xffffffffu, 0.0f, vertices) == 1);

	const char* text = "\xc3\xa9z";
	CHECK((ui::DecodeUTF8(text) == 0xe9u && *text == 'z'));
	const char* broken = "\xff";
	CHECK((ui::DecodeUTF8(broken) == 0xfffdu && *broken == '\0'));
}

TEST_CASE("DecodeUtf8RefusesSequencesThatNameNoCharacter")
{
	const char* const refused[] =
	{
		"\xc0\x80", // an overlong zero
		"\xc1\xbf", // overlong, two bytes
		"\xe0\x9f\xbf", // overlong, three bytes
		"\xf0\x8f\xbf\xbf", // overlong, four bytes
		"\xed\xa0\x80", // the first surrogate
		"\xed\xbf\xbf", // the last surrogate
		"\xf4\x90\x80\x80", // one past the last code point
	};

	for (const char* sequence : refused)
	{
		const char* text = sequence;
		CHECK(ui::DecodeUTF8(text) == 0xfffdu);
		CHECK(*text == '\0'); // the whole sequence is one replacement character
	}

	// The neighbours of the refused ranges are characters.
	const char* smallest = "\xc2\x80\xe0\xa0\x80\xf0\x90\x80\x80\xed\x9f\xbf\xee\x80\x80\xf4\x8f\xbf\xbf";
	CHECK(ui::DecodeUTF8(smallest) == 0x80u);
	CHECK(ui::DecodeUTF8(smallest) == 0x800u);
	CHECK(ui::DecodeUTF8(smallest) == 0x10000u);
	CHECK(ui::DecodeUTF8(smallest) == 0xd7ffu);
	CHECK(ui::DecodeUTF8(smallest) == 0xe000u);
	CHECK(ui::DecodeUTF8(smallest) == 0x10ffffu);
	CHECK(*smallest == '\0');
}

TEST_CASE("MSDFTextStaysSharpFromQuarterToEightTimesZoom")
{
	std::vector<u8> font;

	if (!LoadFont(font))
	{
		return;
	}

	ui::MSDFAtlas atlas;
	jobs::JobSystem jobSystem(WORKER_COUNT);
	CHECK(ui::BuildMSDFAtlas(font.data(), font.size(), ui::FontSettings{}, &jobSystem, atlas, core::HeapAllocator()));

	const ui::GlyphRecord* capitalI = ui::FindGlyph(atlas, 'I');
	REQUIRE(capitalI != nullptr);
	const f32 zooms[] = { 0.25f, 0.5f, 1.0f, 2.0f, 4.0f, 8.0f };

	for (f32 zoom : zooms)
	{
		const f32 pixelsPerEm = UI_FONT_SIZE * zoom;
		const f32 baseline = IMAGE_SIZE * 0.75f;
		const std::vector<u8> image = Render(atlas, "I", pixelsPerEm, IMAGE_SIZE * 0.4f, baseline, ui::TextStyle{});

		// A row through the middle of the capital I crosses the stem: two edges. Each edge may be softened over at most 2 pixels
		// (one pixel of anti-aliasing plus the sub-pixel position), so at most 4 partially covered pixels in the row.
		const u32 row = static_cast<u32>(baseline - 0.35f * pixelsPerEm);
		u32 partial = 0;
		u32 solid = 0;
		f32 coverage = 0.0f;

		for (u32 x = 0; x < IMAGE_SIZE; ++x)
		{
			const u8 alpha = AlphaAt(image, x, row);
			partial += (alpha > 12 && alpha < 243) ? 1u : 0u;
			solid += alpha >= 243 ? 1u : 0u;
			coverage += alpha / 255.0f;
		}

		CHECK_MESSAGE(partial <= 4, "edge is soft");

		if (pixelsPerEm >= 48.0f) // the stem is about 0.09 em wide: at least 4 pixels
		{
			CHECK_MESSAGE(solid >= 1, "stem has a solid core");
		}
		// The coverage sum of the row is the stem width in pixels: positive and not wider than the glyph box.
		const f32 glyphWidth = (capitalI->m_RightEm - capitalI->m_LeftEm) * pixelsPerEm;
		CHECK((coverage > 0.05f * pixelsPerEm && coverage < glyphWidth));
	}
}

TEST_CASE("MSDFTextOutlineAndShadowAddCoverage")
{
	std::vector<u8> font;

	if (!LoadFont(font))
	{
		return;
	}

	ui::MSDFAtlas atlas;
	CHECK(ui::BuildMSDFAtlas(font.data(), font.size(), ui::FontSettings{}, nullptr, atlas, core::HeapAllocator()));

	const f32 pixelsPerEm = 96.0f;
	const f32 baseline = 160.0f;
	const ui::TextStyle plain;
	ui::TextStyle outlined;
	outlined.m_OutlineWidth = 0.05f;
	ui::TextStyle shadowed;
	shadowed.m_ShadowOffsetX = 0.06f;
	shadowed.m_ShadowOffsetY = 0.06f;
	shadowed.m_ShadowSoftness = 0.01f;
	const std::vector<u8> plainImage = Render(atlas, "I", pixelsPerEm, 100.0f, baseline, plain);
	const std::vector<u8> outlinedImage = Render(atlas, "I", pixelsPerEm, 100.0f, baseline, outlined);

	const std::vector<u8> shadowedImage = Render(atlas, "I", pixelsPerEm, 100.0f, baseline, shadowed);

	const u32 row = static_cast<u32>(baseline - 0.35f * pixelsPerEm);
	u32 stemLeft = 0;

	for (u32 x = 0; x < IMAGE_SIZE; ++x)
	{
		if (AlphaAt(plainImage, x, row) > 128)
		{
			stemLeft = x;
			break;
		}
	}

	REQUIRE(stemLeft > 6);
	// Just left of the stem: empty without effects, the outline colour with an outline.
	CHECK(AlphaAt(plainImage, stemLeft - 2, row) == 0);
	CHECK(AlphaAt(outlinedImage, stemLeft - 2, row) > 200);
	// Just right of the stem, a little lower: only the shadow reaches there.
	u32 stemRight = stemLeft;

	while (AlphaAt(plainImage, stemRight, row) > 128)
	{
		++stemRight;
	}

	CHECK(AlphaAt(plainImage, stemRight + 2, row + 3) == 0);
	CHECK(AlphaAt(shadowedImage, stemRight + 2, row + 3) > 20);
}

TEST_CASE("MSDFTextStyleIsLimitedToTheFieldMargin")
{
	std::vector<u8> font;

	if (!LoadFont(font))
	{
		return;
	}

	ui::MSDFAtlas atlas;
	CHECK(ui::BuildMSDFAtlas(font.data(), font.size(), ui::FontSettings{}, nullptr, atlas, core::HeapAllocator()));

	ui::TextStyle wild;
	wild.m_Weight = 5.0f;
	wild.m_OutlineWidth = 5.0f;
	wild.m_ShadowOffsetX = -9.0f;
	wild.m_ShadowOffsetY = 9.0f;
	wild.m_ShadowSoftness = 3.0f;
	const ui::TextStyle clamped = ui::ClampTextStyle(atlas, wild);
	const f32 limit = ui::MaxStyleReachEm(atlas);
	CHECK(limit > 0.0f);
	CHECK(ui::StyleReachEm(clamped) <= limit + 1.0e-5f);
	// direction is kept
	CHECK((clamped.m_ShadowOffsetX <= 0.0f && clamped.m_ShadowOffsetY >= 0.0f));

	const ui::TextUniforms uniforms = ui::BuildTextUniforms(atlas, wild);
	CHECK((uniforms.m_EmToField > 0.0f && uniforms.m_AtlasWidth == static_cast<f32>(atlas.m_Width)));

	CHECK(ui::ScreenPixelRange(uniforms, 1.0f, 1.0f) == ui::MIN_SCREEN_PIXEL_RANGE);
	CHECK(ui::ScreenPixelRange(uniforms, 1.0e-4f, 1.0e-4f) > ui::MIN_SCREEN_PIXEL_RANGE);
}

// ---- FreeType and stb_truetype as outline sources: the same font gives the same atlas within font-unit rounding.
TEST_CASE("FreeTypeAndStbGiveTheSameAtlas")
{
	std::vector<u8> font;

	if (!LoadFont(font))
	{
		return;
	}

	ui::FontSettings freeTypeSettings;
	freeTypeSettings.m_OutlineBackend = ui::GlyphOutlineBackend::FREETYPE;
	ui::FontSettings stbSettings;
	stbSettings.m_OutlineBackend = ui::GlyphOutlineBackend::STB_TRUETYPE;
	ui::MSDFAtlas freeType;
	ui::MSDFAtlas stb;
	REQUIRE(ui::BuildMSDFAtlas(font.data(), font.size(), freeTypeSettings, nullptr, freeType, core::HeapAllocator()));

	REQUIRE(ui::BuildMSDFAtlas(font.data(), font.size(), stbSettings, nullptr, stb, core::HeapAllocator()));

	REQUIRE(freeType.m_Glyphs.size() == stb.m_Glyphs.size());
	CHECK((std::fabs(freeType.m_AscentEm - stb.m_AscentEm) < 1e-4f &&
		std::fabs(freeType.m_DescentEm - stb.m_DescentEm) < 1e-4f)
	);

	CHECK(std::fabs(freeType.m_LineGapEm - stb.m_LineGapEm) < 1e-4f);
	u32 largestCellDifference = 0;
	f32 largestAdvanceDifference = 0.0f;

	for (size_t i = 0; i < freeType.m_Glyphs.size(); ++i)
	{
		const ui::GlyphRecord& a = freeType.m_Glyphs[i];
		const ui::GlyphRecord& b = stb.m_Glyphs[i];
		CHECK(a.m_Codepoint == b.m_Codepoint);
		largestAdvanceDifference = std::fmax(largestAdvanceDifference, std::fabs(a.m_AdvanceEm - b.m_AdvanceEm));

		const u32 widthDifference =
			a.m_AtlasWidth > b.m_AtlasWidth
			? a.m_AtlasWidth - b.m_AtlasWidth
			: b.m_AtlasWidth - a.m_AtlasWidth;
		const u32 heightDifference =
			a.m_AtlasHeight > b.m_AtlasHeight
			? a.m_AtlasHeight - b.m_AtlasHeight
			: b.m_AtlasHeight - a.m_AtlasHeight;
		largestCellDifference = std::max(largestCellDifference, std::max(widthDifference, heightDifference));
	}

	CHECK(largestAdvanceDifference < 1e-4f); // advances are integers in font units for both
	// boxes differ by at most a font unit, which can move a cell by one texel
	CHECK(largestCellDifference <= 1);

	// kerning (kern and GPOS pairs) is read by stb_truetype for both
	CHECK((freeType.m_Kerning.size() == stb.m_Kerning.size() && !freeType.m_Kerning.empty()));
	std::printf
	(
		"FreeType vs stb_truetype: %zu glyphs, largest cell difference %u texel, largest advance difference %.6f em, %zu kerning pairs\n",
		freeType.m_Glyphs.size(),
		largestCellDifference,
		largestAdvanceDifference,
		freeType.m_Kerning.size()
	);

	// The rendered text agrees: the mean difference of the coverage of one line is well under one grey level of 255.
	const ui::TextStyle style;
	const std::vector<u8> imageFreeType = Render(freeType, "Hamburgefonstiv 0123", 32.0f, 8.0f, 100.0f, style);

	const std::vector<u8> imageStb = Render(stb, "Hamburgefonstiv 0123", 32.0f, 8.0f, 100.0f, style);

	f64 sum = 0.0;

	for (u32 y = 0; y < IMAGE_SIZE; ++y)
	{
		for (u32 x = 0; x < IMAGE_SIZE; ++x)
		{
			sum += std::fabs(static_cast<f64>(AlphaAt(imageFreeType, x, y)) - static_cast<f64>(AlphaAt(imageStb, x, y)));
		}
	}

	const f64 meanDifference = sum / (static_cast<f64>(IMAGE_SIZE) * IMAGE_SIZE);
	std::printf("rendered line, mean coverage difference %.4f of 255\n", meanDifference);
	CHECK(meanDifference < 1.0);
}

TEST_CASE("FreeTypeReadsTheFontThroughThePassedAllocator")
{
	std::vector<u8> font;

	if (!LoadFont(font))
	{
		return;
	}

	core::AllocationTracker tracker{ .m_Parent = core::HeapAllocator(), .m_GuardSize = 16 };
	ui::MSDFAtlas atlas;
	REQUIRE(ui::BuildMSDFAtlas(font.data(), font.size(), ui::FontSettings{}, nullptr, atlas, core::TrackingAllocator(tracker)));

	const core::AllocationStats stats = core::GetAllocationStats(tracker);
	// the library, the face and every glyph load went through our allocator
	CHECK(stats.m_AllocationCount >= 100);

	CHECK(stats.m_LiveCount == 0); // and all of it was freed before the call returned
	CHECK(core::CheckGuards(tracker) == 0);
	std::printf
	(
		"FreeType through the tracking allocator: %llu allocations, peak %llu bytes\n",
		static_cast<unsigned long long>(stats.m_AllocationCount),
		static_cast<unsigned long long>(stats.m_PeakBytes)
	);
}

TEST_CASE("FreeTypeRejectsGarbageAndTruncatedFonts")
{
	std::vector<u8> font;

	if (!LoadFont(font))
	{
		return;
	}

	ui::MSDFAtlas atlas;
	const u8 garbage[64] = { 1, 2, 3 };
	CHECK(!ui::BuildMSDFAtlas(garbage, sizeof garbage, ui::FontSettings{}, nullptr, atlas, core::HeapAllocator()));

	// A font cut in half either fails to open or loses glyphs; it must not crash or leak.
	core::AllocationTracker tracker{ .m_Parent = core::HeapAllocator() };
	ui::BuildMSDFAtlas(font.data(), font.size() / 2, ui::FontSettings{}, nullptr, atlas, core::TrackingAllocator(tracker));

	CHECK(core::GetAllocationStats(tracker).m_LiveCount == 0);
}

namespace
{
	// past the direct table (256 entries) so both paths are compared
	constexpr u32 LATIN_1_END = 300;
	// a smaller second atlas, still the same pixel size and field range
	constexpr u32 SECOND_FONT_LAST_CODEPOINT = 100;
	constexpr f32 PIXELS_PER_EM_FOR_WIDTH = 16.0f;

	// The reference: a binary search over the sorted glyph table.
	const ui::GlyphRecord* FindGlyphBySearch(const ui::MSDFAtlas& atlas, u32 codepoint)
	{
		const auto it = std::lower_bound
		(
			atlas.m_Glyphs.begin(),
			atlas.m_Glyphs.end(),
			codepoint,
			[](const ui::GlyphRecord& glyph, u32 value)
			{
				return glyph.m_Codepoint < value;
			}
		);

		return it != atlas.m_Glyphs.end() && it->m_Codepoint == codepoint ? &*it : nullptr;
	}
} // namespace

TEST_CASE("DirectGlyphTableAndKerningHashGiveTheSameAnswersAsTheBinarySearch")
{
	std::vector<u8> font;

	if (!LoadFont(font))
	{
		return;
	}

	ui::MSDFAtlas atlas;
	REQUIRE(ui::BuildMSDFAtlas(font.data(), font.size(), ui::FontSettings{}, nullptr, atlas, core::HeapAllocator()));

	// built by BuildMSDFAtlas: 256 direct entries for code points below 256
	CHECK(atlas.m_LookupGlyphCount == atlas.m_Glyphs.size());
	CHECK(atlas.m_LookupKerningCount == atlas.m_Kerning.size());

	for (u32 codepoint = 0; codepoint < LATIN_1_END; ++codepoint)
	{
		CHECK(ui::FindGlyph(atlas, codepoint) == FindGlyphBySearch(atlas, codepoint));
	}

	// every kerning pair is in the hash with its value: the widths of strings made of all pairs agree with the table
	const std::string text = "AVATAR To Wa. Yo, T/A fi 1/4";
	const f32 withLookup = ui::MeasureTextWidth(atlas, text.c_str(), PIXELS_PER_EM_FOR_WIDTH);
	ui::MSDFAtlas stale = atlas;
	// as an atlas filled by hand: the layout falls back to the binary searches
	stale.m_LookupGlyphCount = 0;
	stale.m_LookupKerningCount = 0;
	CHECK(ui::MeasureTextWidth(stale, text.c_str(), PIXELS_PER_EM_FOR_WIDTH) == withLookup);

	for (const ui::KerningPair& pair : atlas.m_Kerning)
	{
		const std::string pairText =
			std::string(1, static_cast<char>(pair.m_LeftCodepoint)) +
			static_cast<char>(pair.m_RightCodepoint);

		if (pair.m_LeftCodepoint < ui::DIRECT_GLYPH_TABLE_SIZE && pair.m_RightCodepoint < ui::DIRECT_GLYPH_TABLE_SIZE &&
			pair.m_LeftCodepoint < 128 && pair.m_RightCodepoint < 128)
		{
			CHECK
			(
				ui::MeasureTextWidth(atlas, pairText.c_str(), 1.0f) ==
				doctest::Approx(ui::MeasureTextWidth(stale, pairText.c_str(), 1.0f))
			);
		}
	}
}

TEST_CASE("FindGlyphSeesAGlyphWhoseCodepointChangedInPlace")
{
	ui::MSDFAtlas atlas;
	atlas.m_Glyphs.resize(2);
	atlas.m_Glyphs[0].m_Codepoint = 'A';
	atlas.m_Glyphs[1].m_Codepoint = 'B';
	ui::BuildGlyphLookup(atlas);
	REQUIRE(ui::FindGlyph(atlas, 'B') == &atlas.m_Glyphs[1]);
	CHECK(ui::FindGlyph(atlas, 'C') == nullptr);

	// the size stays the same, so the lookup counts still match: the stale table must not hide the new glyph or return the old one
	atlas.m_Glyphs[1].m_Codepoint = 'C';
	CHECK(ui::FindGlyph(atlas, 'C') == &atlas.m_Glyphs[1]);
	CHECK(ui::FindGlyph(atlas, 'B') == nullptr);
	CHECK(ui::FindGlyph(atlas, 'A') == &atlas.m_Glyphs[0]);
}

TEST_CASE("RasterizeTextQuadsToleratesAnEmptyAtlasAndNonFiniteQuads")
{
	constexpr u32 SIZE = 8;
	constexpr f32 NOT_A_NUMBER = std::numeric_limits<f32>::quiet_NaN();
	constexpr f32 FAR_AWAY = 1.0e30f;
	const auto makeQuad = [](f32 left, f32 top, f32 right, f32 bottom)
	{
		std::vector<ui::TextVertex> quad(ui::VERTICES_PER_GLYPH);
		quad[0] =
		{
			.x = left,
			.y = top,
			.m_U = 0.0f,
			.m_V = 0.0f,
			.m_Color = 0xffffffffu,
		};

		quad[1] =
		{
			.x = right,
			.y = top,
			.m_U = 1.0f,
			.m_V = 0.0f,
			.m_Color = 0xffffffffu,
		};

		quad[2] =
		{
			.x = right,
			.y = bottom,
			.m_U = 1.0f,
			.m_V = 1.0f,
			.m_Color = 0xffffffffu,
		};

		quad[3] =
		{
			.x = left,
			.y = bottom,
			.m_U = 0.0f,
			.m_V = 1.0f,
			.m_Color = 0xffffffffu,
		};

		return quad;
	};

	const auto isBlank = [](const std::vector<u8>& image)
	{
		return std::all_of
		(
			image.begin(),
			image.end(),
			[](u8 byte) { return byte == 0; }
		);
	};

	// no pixels at all: the clamp of the sampler would be undefined; nothing is drawn
	ui::MSDFAtlas empty;
	std::vector<u8> image(static_cast<size_t>(SIZE) * SIZE * 4, 0);
	ui::RasterizeTextQuads(empty, ui::TextStyle{}, makeQuad(1.0f, 1.0f, 6.0f, 6.0f), SIZE, SIZE, image.data());
	CHECK(isBlank(image));

	// one white texel: a quad on the target draws, a quad with a NaN or a far-off corner draws nothing and does not overflow
	ui::MSDFAtlas white;
	white.m_Width = 1;
	white.m_Height = 1;
	white.m_Pixels = { 255, 255, 255, 255 };
	ui::RasterizeTextQuads(white, ui::TextStyle{}, makeQuad(1.0f, 1.0f, 6.0f, 6.0f), SIZE, SIZE, image.data());
	CHECK_FALSE(isBlank(image));

	std::fill(image.begin(), image.end(), u8(0));
	ui::RasterizeTextQuads(white, ui::TextStyle{}, makeQuad(NOT_A_NUMBER, 1.0f, 6.0f, 6.0f), SIZE, SIZE, image.data());
	ui::RasterizeTextQuads(white, ui::TextStyle{}, makeQuad(1.0f, 1.0f, 6.0f, NOT_A_NUMBER), SIZE, SIZE, image.data());
	const std::vector<ui::TextVertex> farQuad = makeQuad(FAR_AWAY, FAR_AWAY, FAR_AWAY * 2.0f, FAR_AWAY * 2.0f);
	const std::vector<ui::TextVertex> farNegativeQuad = makeQuad(-FAR_AWAY * 2.0f, -FAR_AWAY * 2.0f, -FAR_AWAY, -FAR_AWAY);
	ui::RasterizeTextQuads(white, ui::TextStyle{}, farQuad, SIZE, SIZE, image.data());
	ui::RasterizeTextQuads(white, ui::TextStyle{}, farNegativeQuad, SIZE, SIZE, image.data());
	CHECK(isBlank(image));

	// a NaN texture coordinate has no pixel range: the quad is skipped
	std::vector<ui::TextVertex> nanCoordinateQuad = makeQuad(1.0f, 1.0f, 6.0f, 6.0f);
	nanCoordinateQuad[0].m_U = NOT_A_NUMBER;
	ui::RasterizeTextQuads(white, ui::TextStyle{}, nanCoordinateQuad, SIZE, SIZE, image.data());
	CHECK(isBlank(image));

	// a claimed size whose byte count wraps in 64 bits (2^31 x 2^31 texels, no pixels) reads as empty, and a
	// bold style on an empty atlas has no pixel range to divide by
	ui::MSDFAtlas huge;
	huge.m_Width = 0x80000000u;
	huge.m_Height = 0x80000000u;
	ui::RasterizeTextQuads(huge, ui::TextStyle{}, makeQuad(1.0f, 1.0f, 6.0f, 6.0f), SIZE, SIZE, image.data());
	ui::RasterizeTextQuads
	(
		empty,
		ui::TextStyle{ .m_Weight = 0.1f },
		makeQuad(1.0f, 1.0f, 6.0f, 6.0f),
		SIZE,
		SIZE,
		image.data()
	);

	CHECK(isBlank(image));
}

TEST_CASE("PackedAtlasesShareOneSheetWhoseCellsAreTheFontsOwnPixels")
{
	std::vector<u8> font;

	if (!LoadFont(font))
	{
		return;
	}

	ui::FontSettings small;
	small.m_LastCodepoint = SECOND_FONT_LAST_CODEPOINT;
	small.m_ExtraFirstCodepoint = 0;
	small.m_ExtraLastCodepoint = 0;
	ui::MSDFAtlas first;
	ui::MSDFAtlas second;
	REQUIRE(ui::BuildMSDFAtlas(font.data(), font.size(), ui::FontSettings{}, nullptr, first, core::HeapAllocator()));

	REQUIRE(ui::BuildMSDFAtlas(font.data(), font.size(), small, nullptr, second, core::HeapAllocator()));

	const ui::MSDFAtlas firstBefore = first;
	const ui::MSDFAtlas secondBefore = second;

	ui::MSDFAtlas* fonts[] = { &first, &second };
	ui::MSDFAtlas sheet;
	REQUIRE(ui::PackMSDFAtlases(fonts, 2, sheet));
	CHECK(sheet.m_Pixels.size() == static_cast<size_t>(sheet.m_Width) * sheet.m_Height * 4);
	CHECK(sheet.m_Width >= std::max(firstBefore.m_Width, secondBefore.m_Width));
	CHECK(sheet.m_Height >= firstBefore.m_Height + secondBefore.m_Height);
	CHECK((first.m_Width == sheet.m_Width && first.m_Height == sheet.m_Height));
	CHECK((second.m_Width == sheet.m_Width && second.m_Height == sheet.m_Height));
	CHECK((first.m_Pixels.empty() && second.m_Pixels.empty())); // the sheet owns the pixels

	// every glyph cell of each font, read at its new place in the sheet, is the pixels it had in its own atlas
	const ui::MSDFAtlas* befores[] = { &firstBefore, &secondBefore };
	u32 comparedCells = 0;

	for (u32 fontIndex = 0; fontIndex < 2; ++fontIndex)
	{
		const ui::MSDFAtlas& before = *befores[fontIndex];
		const ui::MSDFAtlas& after = *fonts[fontIndex];
		REQUIRE(before.m_Glyphs.size() == after.m_Glyphs.size());

		for (size_t i = 0; i < before.m_Glyphs.size(); ++i)
		{
			const ui::GlyphRecord& was = before.m_Glyphs[i];
			const ui::GlyphRecord& now = after.m_Glyphs[i];
			CHECK(was.m_AtlasX == now.m_AtlasX);

			for (u32 row = 0; row < was.m_AtlasHeight; ++row)
			{
				const u8* source =
					&before.m_Pixels[(static_cast<size_t>(was.m_AtlasY + row) * before.m_Width +
						was.m_AtlasX) * 4];
				const u8* target =
					&sheet.m_Pixels[(static_cast<size_t>(now.m_AtlasY + row) * sheet.m_Width + now.m_AtlasX) * 4];
				CHECK(std::memcmp(source, target, static_cast<size_t>(was.m_AtlasWidth) * 4) == 0);
			}

			comparedCells += was.m_AtlasWidth > 0 ? 1u : 0u;
		}
	}

	CHECK(comparedCells > 100);

	// text laid out with a font's own (shifted) glyph table and shaded from the sheet looks like the unpacked atlas alone
	std::vector<ui::TextVertex> quadsPacked;
	std::vector<ui::TextVertex> quadsAlone;
	ui::AppendTextQuads(second, "Pack", UI_FONT_SIZE, 4.0f, UI_FONT_SIZE, 0xffffffffu, 0.0f, quadsPacked);

	ui::AppendTextQuads(secondBefore, "Pack", UI_FONT_SIZE, 4.0f, UI_FONT_SIZE, 0xffffffffu, 0.0f, quadsAlone);

	std::vector<u8> imagePacked(IMAGE_SIZE * IMAGE_SIZE * 4, 0);
	std::vector<u8> imageAlone(IMAGE_SIZE * IMAGE_SIZE * 4, 0);
	ui::RasterizeTextQuads(sheet, ui::TextStyle{}, quadsPacked, IMAGE_SIZE, IMAGE_SIZE, imagePacked.data());

	ui::RasterizeTextQuads(secondBefore, ui::TextStyle{}, quadsAlone, IMAGE_SIZE, IMAGE_SIZE, imageAlone.data());

	CHECK(quadsPacked.size() == quadsAlone.size());
	CHECK(quadsPacked.size() > 0);

	// bilinear taps at a cell edge see the same neighbours in the sheet except next to a slice border, which is zero padded
	u32 differingBytes = 0;

	for (size_t i = 0; i < imagePacked.size(); ++i)
	{
		differingBytes += imagePacked[i] != imageAlone[i] ? 1u : 0u;
	}

	CHECK(differingBytes == 0);
}

TEST_CASE("PackMSDFAtlasesRefusesFontsOfDifferentFieldSettingsAndChangesNothing")
{
	std::vector<u8> font;

	if (!LoadFont(font))
	{
		return;
	}

	ui::FontSettings other;
	other.m_FieldRangePixels = ui::DEFAULT_FIELD_RANGE_PIXELS + 2.0f;
	ui::MSDFAtlas first;
	ui::MSDFAtlas second;
	REQUIRE(ui::BuildMSDFAtlas(font.data(), font.size(), ui::FontSettings{}, nullptr, first, core::HeapAllocator()));

	REQUIRE(ui::BuildMSDFAtlas(font.data(), font.size(), other, nullptr, second, core::HeapAllocator()));

	const size_t firstPixels = first.m_Pixels.size();
	ui::MSDFAtlas* fonts[] = { &first, &second };
	ui::MSDFAtlas sheet;
	CHECK_FALSE(ui::PackMSDFAtlases(fonts, 2, sheet));
	CHECK(first.m_Pixels.size() == firstPixels);
	CHECK(sheet.m_Pixels.empty());
	CHECK_FALSE(ui::PackMSDFAtlases(fonts, 0, sheet));
}

// ---------------------------------------------------------------------------------------------------- on-disk atlas cache
namespace
{
	constexpr u64 TEST_CACHE_KEY = 0x1234abcd5678ef01ull;

	// A folder of its own under the system temporary folder; removed with the object, so no test touches the user's preference folder.
	struct TemporaryFolder
	{
		std::filesystem::path m_Path;
		bool m_Created = false;

		// `name` is a prefix; the folder is made unique (time token + counter) and created with create_directory,
		// which fails on an existing one, so a folder that is not ours is never reused or deleted.
		explicit TemporaryFolder(const char* name)
		{
			static u32 counter = 0;
			const std::filesystem::path root = std::filesystem::temp_directory_path();
			const auto token = std::chrono::steady_clock::now().time_since_epoch().count();

			for (u32 attempt = 0; attempt < 100; ++attempt)
			{
				const std::filesystem::path candidate =
					root / (std::string(name) + "_" + std::to_string(token) + "_" + std::to_string(counter++));

				std::error_code error;

				if (std::filesystem::create_directory(candidate, error) && !error)
				{
					m_Path = candidate;
					m_Created = true;
					break;
				}
			}

			REQUIRE(m_Created);
		}

		~TemporaryFolder()
		{
			if (m_Created)
			{
				std::error_code ignored;
				std::filesystem::remove_all(m_Path, ignored);
			}
		}

		TemporaryFolder(const TemporaryFolder&) = delete;
		TemporaryFolder& operator=(const TemporaryFolder&) = delete;

		std::string Directory() const
		{
			return m_Path.generic_string();
		}
	};

	// A small hand-made atlas: two glyphs, two kerning pairs, a gradient for pixels.
	ui::MSDFAtlas MakeCacheTestAtlas()
	{
		ui::MSDFAtlas atlas;
		atlas.m_Width = 8;
		atlas.m_Height = 4;
		atlas.m_Pixels.resize(8u * 4u * 4u);

		for (size_t i = 0; i < atlas.m_Pixels.size(); ++i)
		{
			atlas.m_Pixels[i] = static_cast<u8>(i * 7u);
		}

		atlas.m_Glyphs =
		{
			{
				.m_Codepoint = 'A',
				.m_AdvanceEm = 0.6f,
				.m_LeftEm = -0.1f,
				.m_BottomEm = -0.1f,
				.m_RightEm = 0.5f,
				.m_TopEm = 0.8f,
				.m_AtlasX = 0,
				.m_AtlasY = 0,
				.m_AtlasWidth = 4,
				.m_AtlasHeight = 4,
			},
			{
				.m_Codepoint = 'B',
				.m_AdvanceEm = 0.5f,
				.m_LeftEm = -0.1f,
				.m_BottomEm = -0.1f,
				.m_RightEm = 0.4f,
				.m_TopEm = 0.8f,
				.m_AtlasX = 4,
				.m_AtlasY = 0,
				.m_AtlasWidth = 4,
				.m_AtlasHeight = 4,
			},
		};

		atlas.m_Kerning =
		{
			{ 'A', 'B', -0.05f },
			{ 'B', 'A', -0.02f },
		};

		atlas.m_AscentEm = 0.9f;
		atlas.m_DescentEm = -0.2f;
		atlas.m_LineGapEm = 0.1f;
		ui::BuildGlyphLookup(atlas);

		return atlas;
	}

	// Every stored field equal, bit for bit.
	void CheckSameAtlas(const ui::MSDFAtlas& a, const ui::MSDFAtlas& b)
	{
		CHECK(a.m_Width == b.m_Width);
		CHECK(a.m_Height == b.m_Height);
		CHECK(a.m_Pixels == b.m_Pixels);
		REQUIRE(a.m_Glyphs.size() == b.m_Glyphs.size());
		REQUIRE(a.m_Kerning.size() == b.m_Kerning.size());

		// an empty table's data() may be null, which memcmp must not get even with a length of 0
		if (!a.m_Glyphs.empty())
		{
			CHECK(std::memcmp(a.m_Glyphs.data(), b.m_Glyphs.data(), a.m_Glyphs.size() * sizeof(ui::GlyphRecord)) == 0);
		}

		if (!a.m_Kerning.empty())
		{
			CHECK(std::memcmp(a.m_Kerning.data(), b.m_Kerning.data(), a.m_Kerning.size() * sizeof(ui::KerningPair)) == 0);
		}

		CHECK(a.m_PixelsPerEm == b.m_PixelsPerEm);
		CHECK(a.m_FieldRangePixels == b.m_FieldRangePixels);
		CHECK(a.m_AscentEm == b.m_AscentEm);
		CHECK(a.m_DescentEm == b.m_DescentEm);
		CHECK(a.m_LineGapEm == b.m_LineGapEm);
		CHECK(a.m_LookupGlyphCount == b.m_LookupGlyphCount);
		CHECK(a.m_LookupKerningCount == b.m_LookupKerningCount);
		CHECK(std::memcmp(a.m_ByteGlyphIndex, b.m_ByteGlyphIndex, sizeof a.m_ByteGlyphIndex) == 0);
		REQUIRE(a.m_KerningTable.size() == b.m_KerningTable.size());

		// slot by slot: a KerningSlot has padding bytes, which memcmp must not compare
		for (size_t i = 0; i < a.m_KerningTable.size(); ++i)
		{
			CHECK(a.m_KerningTable[i].m_Key == b.m_KerningTable[i].m_Key);
			CHECK(a.m_KerningTable[i].m_AdvanceEm == b.m_KerningTable[i].m_AdvanceEm);
		}
	}

	// Rewrites the footer so that a file damaged on purpose still passes the integrity check: the field checks must stand on their own.
	void ResealFooter(std::vector<u8>& file)
	{
		const size_t bodySize = file.size() - ui::ATLAS_CACHE_FOOTER_BYTES;
		const u64 hash = core::HashBytes64(file.data(), bodySize);
		std::memcpy(file.data() + bodySize, &hash, sizeof hash);
	}
} // namespace

TEST_CASE("AtlasCacheFileRoundTripsABakedAtlasBitForBit")
{
	const ui::MSDFAtlas atlas = MakeCacheTestAtlas();
	const std::vector<u8> file = ui::EncodeMSDFAtlasCache(atlas, TEST_CACHE_KEY);
	ui::MSDFAtlas loaded;
	REQUIRE(ui::DecodeMSDFAtlasCache(file, TEST_CACHE_KEY, loaded));
	CheckSameAtlas(atlas, loaded);
	REQUIRE(ui::FindGlyph(loaded, 'B') != nullptr);
	CHECK(ui::FindGlyph(loaded, 'B')->m_AtlasX == 4);
}

TEST_CASE("AtlasCacheRejectsZeroFieldRange")
{
	ui::MSDFAtlas atlas = MakeCacheTestAtlas();
	atlas.m_FieldRangePixels = 0.0f;
	const std::vector<u8> file = ui::EncodeMSDFAtlasCache(atlas, TEST_CACHE_KEY);
	ui::MSDFAtlas loaded;
	CHECK_FALSE(ui::DecodeMSDFAtlasCache(file, TEST_CACHE_KEY, loaded));
	CHECK(ui::BuildTextUniforms(atlas, ui::TextStyle{}).m_EmToField == 0.0f);
}

TEST_CASE("AtlasCacheFileRoundTripsWithAnEmptyKerningTable")
{
	ui::MSDFAtlas atlas = MakeCacheTestAtlas();
	atlas.m_Kerning.clear();
	atlas.m_Kerning.shrink_to_fit();
	ui::BuildGlyphLookup(atlas);
	const std::vector<u8> file = ui::EncodeMSDFAtlasCache(atlas, TEST_CACHE_KEY);
	ui::MSDFAtlas loaded;
	REQUIRE(ui::DecodeMSDFAtlasCache(file, TEST_CACHE_KEY, loaded));
	CHECK(loaded.m_Kerning.empty());
	CheckSameAtlas(atlas, loaded);

	// no glyphs either
	atlas.m_Glyphs.clear();
	atlas.m_Glyphs.shrink_to_fit();
	ui::BuildGlyphLookup(atlas);
	REQUIRE(ui::DecodeMSDFAtlasCache(ui::EncodeMSDFAtlasCache(atlas, TEST_CACHE_KEY), TEST_CACHE_KEY, loaded));

	CHECK(loaded.m_Glyphs.empty());
}

TEST_CASE("AtlasCacheFileIsRefusedWhenCutDamagedOrOfAnotherVersionKeyOrLayout")
{
	const ui::MSDFAtlas atlas = MakeCacheTestAtlas();
	const std::vector<u8> good = ui::EncodeMSDFAtlasCache(atlas, TEST_CACHE_KEY);
	ui::MSDFAtlas sentinel = MakeCacheTestAtlas();
	sentinel.m_Width = 99; // a refused file must leave the output untouched
	ui::MSDFAtlas out = sentinel;

	SUBCASE("truncated by one byte, by the footer, to nothing")
	{
		for (const size_t cut : { size_t{ 1 }, size_t{ ui::ATLAS_CACHE_FOOTER_BYTES }, good.size() })
		{
			const std::vector<u8> shorter(good.begin(), good.end() - static_cast<std::ptrdiff_t>(cut));

			CHECK_FALSE(ui::DecodeMSDFAtlasCache(shorter, TEST_CACHE_KEY, out));
		}
	}

	SUBCASE("one flipped byte anywhere is caught by the footer")
	{
		for (const size_t at :
			 { size_t{ 0 }, size_t{ 20 }, size_t{ ui::ATLAS_CACHE_HEADER_BYTES + 5 }, good.size() - 12, good.size() - 1 })
		{
			std::vector<u8> damaged = good;
			damaged[at] ^= 0x40u;
			CHECK_FALSE(ui::DecodeMSDFAtlasCache(damaged, TEST_CACHE_KEY, out));
		}
	}

	SUBCASE("bad magic and another format version, footer valid")
	{
		std::vector<u8> badMagic = good;
		badMagic[0] ^= 0xffu;
		ResealFooter(badMagic);
		CHECK_FALSE(ui::DecodeMSDFAtlasCache(badMagic, TEST_CACHE_KEY, out));

		std::vector<u8> badVersion = good;
		badVersion[4] += 1;
		ResealFooter(badVersion);
		CHECK_FALSE(ui::DecodeMSDFAtlasCache(badVersion, TEST_CACHE_KEY, out));
	}

	SUBCASE("another key")
	{
		CHECK_FALSE(ui::DecodeMSDFAtlasCache(good, TEST_CACHE_KEY + 1, out));
	}

	SUBCASE("counts that do not fit the file size, footer valid")
	{
		std::vector<u8> wrongCount = good;
		// glyph count, after magic 4 + version 4 + key 8 + size 8 + five floats 20
		wrongCount[44] += 1;
		ResealFooter(wrongCount);
		CHECK_FALSE(ui::DecodeMSDFAtlasCache(wrongCount, TEST_CACHE_KEY, out));
	}

	SUBCASE("a glyph cell outside the atlas, footer valid")
	{
		ui::MSDFAtlas outside = atlas;
		outside.m_Glyphs[1].m_AtlasX = 6; // 6 + 4 > width 8
		std::vector<u8> file = ui::EncodeMSDFAtlasCache(outside, TEST_CACHE_KEY);
		CHECK_FALSE(ui::DecodeMSDFAtlasCache(file, TEST_CACHE_KEY, out));
	}

	SUBCASE("glyphs out of code point order, footer valid")
	{
		ui::MSDFAtlas unsorted = atlas;
		std::swap(unsorted.m_Glyphs[0], unsorted.m_Glyphs[1]);
		CHECK_FALSE(ui::DecodeMSDFAtlasCache(ui::EncodeMSDFAtlasCache(unsorted, TEST_CACHE_KEY), TEST_CACHE_KEY, out));
	}

	// Semantic damage that the footer cannot see: the file is encoded from the damaged atlas, so its footer is valid.
	SUBCASE("kerning pairs duplicated or out of order, footer valid")
	{
		ui::MSDFAtlas duplicated = atlas;
		duplicated.m_Kerning[1] = duplicated.m_Kerning[0];
		CHECK_FALSE(ui::DecodeMSDFAtlasCache(ui::EncodeMSDFAtlasCache(duplicated, TEST_CACHE_KEY), TEST_CACHE_KEY, out));

		ui::MSDFAtlas reordered = atlas;
		std::swap(reordered.m_Kerning[0], reordered.m_Kerning[1]);
		CHECK_FALSE(ui::DecodeMSDFAtlasCache(ui::EncodeMSDFAtlasCache(reordered, TEST_CACHE_KEY), TEST_CACHE_KEY, out));
	}

	SUBCASE("a non-finite metric, glyph advance or kerning advance, footer valid")
	{
		constexpr f32 NOT_A_NUMBER = std::numeric_limits<f32>::quiet_NaN();
		ui::MSDFAtlas badMetric = atlas;
		badMetric.m_AscentEm = NOT_A_NUMBER;
		CHECK_FALSE(ui::DecodeMSDFAtlasCache(ui::EncodeMSDFAtlasCache(badMetric, TEST_CACHE_KEY), TEST_CACHE_KEY, out));

		ui::MSDFAtlas badGlyph = atlas;
		badGlyph.m_Glyphs[0].m_AdvanceEm = std::numeric_limits<f32>::infinity();
		CHECK_FALSE(ui::DecodeMSDFAtlasCache(ui::EncodeMSDFAtlasCache(badGlyph, TEST_CACHE_KEY), TEST_CACHE_KEY, out));

		ui::MSDFAtlas badKerning = atlas;
		badKerning.m_Kerning[0].m_AdvanceEm = NOT_A_NUMBER;
		CHECK_FALSE(ui::DecodeMSDFAtlasCache(ui::EncodeMSDFAtlasCache(badKerning, TEST_CACHE_KEY), TEST_CACHE_KEY, out));
	}

	SUBCASE("a glyph cell taller than the atlas, footer valid")
	{
		ui::MSDFAtlas tall = atlas;
		tall.m_Glyphs[0].m_AtlasHeight = 5; // 0 + 5 > height 4
		CHECK_FALSE(ui::DecodeMSDFAtlasCache(ui::EncodeMSDFAtlasCache(tall, TEST_CACHE_KEY), TEST_CACHE_KEY, out));
	}

	CHECK(out.m_Width == sentinel.m_Width);
	CHECK(ui::DecodeMSDFAtlasCache(good, TEST_CACHE_KEY, out)); // the intact file still loads
}

TEST_CASE("AtlasCacheChecksKerningAndCountsAcrossValidMetricsAndGlyphCells")
{
	constexpr size_t GLYPH_COUNT_OFFSET = 44;

	for (const f32 ascent : { -1.0f, 2.0f })
	{
		for (const u16 width : { u16{ 1 }, u16{ 4 } })
		{
			ui::MSDFAtlas atlas = MakeCacheTestAtlas();
			atlas.m_AscentEm = ascent;
			atlas.m_Glyphs[0].m_AtlasWidth = width;
			ui::MSDFAtlas out;
			const std::vector<u8> good = ui::EncodeMSDFAtlasCache(atlas, TEST_CACHE_KEY);
			CHECK(ui::DecodeMSDFAtlasCache(good, TEST_CACHE_KEY, out));

			ui::MSDFAtlas duplicate = atlas;
			duplicate.m_Kerning[1] = duplicate.m_Kerning[0];
			CHECK_FALSE(ui::DecodeMSDFAtlasCache(ui::EncodeMSDFAtlasCache(duplicate, TEST_CACHE_KEY), TEST_CACHE_KEY, out));

			ui::MSDFAtlas reordered = atlas;
			std::swap(reordered.m_Kerning[0], reordered.m_Kerning[1]);
			CHECK_FALSE(ui::DecodeMSDFAtlasCache(ui::EncodeMSDFAtlasCache(reordered, TEST_CACHE_KEY), TEST_CACHE_KEY, out));

			std::vector<u8> wrongCount = good;
			wrongCount[GLYPH_COUNT_OFFSET] += 1;
			ResealFooter(wrongCount);
			CHECK_FALSE(ui::DecodeMSDFAtlasCache(wrongCount, TEST_CACHE_KEY, out));
		}
	}
}

TEST_CASE("AtlasCacheFilesAreWrittenAtomicallyAndOnlyReadWhenIntact")
{
	const TemporaryFolder folder("prismlab_msdf_cache_files");
	const std::string path = ui::MakeMSDFAtlasCachePath(folder.Directory().c_str(), 2);
	CHECK(path.find("msdf_atlas_2.bin") != std::string::npos);
	CHECK(ui::MakeMSDFAtlasCachePath("", 0).empty());
	CHECK(ui::MakeMSDFAtlasCachePath(nullptr, 0).empty());

	const ui::MSDFAtlas atlas = MakeCacheTestAtlas();
	ui::MSDFAtlas loaded;
	CHECK_FALSE(ui::LoadMSDFAtlasCache(path, TEST_CACHE_KEY, loaded)); // missing file
	REQUIRE(ui::SaveMSDFAtlasCache(path, TEST_CACHE_KEY, atlas));
	CHECK_FALSE(std::filesystem::exists(path + ".tmp")); // renamed away
	REQUIRE(ui::LoadMSDFAtlasCache(path, TEST_CACHE_KEY, loaded));
	CheckSameAtlas(atlas, loaded);

	std::vector<u8> bytes;
	REQUIRE(platform::TryReadWholeFile(path.c_str(), bytes));
	bytes.resize(bytes.size() / 2);
	REQUIRE(platform::WriteFileAtomically(path.c_str(), bytes) == platform::PlatformStatus::OK);
	CHECK_FALSE(ui::LoadMSDFAtlasCache(path, TEST_CACHE_KEY, loaded)); // cut file
	CHECK_FALSE(ui::SaveMSDFAtlasCache((folder.m_Path / "missing_folder" / "a.bin").generic_string(), TEST_CACHE_KEY, atlas));

	CHECK_FALSE(ui::SaveMSDFAtlasCache("", TEST_CACHE_KEY, atlas));
}

// The cache folder is UTF-8 text (a preference folder of a user with a non-ASCII name): the size probe must not read it as the
// narrow code page of the system.
TEST_CASE("AtlasCacheLoadsFromAFolderWithANonASCIIName")
{
	const TemporaryFolder folder("prismlab_msdf_cache_unicode");
	const std::filesystem::path unicodeFolder = folder.m_Path / std::filesystem::path(u8"caf\u00e9_\u00fcber");
	std::error_code error;
	REQUIRE(std::filesystem::create_directory(unicodeFolder, error));
	const std::u8string folderText = unicodeFolder.u8string();
	const std::string path = ui::MakeMSDFAtlasCachePath(reinterpret_cast<const char*>(folderText.c_str()), 3);
	REQUIRE(!path.empty());

	const ui::MSDFAtlas atlas = MakeCacheTestAtlas();
	ui::MSDFAtlas loaded;
	REQUIRE(ui::SaveMSDFAtlasCache(path, TEST_CACHE_KEY, atlas));
	REQUIRE(ui::LoadMSDFAtlasCache(path, TEST_CACHE_KEY, loaded));
	CheckSameAtlas(atlas, loaded);
}

TEST_CASE("AtlasCacheKeyFollowsTheFontBytesAndEverySettingThatChangesTheAtlas")
{
	const std::vector<u8> font = { 1, 2, 3, 4, 5, 6, 7, 8 };
	const ui::FontSettings base;
	const u64 key = ui::MakeMSDFAtlasCacheKey(font.data(), font.size(), base);
	CHECK(key == ui::MakeMSDFAtlasCacheKey(font.data(), font.size(), base));

	std::vector<u8> otherFont = font;
	otherFont[3] ^= 1u;
	CHECK(key != ui::MakeMSDFAtlasCacheKey(otherFont.data(), otherFont.size(), base));
	CHECK(key != ui::MakeMSDFAtlasCacheKey(font.data(), font.size() - 1, base));

	ui::FontSettings changed = base;
	changed.m_PixelsPerEm += 1.0f;
	CHECK(key != ui::MakeMSDFAtlasCacheKey(font.data(), font.size(), changed));
	changed = base;
	changed.m_FieldRangePixels += 1.0f;
	CHECK(key != ui::MakeMSDFAtlasCacheKey(font.data(), font.size(), changed));
	changed = base;
	changed.m_LastCodepoint += 1;
	CHECK(key != ui::MakeMSDFAtlasCacheKey(font.data(), font.size(), changed));
	changed = base;
	changed.m_MaxAtlasSize /= 2;
	CHECK(key != ui::MakeMSDFAtlasCacheKey(font.data(), font.size(), changed));
	changed = base;
	changed.m_OutlineBackend = ui::GlyphOutlineBackend::STB_TRUETYPE;
	CHECK(key != ui::MakeMSDFAtlasCacheKey(font.data(), font.size(), changed));
}

TEST_CASE("BakedAtlasLoadsFromTheCacheBitForBitAndABadFileFallsBackToBaking")
{
	std::vector<u8> font;

	if (!LoadFont(font))
	{
		return;
	}

	const TemporaryFolder folder("prismlab_msdf_cache_bake");
	const std::string directoryText = folder.Directory();
	const char* directory = directoryText.c_str();
	const ui::FontSettings settings;
	const core::Allocator heap = core::HeapAllocator();
	ui::MSDFAtlas cold;
	ui::MSDFAtlas warm;
	bool fromCache = true;

	REQUIRE(ui::BuildMSDFAtlasCached(font.data(), font.size(), settings, nullptr, cold, heap, directory, 0, &fromCache));

	CHECK_FALSE(fromCache); // cold: baked, file written
	const std::string path = ui::MakeMSDFAtlasCachePath(directory, 0);
	REQUIRE(std::filesystem::exists(path));

	REQUIRE(ui::BuildMSDFAtlasCached(font.data(), font.size(), settings, nullptr, warm, heap, directory, 0, &fromCache));

	CHECK(fromCache); // warm: loaded
	CheckSameAtlas(cold, warm);

	// the cache gives what a plain bake gives
	ui::MSDFAtlas plain;
	REQUIRE(ui::BuildMSDFAtlas(font.data(), font.size(), settings, nullptr, plain, heap));
	CheckSameAtlas(plain, warm);

	// another font key (changed settings) does not read the old file; it bakes and replaces it
	ui::FontSettings other = settings;
	other.m_FieldRangePixels += 2.0f;
	ui::MSDFAtlas rebaked;
	REQUIRE(ui::BuildMSDFAtlasCached(font.data(), font.size(), other, nullptr, rebaked, heap, directory, 0, &fromCache));

	CHECK_FALSE(fromCache);
	CHECK(rebaked.m_FieldRangePixels == other.m_FieldRangePixels);

	// a flipped byte in the file: baked again, same result, file repaired
	std::vector<u8> bytes;
	REQUIRE(platform::TryReadWholeFile(path.c_str(), bytes));
	bytes[bytes.size() / 2] ^= 0x10u;
	REQUIRE(platform::WriteFileAtomically(path.c_str(), bytes) == platform::PlatformStatus::OK);
	ui::MSDFAtlas repaired;
	REQUIRE(ui::BuildMSDFAtlasCached(font.data(), font.size(), other, nullptr, repaired, heap, directory, 0, &fromCache));

	CHECK_FALSE(fromCache);
	CheckSameAtlas(rebaked, repaired);
	REQUIRE(ui::BuildMSDFAtlasCached(font.data(), font.size(), other, nullptr, repaired, heap, directory, 0, &fromCache));

	CHECK(fromCache);

	// no directory: bakes, writes nothing
	REQUIRE(ui::BuildMSDFAtlasCached(font.data(), font.size(), settings, nullptr, plain, heap, "", 0, &fromCache));

	CHECK_FALSE(fromCache);
}

// Prints the cold bake and the warm load of the fonts that lie beside the configured test font (the editor's three faces when the
// test font is one of ThirdParty/fonts), in ms. Only the order is checked: the numbers depend on the machine.
TEST_CASE("AtlasCacheWarmLoadIsFasterThanTheColdBake")
{
	std::vector<u8> first;

	if (!LoadFont(first))
	{
		return;
	}

	const std::filesystem::path directory = std::filesystem::path(ENGINE_UI_TEST_FONT).parent_path();

	std::vector<std::vector<u8>> fonts = { first };

	for (const char* name : { "NotoSans-Bold.ttf", "CascadiaCode.ttf" })
	{
		std::vector<u8> bytes;

		if (platform::TryReadWholeFile((directory / name).generic_string().c_str(), bytes))
		{
			fonts.push_back(std::move(bytes));
		}
	}

	const TemporaryFolder folder("prismlab_msdf_cache_timing");
	const std::string directoryText = folder.Directory();
	const ui::FontSettings settings;
	jobs::JobSystem jobSystem(WORKER_COUNT);
	std::vector<ui::MSDFAtlas> atlases(fonts.size());
	const auto bake = [&](bool expectFromCache)
	{
		const auto begin = std::chrono::steady_clock::now();

		for (u32 i = 0; i < fonts.size(); ++i)
		{
			bool fromCache = false;
			REQUIRE(ui::BuildMSDFAtlasCached
			(
				fonts[i].data(),
				fonts[i].size(),
				settings,
				&jobSystem,
				atlases[i],
				core::HeapAllocator(),
				directoryText.c_str(),
				i,
				&fromCache
			));

			CHECK(fromCache == expectFromCache);
		}

		return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - begin).count();
	};

	const double coldMs = bake(false);
	// the first read of files just written (the OS may still scan them)
	const double warmMs = bake(true);

	const double repeatMs = bake(true);
	std::printf
	(
		"MSDF atlas cache, %zu font(s), %u worker(s): cold bake %.2f ms, warm load %.2f ms (first), %.2f ms (repeated)\n",
		fonts.size(),
		WORKER_COUNT,
		coldMs,
		warmMs,
		repeatMs
	);

	CHECK(warmMs < coldMs);
}
