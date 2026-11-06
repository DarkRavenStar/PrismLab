// engine/ui/tests/MsdfAtlasTests.cpp
// The MSDF glyph atlas and the text shader's C++ twin: atlas content (inside / outside of a stem, glyph cells), identical result
// with and without a job system, layout, style limits, and sharpness of the rendered edges from 0.25x to 8x.
// The tests load the font named by ENGINE_UI_TEST_FONT; without one they print a message and pass.
#include <cmath>
#include <cstdio>
#include <cstring>
#include <vector>

#include <jobs/JobSystem.h>
#include <test/TestFramework.h>
#include <ui/MsdfText.h>

namespace
{
constexpr f32 UI_FONT_SIZE = 16.0f;  // world size of node text at zoom 1
constexpr u32 IMAGE_SIZE = 256;
constexpr u32 WORKER_COUNT = 3;

bool LoadFont(std::vector<u8>& bytes)
{
#ifdef ENGINE_UI_TEST_FONT
    const char* path = ENGINE_UI_TEST_FONT;
#else
    const char* path = "";
#endif
    if (path[0] == '\0')
    {
        std::printf("skipped: ENGINE_UI_TEST_FONT is not set\n");
        return false;
    }
    std::FILE* file = std::fopen(path, "rb");
    if (file == nullptr)
    {
        std::printf("font not found: %s\n", path);
        return false;
    }
    std::fseek(file, 0, SEEK_END);
    const long size = std::ftell(file);
    std::fseek(file, 0, SEEK_SET);
    bytes.resize(static_cast<size_t>(size));
    const size_t read = std::fread(bytes.data(), 1, bytes.size(), file);
    std::fclose(file);
    return read == bytes.size();
}

f32 MedianOfTexel(const ui::MsdfAtlas& atlas, u32 x, u32 y)
{
    const u8* texel = &atlas.m_Pixels[(static_cast<size_t>(y) * atlas.m_Width + x) * 4];
    const f32 r = texel[0] / 255.0f;
    const f32 g = texel[1] / 255.0f;
    const f32 b = texel[2] / 255.0f;
    return std::fmax(std::fmin(r, g), std::fmin(std::fmax(r, g), b));
}

// Renders `text` at `pixelsPerEm` into a transparent IMAGE_SIZE image; the alpha channel is the coverage.
std::vector<u8> Render(
    const ui::MsdfAtlas& atlas,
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
}  // namespace

TEST_CASE(MsdfAtlasHoldsInsideAndOutsideOfAStem)
{
    std::vector<u8> font;
    if (!LoadFont(font))
    {
        return;
    }
    ui::MsdfAtlas atlas;
    TEST_CHECK(ui::BuildMsdfAtlas(font.data(), font.size(), ui::FontSettings{}, nullptr, atlas));
    const ui::GlyphRecord* capitalI = ui::FindGlyph(atlas, 'I');
    TEST_REQUIRE(capitalI != nullptr);
    TEST_CHECK(capitalI->m_AtlasWidth > 0 && capitalI->m_AtlasHeight > 0);
    // The middle of the cell is on the stem (inside: above 0.5); the corners of the cell are in the margin (outside: below 0.5).
    const u32 centreX = capitalI->m_AtlasX + capitalI->m_AtlasWidth / 2;
    const u32 centreY = capitalI->m_AtlasY + capitalI->m_AtlasHeight / 2;
    TEST_CHECK(MedianOfTexel(atlas, centreX, centreY) > 0.5f);
    TEST_CHECK(MedianOfTexel(atlas, capitalI->m_AtlasX, capitalI->m_AtlasY) < 0.5f);
    TEST_CHECK
    (
        MedianOfTexel
        (
            atlas,
            capitalI->m_AtlasX + capitalI->m_AtlasWidth - 1u,
            capitalI->m_AtlasY + capitalI->m_AtlasHeight - 1u
        ) < 0.5f
    );
}

TEST_CASE(MsdfAtlasGlyphCellsAreInsideAndSeparate)
{
    std::vector<u8> font;
    if (!LoadFont(font))
    {
        return;
    }
    ui::MsdfAtlas atlas;
    TEST_CHECK(ui::BuildMsdfAtlas(font.data(), font.size(), ui::FontSettings{}, nullptr, atlas));
    TEST_CHECK(atlas.m_Glyphs.size() >= 95);
    TEST_CHECK(atlas.m_Pixels.size() == static_cast<size_t>(atlas.m_Width) * atlas.m_Height * 4);
    const ui::GlyphRecord* space = ui::FindGlyph(atlas, ' ');
    TEST_REQUIRE(space != nullptr);
    TEST_CHECK(space->m_AtlasWidth == 0 && space->m_AdvanceEm > 0.0f);
    for (size_t i = 0; i < atlas.m_Glyphs.size(); ++i)
    {
        const ui::GlyphRecord& a = atlas.m_Glyphs[i];
        TEST_CHECK
        (
            static_cast<u32>(a.m_AtlasX + a.m_AtlasWidth) <= atlas.m_Width &&
            static_cast<u32>(a.m_AtlasY + a.m_AtlasHeight) <= atlas.m_Height
        );
        TEST_CHECK(i == 0 || atlas.m_Glyphs[i - 1].m_Codepoint < a.m_Codepoint);
        for (size_t j = i + 1; j < atlas.m_Glyphs.size(); ++j)
        {
            const ui::GlyphRecord& b = atlas.m_Glyphs[j];
            if (a.m_AtlasWidth == 0 || b.m_AtlasWidth == 0)
            {
                continue;
            }
            const bool overlap = a.m_AtlasX < b.m_AtlasX + b.m_AtlasWidth && b.m_AtlasX < a.m_AtlasX + a.m_AtlasWidth &&
                                 a.m_AtlasY < b.m_AtlasY + b.m_AtlasHeight && b.m_AtlasY < a.m_AtlasY + a.m_AtlasHeight;
            TEST_CHECK(!overlap);
        }
    }
}

TEST_CASE(MsdfAtlasIsTheSameWithAndWithoutJobs)
{
    std::vector<u8> font;
    if (!LoadFont(font))
    {
        return;
    }
    ui::MsdfAtlas serial;
    ui::MsdfAtlas parallel;
    jobs::JobSystem jobSystem(WORKER_COUNT);
    TEST_CHECK(ui::BuildMsdfAtlas(font.data(), font.size(), ui::FontSettings{}, nullptr, serial));
    TEST_CHECK(ui::BuildMsdfAtlas(font.data(), font.size(), ui::FontSettings{}, &jobSystem, parallel));
    TEST_CHECK(serial.m_Width == parallel.m_Width && serial.m_Height == parallel.m_Height);
    TEST_CHECK(serial.m_Pixels == parallel.m_Pixels);
}

TEST_CASE(MsdfAtlasRejectsBadInput)
{
    std::vector<u8> font;
    if (!LoadFont(font))
    {
        return;
    }
    ui::MsdfAtlas atlas;
    const u8 garbage[16] = {};
    TEST_CHECK(!ui::BuildMsdfAtlas(garbage, sizeof garbage, ui::FontSettings{}, nullptr, atlas));
    TEST_CHECK(!ui::BuildMsdfAtlas(nullptr, 0, ui::FontSettings{}, nullptr, atlas));
    ui::FontSettings tooLarge;
    tooLarge.m_PixelsPerEm = 256.0f;
    tooLarge.m_MaxAtlasSize = 256;
    TEST_CHECK(!ui::BuildMsdfAtlas(font.data(), font.size(), tooLarge, nullptr, atlas));
    ui::FontSettings emptyRange;
    emptyRange.m_FirstCodepoint = 100;
    emptyRange.m_LastCodepoint = 50;
    TEST_CHECK(!ui::BuildMsdfAtlas(font.data(), font.size(), emptyRange, nullptr, atlas));
}

TEST_CASE(MsdfTextLayoutMeasuresAndAppendsQuads)
{
    std::vector<u8> font;
    if (!LoadFont(font))
    {
        return;
    }
    ui::MsdfAtlas atlas;
    TEST_CHECK(ui::BuildMsdfAtlas(font.data(), font.size(), ui::FontSettings{}, nullptr, atlas));
    const f32 widthA = ui::MeasureTextWidth(atlas, "A", 10.0f);
    TEST_CHECK(std::fabs(widthA - ui::FindGlyph(atlas, 'A')->m_AdvanceEm * 10.0f) < 1.0e-4f);
    TEST_CHECK(ui::MeasureTextWidth(atlas, "AA", 10.0f) > widthA);
    TEST_CHECK(ui::MeasureTextWidth(atlas, "", 10.0f) == 0.0f);
    std::vector<ui::TextVertex> vertices;
    const u32 quads = ui::AppendTextQuads(atlas, "A B", 20.0f, 5.0f, 40.0f, 0xff0000ffu, 0.0f, vertices);
    TEST_CHECK(quads == 2);  // the space draws nothing
    TEST_CHECK(vertices.size() == 2 * ui::VERTICES_PER_GLYPH);
    TEST_CHECK(vertices[0].m_X < vertices[1].m_X && vertices[0].m_Y < vertices[3].m_Y);
    // Characters outside the atlas fall back to '?'.
    vertices.clear();
    TEST_CHECK(ui::AppendTextQuads(atlas, "\xe2\x82\xac", 20.0f, 0.0f, 20.0f, 0xffffffffu, 0.0f, vertices) == 1);
    const char* text = "\xc3\xa9z";
    TEST_CHECK(ui::DecodeUtf8(text) == 0xe9u && *text == 'z');
    const char* broken = "\xff";
    TEST_CHECK(ui::DecodeUtf8(broken) == 0xfffdu && *broken == '\0');
}

TEST_CASE(MsdfTextStaysSharpFromQuarterToEightTimesZoom)
{
    std::vector<u8> font;
    if (!LoadFont(font))
    {
        return;
    }
    ui::MsdfAtlas atlas;
    jobs::JobSystem jobSystem(WORKER_COUNT);
    TEST_CHECK(ui::BuildMsdfAtlas(font.data(), font.size(), ui::FontSettings{}, &jobSystem, atlas));
    const ui::GlyphRecord* capitalI = ui::FindGlyph(atlas, 'I');
    TEST_REQUIRE(capitalI != nullptr);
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
        TEST_CHECK_MESSAGE(partial <= 4, "edge is soft");
        if (pixelsPerEm >= 48.0f)  // the stem is about 0.09 em wide: at least 4 pixels
        {
            TEST_CHECK_MESSAGE(solid >= 1, "stem has a solid core");
        }
        // The coverage sum of the row is the stem width in pixels: positive and not wider than the glyph box.
        const f32 glyphWidth = (capitalI->m_RightEm - capitalI->m_LeftEm) * pixelsPerEm;
        TEST_CHECK(coverage > 0.05f * pixelsPerEm && coverage < glyphWidth);
    }
}

