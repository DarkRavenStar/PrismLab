// engine/ui/tests/GlyphPackingTests.cpp
// Atlas rectangle packing: every rectangle inside the atlas, none overlapping (spacing included), deterministic placement,
// a clean failure when the atlas is too small, and the growing ladder picks the smallest size that fits.
#include <vector>

#include <test/TestFramework.h>
#include <ui/GlyphPacking.h>

namespace
{
constexpr u32 SPACING = 2;

std::vector<ui::PackRect> MakeRects(u32 count)
{
    std::vector<ui::PackRect> rects(count);
    u32 state = 12345;  // fixed linear congruential sequence: sizes 8..40
    for (ui::PackRect& rect : rects)
    {
        state = state * 1664525u + 1013904223u;
        rect.m_Width = static_cast<u16>(8 + (state >> 16) % 33);
        state = state * 1664525u + 1013904223u;
        rect.m_Height = static_cast<u16>(8 + (state >> 16) % 33);
    }
    return rects;
}

bool Overlap(const ui::PackRect& a, const ui::PackRect& b, u32 spacing)
{
    return a.m_X < b.m_X + b.m_Width + spacing && b.m_X < a.m_X + a.m_Width + spacing &&
           a.m_Y < b.m_Y + b.m_Height + spacing && b.m_Y < a.m_Y + a.m_Height + spacing;
}

bool IsValidPacking(const std::vector<ui::PackRect>& rects, u32 width, u32 height, u32 spacing)
{
    for (size_t i = 0; i < rects.size(); ++i)
    {
        if (!rects[i].m_IsPacked || static_cast<u32>(rects[i].m_X + rects[i].m_Width) > width ||
            static_cast<u32>(rects[i].m_Y + rects[i].m_Height) > height)
        {
            return false;
        }
        for (size_t j = i + 1; j < rects.size(); ++j)
        {
            if (Overlap(rects[i], rects[j], spacing))
            {
                return false;
            }
        }
    }
    return true;
}
}  // namespace

TEST_CASE(PackRectsPlacesEverythingWithoutOverlap)
{
    std::vector<ui::PackRect> rects = MakeRects(190);
    TEST_CHECK(ui::PackRects(rects.data(), static_cast<u32>(rects.size()), 1024, 512, SPACING));
    TEST_CHECK(IsValidPacking(rects, 1024, 512, SPACING));
}

TEST_CASE(PackRectsIsDeterministic)
{
    std::vector<ui::PackRect> first = MakeRects(120);
    std::vector<ui::PackRect> second = MakeRects(120);
    TEST_CHECK(ui::PackRects(first.data(), 120, 512, 512, SPACING));
    TEST_CHECK(ui::PackRects(second.data(), 120, 512, 512, SPACING));
    for (size_t i = 0; i < first.size(); ++i)
    {
        TEST_CHECK(first[i].m_X == second[i].m_X && first[i].m_Y == second[i].m_Y);
    }
}

TEST_CASE(PackRectsReportsAnAtlasThatIsTooSmall)
{
    std::vector<ui::PackRect> rects = MakeRects(190);
    TEST_CHECK(!ui::PackRects(rects.data(), static_cast<u32>(rects.size()), 128, 128, SPACING));
    u32 unpacked = 0;
    for (const ui::PackRect& rect : rects)
    {
        unpacked += rect.m_IsPacked ? 0u : 1u;
    }
    TEST_CHECK(unpacked > 0);
    // The ones that were placed still do not overlap.
    std::vector<ui::PackRect> placed;
    for (const ui::PackRect& rect : rects)
    {
        if (rect.m_IsPacked)
        {
            placed.push_back(rect);
        }
    }
    TEST_CHECK(IsValidPacking(placed, 128, 128, SPACING));
}

TEST_CASE(PackRectsTakesNoRoomForEmptyRectangles)
{
    std::vector<ui::PackRect> rects(3);
    rects[1].m_Width = 10;
    rects[1].m_Height = 10;
    TEST_CHECK(ui::PackRects(rects.data(), 3, 16, 16, 0));
    TEST_CHECK(rects[0].m_IsPacked && rects[2].m_IsPacked && rects[1].m_IsPacked);
}

TEST_CASE(PackRectsGrowingPicksTheSmallestAtlas)
{
    std::vector<ui::PackRect> rects = MakeRects(190);
    u32 width = 0;
    u32 height = 0;
    TEST_CHECK(ui::PackRectsGrowing(rects.data(), static_cast<u32>(rects.size()), SPACING, 2048, width, height));
    TEST_CHECK(IsValidPacking(rects, width, height, SPACING));
    // One step smaller must not have fitted (the ladder doubles width first).
    const u32 smallerWidth = width == height ? width : width / 2;
    const u32 smallerHeight = width == height ? height / 2 : height;
    if (smallerWidth >= 256 && smallerHeight >= 256)
    {
        std::vector<ui::PackRect> again = MakeRects(190);
        TEST_CHECK(!ui::PackRects(again.data(), 190, smallerWidth, smallerHeight, SPACING));
    }
    std::vector<ui::PackRect> huge(4);
    for (ui::PackRect& rect : huge)
    {
        rect.m_Width = 1500;
        rect.m_Height = 1500;
    }
    TEST_CHECK(!ui::PackRectsGrowing(huge.data(), 4, 0, 2048, width, height));
}
