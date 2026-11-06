// engine/ui/src/GlyphPacking.cpp
// Shelf packing: sort by height (tallest first, ties by input order), fill rows left to right, start a new row when one is full.
#include <algorithm>
#include <numeric>
#include <vector>

#include <ui/GlyphPacking.h>

namespace ui
{
namespace
{
constexpr u32 FIRST_ATLAS_SIZE = 256;
}  // namespace

bool PackRects(PackRect* rects, u32 count, u32 atlasWidth, u32 atlasHeight, u32 spacing)
{
    std::vector<u32> order(count);
    std::iota(order.begin(), order.end(), 0u);
    std::stable_sort
    (
        order.begin(),
        order.end(),
        [rects](u32 a, u32 b)
        {
            return rects[a].m_Height > rects[b].m_Height;
        }
    );
    u32 cursorX = 0;
    u32 cursorY = 0;
    u32 shelfHeight = 0;
    bool allFit = true;
    for (u32 index : order)
    {
        PackRect& rect = rects[index];
        rect.m_IsPacked = false;
        rect.m_X = 0;
        rect.m_Y = 0;
        if (rect.m_Width == 0 || rect.m_Height == 0)
        {
            rect.m_IsPacked = true;
            continue;
        }
        if (cursorX + rect.m_Width > atlasWidth)
        {
            cursorX = 0;
            cursorY += shelfHeight + spacing;
            shelfHeight = 0;
        }
        if (cursorX + rect.m_Width > atlasWidth || cursorY + rect.m_Height > atlasHeight)
        {
            allFit = false;
            continue;
        }
        rect.m_X = static_cast<u16>(cursorX);
        rect.m_Y = static_cast<u16>(cursorY);
        rect.m_IsPacked = true;
        cursorX += rect.m_Width + spacing;
        shelfHeight = std::max(shelfHeight, static_cast<u32>(rect.m_Height));
    }
    return allFit;
}

bool PackRectsGrowing(PackRect* rects, u32 count, u32 spacing, u32 maxSize, u32& atlasWidth, u32& atlasHeight)
{
    u32 width = FIRST_ATLAS_SIZE;
    u32 height = FIRST_ATLAS_SIZE;
    while (width <= maxSize && height <= maxSize)
    {
        if (PackRects(rects, count, width, height, spacing))
        {
            atlasWidth = width;
            atlasHeight = height;
            return true;
        }
        if (width == height)
        {
            width *= 2;
        }
        else
        {
            height *= 2;
        }
    }
    return false;
}
}  // namespace ui