TEST_CASE(MsdfTextOutlineAndShadowAddCoverage)
{
    std::vector<u8> font;
    if (!LoadFont(font))
    {
        return;
    }
    ui::MsdfAtlas atlas;
    TEST_CHECK(ui::BuildMsdfAtlas(font.data(), font.size(), ui::FontSettings{}, nullptr, atlas));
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
    TEST_REQUIRE(stemLeft > 6);
    // Just left of the stem: empty without effects, the outline colour with an outline.
    TEST_CHECK(AlphaAt(plainImage, stemLeft - 2, row) == 0);
    TEST_CHECK(AlphaAt(outlinedImage, stemLeft - 2, row) > 200);
    // Just right of the stem, a little lower: only the shadow reaches there.
    u32 stemRight = stemLeft;
    while (AlphaAt(plainImage, stemRight, row) > 128)
    {
        ++stemRight;
    }
    TEST_CHECK(AlphaAt(plainImage, stemRight + 2, row + 3) == 0);
    TEST_CHECK(AlphaAt(shadowedImage, stemRight + 2, row + 3) > 20);
}

TEST_CASE(MsdfTextStyleIsLimitedToTheFieldMargin)
{
    std::vector<u8> font;
    if (!LoadFont(font))
    {
        return;
    }
    ui::MsdfAtlas atlas;
    TEST_CHECK(ui::BuildMsdfAtlas(font.data(), font.size(), ui::FontSettings{}, nullptr, atlas));
    ui::TextStyle wild;
    wild.m_Weight = 5.0f;
    wild.m_OutlineWidth = 5.0f;
    wild.m_ShadowOffsetX = -9.0f;
    wild.m_ShadowOffsetY = 9.0f;
    wild.m_ShadowSoftness = 3.0f;
    const ui::TextStyle clamped = ui::ClampTextStyle(atlas, wild);
    const f32 limit = ui::MaxStyleReachEm(atlas);
    TEST_CHECK(limit > 0.0f);
    TEST_CHECK(ui::StyleReachEm(clamped) <= limit + 1.0e-5f);
    TEST_CHECK(clamped.m_ShadowOffsetX <= 0.0f && clamped.m_ShadowOffsetY >= 0.0f);  // direction is kept
    const ui::TextUniforms uniforms = ui::BuildTextUniforms(atlas, wild);
    TEST_CHECK(uniforms.m_EmToField > 0.0f && uniforms.m_AtlasWidth == static_cast<f32>(atlas.m_Width));
    TEST_CHECK(ui::ScreenPixelRange(uniforms, 1.0f, 1.0f) == ui::MIN_SCREEN_PIXEL_RANGE);
    TEST_CHECK(ui::ScreenPixelRange(uniforms, 1.0e-4f, 1.0e-4f) > ui::MIN_SCREEN_PIXEL_RANGE);
}
